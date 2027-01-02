/***************************************************************
 *
 * Copyright (C) 1990-2026, Condor Team, Computer Sciences Department,
 * University of Wisconsin-Madison, WI.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you
 * may not use this file except in compliance with the License.  You may
 * obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 ***************************************************************/

#include "condor_common.h"
#include "condor_debug.h"
#include "condor_uid.h"
#include "stl_string_utils.h"
#include "my_popen.h"
#include "starter.h"
#include "volume_plugin.h"
#include "plugin_volumes.h"
#if defined(LINUX)
#include "proc_family_direct_cgroup_v2.h"
#endif

#include <algorithm>
#include <memory>

extern class Starter *starter;

// As dockerd allows: two minutes for a mount, one for the rest.
static const int MOUNT_TIMEOUT = 120;
static const int CALL_TIMEOUT = 60;
// How long the processes still serving a volume have to exit once killed.
static const int LOCKOUT_WAIT = 10;
// How long the processes of a vanilla universe job have to exit: one that
// waits for a file server may take about 30 seconds.
static const int CGROUP_WAIT = 45;
// How much longer than its calls condor_volume_plugin may take.
static const int HELPER_MARGIN = 10;

PluginVolumes::~PluginVolumes()
{
	Release();
}

#if defined(WIN32)

bool
PluginVolumes::Acquire(const std::string &, const std::string &,
	const htcondor::VolumePluginOptions &, std::string &, std::string &,
	std::string &, std::string &err)
{
	err = "volume plugins are not supported on Windows";
	return false;
}

void
PluginVolumes::CgroupStarted()
{
}

bool
PluginVolumes::Remount(std::vector<std::string> &, std::string &err)
{
	err = "volume plugins are not supported on Windows";
	return false;
}

bool
PluginVolumes::Unmount(std::string &)
{
	return true;
}

void
PluginVolumes::Release()
{
}

#else

// Makes directory name in dir_fd, owned by root with mode 0755, and
// opens it.  Returns -1 with err set on failure.
static int
make_root_dir(int dir_fd, const std::string &dir, const std::string &name, std::string &err)
{
	if (mkdirat(dir_fd, name.c_str(), 0700) != 0) {
		formatstr(err, "cannot create %s/%s: %s", dir.c_str(), name.c_str(), strerror(errno));
		return -1;
	}
	int fd = openat(dir_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fchown(fd, 0, 0) != 0 || fchmod(fd, 0755) != 0) {
		formatstr(err, "cannot set up %s/%s: %s", dir.c_str(), name.c_str(), strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return -1;
	}
	return fd;
}

// A run of condor_volume_plugin: its stdout is read through pgm, and its
// stderr goes to the unlinked file err_fd.
struct HelperRun {
	MyPopenTimer pgm;
	int err_fd{-1};
	HelperRun() = default;
	HelperRun(const HelperRun &) = delete;
	HelperRun &operator=(const HelperRun &) = delete;
	~HelperRun() {
		if (err_fd >= 0) {
			close(err_fd);
		}
	}
};

// Opens a new file in dir_fd for a helper's stderr, and unlinks it.
static int
open_stderr_file(int dir_fd)
{
	static unsigned serial = 0;
	for (int i = 0; i < 100; ++i) {
		std::string name;
		formatstr(name, "stderr.%d.%u", (int)getpid(), serial++);
		int fd = openat(dir_fd, name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd >= 0) {
			unlinkat(dir_fd, name.c_str(), 0);
			return fd;
		}
		if (errno != EEXIST) {
			break;
		}
	}
	dprintf(D_ERROR, "Cannot create a file for the errors of condor_volume_plugin: %s\n", strerror(errno));
	return -1;
}

// Starts condor_volume_plugin cmd as root, with args and the timeout for
// its call.  Its stderr goes to a file in dir_fd.
static bool
start_helper(HelperRun &run, int dir_fd, const std::string &helper, const char *cmd,
	const std::vector<std::string> &args, int timeout)
{
	ArgList al;
	al.AppendArg(helper);
	al.AppendArg(cmd);
	for (const auto &a: args) {
		al.AppendArg(a);
	}
	al.AppendArg("--timeout=" + std::to_string(timeout));
	TemporaryPrivSentry sentry(PRIV_ROOT);
	run.err_fd = open_stderr_file(dir_fd);
	int saved_stderr = -1;
	if (run.err_fd >= 0) {
		saved_stderr = fcntl(2, F_DUPFD_CLOEXEC, 3);
		if (saved_stderr < 0 || dup2(run.err_fd, 2) < 0) {
			dprintf(D_ERROR, "Cannot redirect the errors of condor_volume_plugin: %s\n", strerror(errno));
			if (saved_stderr >= 0) {
				close(saved_stderr);
				saved_stderr = -1;
			}
		}
	}
	int rc = run.pgm.start_program(al, MyPopenTimer::WITHOUT_STDERR, nullptr, MyPopenTimer::DROP_PRIVS);
	if (saved_stderr >= 0) {
		dup2(saved_stderr, 2);
		close(saved_stderr);
	}
	if (rc != 0) {
		dprintf(D_ERROR, "Cannot run %s: %s\n", helper.c_str(), strerror(rc));
		return false;
	}
	return true;
}

// Logs each line that the helper run wrote to stderr.
static void
log_helper_stderr(HelperRun &run, int level, const char *what, const std::string &name)
{
	if (run.err_fd < 0 || lseek(run.err_fd, 0, SEEK_SET) != 0) {
		return;
	}
	std::string text;
	char buf[4096];
	ssize_t n;
	while (text.size() < 65536 && (n = read(run.err_fd, buf, sizeof(buf))) > 0) {
		text.append(buf, (size_t)n);
	}
	for (const auto &line: StringTokenIterator(text, "\n")) {
		dprintf(level, "%s volume %s: %s\n", what, name.c_str(), line.c_str());
	}
}

// Waits for the condor_volume_plugin that run started with timeout, and
// kills it if it takes much longer.  Returns its exit status, or -1,
// and sets output to what it printed on stdout.  Logs what it printed on
// stderr, which may name the plugin's files.
static int
finish_helper(HelperRun &run, const char *what, const std::string &name, int timeout,
	std::string &output)
{
	int status = 0;
	bool exited = run.pgm.wait_for_exit(timeout + HELPER_MARGIN, &status);
	if ( ! exited) {
		TemporaryPrivSentry sentry(PRIV_ROOT);
		run.pgm.close_program(1);
	}
	const char *out = run.pgm.output().data();
	output = out ? out : "";
	int rc = exited && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	log_helper_stderr(run, rc == htcondor::VOLUME_PLUGIN_OK ? D_ALWAYS : D_ERROR, what, name);
	if ( ! exited) {
		dprintf(D_ERROR, "%s volume %s: condor_volume_plugin took too long; killed it\n",
			what, name.c_str());
	} else if ( ! WIFEXITED(status)) {
		dprintf(D_ERROR, "%s volume %s: condor_volume_plugin died (status %d)\n",
			what, name.c_str(), status);
	} else if (rc != htcondor::VOLUME_PLUGIN_OK) {
		dprintf(D_ERROR, "%s volume %s: condor_volume_plugin failed (status %d)\n", what, name.c_str(), rc);
	}
	return rc;
}

// Runs condor_volume_plugin cmd and waits for it.
static int
run_helper(int dir_fd, const std::string &helper, const char *cmd, const char *what, const std::string &name,
	const std::vector<std::string> &args, int timeout, std::string &output)
{
	HelperRun run;
	if ( ! start_helper(run, dir_fd, helper, cmd, args, timeout)) {
		return -1;
	}
	return finish_helper(run, what, name, timeout, output);
}

static std::vector<std::string>
volume_args(const std::string &socket, const std::string &name, const std::string *id)
{
	std::vector<std::string> args = { "--socket=" + socket, "--name=" + name };
	if (id) {
		args.push_back("--id=" + *id);
	}
	return args;
}

bool
PluginVolumes::prepareDir(std::string &err)
{
	if (m_dir_fd >= 0) {
		return true;
	}
	std::string slot_dir = starter->GetSlotDir();
	if (slot_dir.empty() || slot_dir == starter->GetWorkingDir(WD::OUTER)) {
		err = "volumes from plugins need STARTER_NESTED_SCRATCH";
		return false;
	}
	std::string htcondor_dir = slot_dir + "/htcondor";
	int htcondor_fd = htcondor::OpenVolumeBaseTrusted(htcondor_dir, get_condor_uid(),
		get_condor_gid(), err);
	if (htcondor_fd < 0) {
		return false;
	}
	m_dir_fd = make_root_dir(htcondor_fd, htcondor_dir, "plugin-volumes", err);
	close(htcondor_fd);
	if (m_dir_fd < 0) {
		return false;
	}
	m_dir = htcondor_dir + "/plugin-volumes";
	return true;
}

bool
PluginVolumes::writeRecord(std::string &err)
{
	std::vector<htcondor::PluginVolumeRecord> recs;
	std::vector<std::string> other;
	if ( ! m_cgroup.empty()) {
		other.push_back("cgroup=" + m_cgroup);
		if ( ! m_cgroup_id.empty()) {
			other.push_back("cgroup_id=" + m_cgroup_id);
		}
	}
	for (const auto &v: m_vols) {
		recs.push_back({ m_cgroup.empty() ? "vm" : "job", v.driver, v.name, v.id, v.tag,
			(unsigned long)get_user_uid(), v.state, other });
	}
	return htcondor::WritePluginVolumeRecord(m_dir_fd, recs, err);
}

void
PluginVolumes::CgroupStarted()
{
#if defined(LINUX)
	if (m_cgroup.empty() || m_vols.empty()) {
		return;
	}
	uint64_t id = 0;
	m_cgroup_id.clear();
	if (ProcFamilyDirectCgroupV2::get_cgroup_id(m_cgroup, id)) {
		m_cgroup_id = std::to_string(id);
		m_cgroup_lost = false;
	} else {
		m_cgroup_lost = true;
		dprintf(D_ERROR, "Cannot identify the job's cgroup %s: %s\n", m_cgroup.c_str(), strerror(errno));
	}
	TemporaryPrivSentry sentry(PRIV_ROOT);
	std::string err;
	if ( ! writeRecord(err)) {
		dprintf(D_ERROR, "Updating the record of volumes: %s\n", err.c_str());
	}
#endif
}

// Records volume v as mounted, asks its plugin to mount it, and checks the
// mountpoint.
bool
PluginVolumes::mountVolume(Vol &v, std::string &mountpoint, std::string &err)
{
	const std::string &name = v.name;
	v.state = htcondor::PluginVolumeState::Mounted;
	if ( ! writeRecord(err)) {
		return false;
	}
	v.mounted = true;
	std::string output;
	if (run_helper(m_dir_fd, m_helper, "mount", "Mounting", name, volume_args(v.socket, name, &v.id),
			MOUNT_TIMEOUT, output) != 0) {
		err = "could not mount the volume; see the starter log";
		return false;
	}
	if ( ! output.empty() && output.back() == '\n') {
		output.pop_back();
	}
	mountpoint = output;
	if (mountpoint.find('\n') != std::string::npos) {
		dprintf(D_ERROR, "Mounting volume %s: unexpected output from condor_volume_plugin: %s\n",
			name.c_str(), mountpoint.c_str());
		err = "could not mount the volume; see the starter log";
		return false;
	}
	std::string why;
	if ( ! htcondor::CheckVolumePath(mountpoint, why)) {
		formatstr(err, "the plugin's mountpoint: %s", why.c_str());
		return false;
	}
	if (mountpoint == "/") {
		err = "the plugin's mountpoint is /";
		return false;
	}
	dprintf(D_ALWAYS, "Volume %s is mounted at %s\n", name.c_str(), mountpoint.c_str());
	return true;
}

bool
PluginVolumes::Remount(std::vector<std::string> &mountpoints, std::string &err)
{
	static unsigned serial = 0;
	mountpoints.clear();
	TemporaryPrivSentry sentry(PRIV_ROOT);
	for (auto &v: m_vols) {
		if (v.mounted || v.left || v.state != htcondor::PluginVolumeState::Unmounted) {
			formatstr(err, "volume %s was not unmounted", v.name.c_str());
			return false;
		}
		formatstr(v.id, "htcondor-%d-%lld-r%u", (int)getpid(), (long long)time(nullptr), serial++);
		std::string mountpoint;
		if ( ! mountVolume(v, mountpoint, err)) {
			return false;
		}
		mountpoints.push_back(mountpoint);
	}
	return true;
}

// Makes sure that no process is left in the job's cgroup, if it has one:
// kills them, and waits until they are gone.
bool
PluginVolumes::emptyCgroup(std::string &err)
{
	if (m_cgroup.empty()) {
		return true;
	}
	if (m_cgroup_lost) {
		err = "cannot tell whether the job's processes exited";
		return false;
	}
#if defined(LINUX)
	if ( ! ProcFamilyDirectCgroupV2::wait_until_empty(m_cgroup, true, CGROUP_WAIT)) {
		err = "a process of the job did not exit";
		return false;
	}
#endif
	return true;
}

// Makes sure that no process serves volume v: kills those that do, and waits
// until they are gone.
bool
PluginVolumes::lockOut(Vol &v, std::string &err)
{
	// Holding the lock also keeps a virtiofs launcher from starting on it.
	return v.lock_fd < 0 || htcondor::LockOutVolumeUsers(v.lock_fd, v.tag,
		(unsigned long)get_user_uid(), LOCKOUT_WAIT, err);
}

bool
PluginVolumes::Acquire(const std::string &name, const std::string &tag,
	const htcondor::VolumePluginOptions &opts, std::string &source, std::string &base,
	std::string &mountpoint, std::string &err)
{
	for (const auto &[k, v]: opts.opts) {
		if (k == "peer_uid") {
			err = "the option peer_uid is set by HTCondor, not in _MOUNT_OPTS";
			return false;
		}
	}
	for (const auto &v: m_vols) {
		if (v.tag == tag || v.name == name) {
			formatstr(err, "volume %s or tag %s is used twice", name.c_str(), tag.c_str());
			return false;
		}
	}

	Vol vol;
	vol.driver = opts.driver;
	vol.name = name;
	vol.tag = tag;
	formatstr(vol.id, "htcondor-%d-%lld-%zu", (int)getpid(), (long long)time(nullptr), m_vols.size());

	if ( ! htcondor::FindVolumePluginHelper(m_helper)) {
		err = "volumes from plugins need condor_volume_plugin";
		return false;
	}
	TemporaryPrivSentry sentry(PRIV_ROOT);
	if ( ! htcondor::FindVolumePlugin(vol.driver, vol.socket, err)) {
		return false;
	}
	if ( ! prepareDir(err)) {
		return false;
	}

	std::vector<std::string> args = volume_args(vol.socket, name, nullptr);
	for (const auto &[k, v]: opts.opts) {
		args.push_back("--opt=" + k + "=" + v);
	}
	args.push_back("--opt=peer_uid=" + std::to_string((unsigned long)get_user_uid()));

	// Recorded before it is created, and again before it is mounted, so
	// that the startd can remove it if this starter goes away.  If the
	// create gets no answer, Release() removes what the plugin may have
	// made.
	m_vols.push_back(vol);
	if ( ! writeRecord(err)) {
		m_vols.pop_back();
		return false;
	}
	Vol &v = m_vols.back();
	dprintf(D_ALWAYS, "Creating volume %s with plugin %s (%s)\n", name.c_str(),
		vol.driver.c_str(), vol.socket.c_str());
	// The plugin's errors go only to this log: they may name its files.
	std::string output;
	int rc = run_helper(m_dir_fd, m_helper, "create", "Creating", name, args, CALL_TIMEOUT, output);
	if (rc != 0) {
		err = "could not create the volume; see the starter log";
		if (htcondor::PluginCreateLeftNoVolume(rc)) {
			Vol gone = std::move(v);
			m_vols.pop_back();
			std::string record_err;
			if ( ! writeRecord(record_err)) {
				dprintf(D_ERROR, "%s\n", record_err.c_str());
				m_vols.push_back(std::move(gone));
			}
		}
		return false;
	}
	if ( ! mountVolume(v, mountpoint, err)) {
		return false;
	}
	if ( ! m_cgroup.empty()) {
		return true;
	}

	int tag_fd = make_root_dir(m_dir_fd, m_dir, tag, err);
	if (tag_fd < 0) {
		return false;
	}
	int inner_fd = make_root_dir(tag_fd, m_dir + "/" + tag, tag, err);
	close(tag_fd);
	if (inner_fd < 0) {
		return false;
	}
	close(inner_fd);
	std::string lock = htcondor::PluginVolumeLockName(tag);
	v.lock_fd = openat(m_dir_fd, lock.c_str(),
		O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (v.lock_fd < 0) {
		formatstr(err, "cannot create %s/%s: %s", m_dir.c_str(), lock.c_str(), strerror(errno));
		return false;
	}
	source = m_dir + "/" + tag;
	base = m_dir;
	return true;
}

bool
PluginVolumes::Unmount(std::string &errors)
{
	errors.clear();
	auto add_error = [&errors](const Vol &v, const std::string &err) {
		if ( ! errors.empty()) {
			errors += "; ";
		}
		formatstr_cat(errors, "volume %s (plugin %s): %s", v.name.c_str(),
			v.driver.c_str(), err.c_str());
	};

	TemporaryPrivSentry sentry(PRIV_ROOT);
	struct Call {
		Vol *v{nullptr};
		std::unique_ptr<HelperRun> run;
		bool started{false};
	};
	std::vector<Call> calls;
	bool any_mounted = std::any_of(m_vols.begin(), m_vols.end(), [](const Vol &v) { return v.mounted; });
	std::string cgroup_err;
	bool emptied = ! any_mounted || emptyCgroup(cgroup_err);
	for (auto &v: m_vols) {
		if ( ! v.mounted) {
			continue;
		}
		v.mounted = false;
		// No process may still serve the volume: a plugin may treat an
		// Unmount while it is in use as a failure.
		std::string err = cgroup_err;
		if ( ! emptied || ! lockOut(v, err)) {
			dprintf(D_ERROR, "Not unmounting volume %s: %s\n", v.name.c_str(), err.c_str());
			add_error(v, err);
			v.left = true;
			continue;
		}
		Call c;
		c.v = &v;
		calls.push_back(std::move(c));
	}

	// An Unmount may wait for the plugin to write out the job's data, so
	// all of them run at once.
	for (auto &c: calls) {
		c.run = std::make_unique<HelperRun>();
		c.started = start_helper(*c.run, m_dir_fd, m_helper, "unmount",
			volume_args(c.v->socket, c.v->name, &c.v->id), CALL_TIMEOUT);
	}
	for (auto &c: calls) {
		std::string output;
		int rc = c.started ? finish_helper(*c.run, "Unmounting", c.v->name, CALL_TIMEOUT, output) : -1;
		if (rc == htcondor::VOLUME_PLUGIN_OK) {
			dprintf(D_ALWAYS, "Unmounted volume %s\n", c.v->name.c_str());
			c.v->state = htcondor::PluginVolumeState::Unmounted;
			std::string err;
			if ( ! writeRecord(err)) {
				dprintf(D_ERROR, "Updating the record of volumes: %s\n", err.c_str());
			}
		} else {
			add_error(*c.v, "the unmount failed; see the starter log");
		}
	}
	return errors.empty();
}

void
PluginVolumes::Release()
{
	if (m_vols.empty() && m_dir_fd < 0) {
		return;
	}
	std::string unmount_errors;
	Unmount(unmount_errors);
	TemporaryPrivSentry sentry(PRIV_ROOT);
	// A volume that could not be locked out is not removed, and keeps its
	// lock file; it stays in the record with the volumes that could not be
	// removed, for the condor_startd to try again.  A volume whose Unmount
	// failed is removed.  The record is rewritten as each volume goes.
	for (size_t i = m_vols.size(); i-- > 0;) {
		Vol &v = m_vols[i];
		std::string output;
		if (v.left) {
			dprintf(D_ALWAYS, "Leaving volume %s\n", v.name.c_str());
		} else if (run_helper(m_dir_fd, m_helper, "remove", "Removing", v.name,
				volume_args(v.socket, v.name, nullptr), CALL_TIMEOUT, output) == htcondor::VOLUME_PLUGIN_OK) {
			dprintf(D_ALWAYS, "Removed volume %s\n", v.name.c_str());
		} else {
			v.left = true;
		}
		if (v.left) {
			if (v.lock_fd >= 0) {
				close(v.lock_fd);
				v.lock_fd = -1;
			}
			continue;
		}
		Vol gone = std::move(v);
		m_vols.erase(m_vols.begin() + (ptrdiff_t)i);
		std::string err;
		if ( ! writeRecord(err)) {
			dprintf(D_ERROR, "Updating the record of volumes: %s\n", err.c_str());
		}
		unlinkat(m_dir_fd, (gone.tag + "/" + gone.tag).c_str(), AT_REMOVEDIR);
		unlinkat(m_dir_fd, gone.tag.c_str(), AT_REMOVEDIR);
		if (gone.lock_fd >= 0) {
			unlinkat(m_dir_fd, htcondor::PluginVolumeLockName(gone.tag).c_str(), 0);
			close(gone.lock_fd);
		}
	}
	if (m_dir_fd >= 0) {
		close(m_dir_fd);
		m_dir_fd = -1;
		if (m_vols.empty()) {
			rmdir(m_dir.c_str());
		}
	}
	m_vols.clear();
}

#endif
