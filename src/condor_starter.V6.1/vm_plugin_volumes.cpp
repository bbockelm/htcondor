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
#include "vm_plugin_volumes.h"

#include <memory>

extern class Starter *starter;

// As dockerd allows: two minutes for a mount, one for the rest.
static const int MOUNT_TIMEOUT = 120;
static const int CALL_TIMEOUT = 60;
// How long the processes still serving a volume have to exit once killed.
static const int LOCKOUT_WAIT = 10;
// How much longer than its calls condor_volume_plugin may take.
static const int HELPER_MARGIN = 10;

VMPluginVolumes::~VMPluginVolumes()
{
	Release();
}

#if defined(WIN32)

bool
VMPluginVolumes::Acquire(const std::string &, const std::string &,
	const htcondor::VolumePluginOptions &, std::string &, std::string &,
	std::string &, std::string &err)
{
	err = "volume plugins are not supported on Windows";
	return false;
}

bool
VMPluginVolumes::Unmount(std::string &)
{
	return true;
}

void
VMPluginVolumes::Release()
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

// Starts condor_volume_plugin cmd as root, with args and the timeout for
// its call.
static bool
start_helper(MyPopenTimer &pgm, const std::string &helper, const char *cmd,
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
	int rc = pgm.start_program(al, MyPopenTimer::WITH_STDERR, nullptr, MyPopenTimer::DROP_PRIVS);
	if (rc != 0) {
		dprintf(D_ERROR, "Cannot run %s: %s\n", helper.c_str(), strerror(rc));
		return false;
	}
	return true;
}

// Waits for the condor_volume_plugin that pgm started with timeout, and
// kills it if it takes much longer.  Returns its exit status, or -1,
// and sets output to what it printed.  Logs its errors, which may name
// the plugin's files.
static int
finish_helper(MyPopenTimer &pgm, const char *what, const std::string &name, int timeout,
	std::string &output)
{
	int status = 0;
	bool exited = pgm.wait_for_exit(timeout + HELPER_MARGIN, &status);
	if ( ! exited) {
		TemporaryPrivSentry sentry(PRIV_ROOT);
		pgm.close_program(1);
	}
	const char *out = pgm.output().data();
	output = out ? out : "";
	if ( ! exited) {
		dprintf(D_ERROR, "%s volume %s: condor_volume_plugin took too long; killed it\n",
			what, name.c_str());
		return -1;
	}
	if ( ! WIFEXITED(status)) {
		dprintf(D_ERROR, "%s volume %s: condor_volume_plugin died (status %d)\n",
			what, name.c_str(), status);
		return -1;
	}
	int rc = WEXITSTATUS(status);
	if (rc != htcondor::VOLUME_PLUGIN_OK) {
		trim(output);
		dprintf(D_ERROR, "%s volume %s: %s (status %d)\n", what, name.c_str(), output.c_str(), rc);
	}
	return rc;
}

// Runs condor_volume_plugin cmd and waits for it.
static int
run_helper(const std::string &helper, const char *cmd, const char *what, const std::string &name,
	const std::vector<std::string> &args, int timeout, std::string &output)
{
	MyPopenTimer pgm;
	if ( ! start_helper(pgm, helper, cmd, args, timeout)) {
		return -1;
	}
	return finish_helper(pgm, what, name, timeout, output);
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
VMPluginVolumes::prepareDir(std::string &err)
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
	m_dir_fd = make_root_dir(htcondor_fd, htcondor_dir, "vm-volumes", err);
	close(htcondor_fd);
	if (m_dir_fd < 0) {
		return false;
	}
	m_dir = htcondor_dir + "/vm-volumes";
	return true;
}

bool
VMPluginVolumes::writeRecord(std::string &err)
{
	std::vector<htcondor::PluginVolumeRecord> recs;
	for (const auto &v: m_vols) {
		recs.push_back({ v.driver, v.name, v.id, v.tag, (unsigned long)get_user_uid(), v.unmounted });
	}
	return htcondor::WritePluginVolumeRecord(m_dir_fd, recs, err);
}

bool
VMPluginVolumes::Acquire(const std::string &name, const std::string &tag,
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
	dprintf(D_ALWAYS, "Creating volume %s with plugin %s (%s)\n", name.c_str(),
		vol.driver.c_str(), vol.socket.c_str());
	// The plugin's errors go only to this log: they may name its files.
	std::string output;
	if (run_helper(m_helper, "create", "Creating", name, args, CALL_TIMEOUT, output) != 0) {
		err = "could not create the volume; see the starter log";
		return false;
	}

	// Recorded before it is mounted, so that the startd can remove it if
	// this starter goes away.
	m_vols.push_back(vol);
	Vol &v = m_vols.back();
	if ( ! writeRecord(err)) {
		run_helper(m_helper, "remove", "Removing", name, volume_args(v.socket, name, nullptr),
			CALL_TIMEOUT, output);
		m_vols.pop_back();
		return false;
	}
	v.mounted = true;
	if (run_helper(m_helper, "mount", "Mounting", name, volume_args(v.socket, name, &v.id),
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
VMPluginVolumes::Unmount(std::string &errors)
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
		std::unique_ptr<MyPopenTimer> pgm;
		bool started{false};
	};
	std::vector<Call> calls;
	for (auto &v: m_vols) {
		if ( ! v.mounted) {
			continue;
		}
		v.mounted = false;
		// No process may still serve the volume: a plugin may treat an
		// Unmount while it is in use as a failure.  Holding the lock
		// also keeps a virtiofs launcher from starting on it.
		std::string err;
		if (v.lock_fd >= 0 && ! htcondor::LockOutVolumeUsers(v.lock_fd, v.tag,
				(unsigned long)get_user_uid(), LOCKOUT_WAIT, err)) {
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
		c.pgm = std::make_unique<MyPopenTimer>();
		c.started = start_helper(*c.pgm, m_helper, "unmount",
			volume_args(c.v->socket, c.v->name, &c.v->id), CALL_TIMEOUT);
	}
	for (auto &c: calls) {
		std::string output;
		int rc = c.started ? finish_helper(*c.pgm, "Unmounting", c.v->name, CALL_TIMEOUT, output) : -1;
		if (rc == htcondor::VOLUME_PLUGIN_OK) {
			dprintf(D_ALWAYS, "Unmounted volume %s\n", c.v->name.c_str());
			c.v->unmounted = true;
		} else {
			add_error(*c.v, "the unmount failed; see the starter log");
			c.v->left = true;
		}
	}
	return errors.empty();
}

void
VMPluginVolumes::Release()
{
	if (m_vols.empty() && m_dir_fd < 0) {
		return;
	}
	std::string unmount_errors;
	Unmount(unmount_errors);
	TemporaryPrivSentry sentry(PRIV_ROOT);
	// A volume that could not be locked out or unmounted is not removed,
	// and keeps its lock file; it stays in the record with the volumes
	// that could not be removed, for the condor_startd to try again.
	std::vector<Vol> left;
	for (auto it = m_vols.rbegin(); it != m_vols.rend(); ++it) {
		Vol &v = *it;
		std::string output;
		if (v.left) {
			dprintf(D_ALWAYS, "Leaving volume %s\n", v.name.c_str());
		} else if (run_helper(m_helper, "remove", "Removing", v.name, volume_args(v.socket, v.name, nullptr),
				CALL_TIMEOUT, output) == htcondor::VOLUME_PLUGIN_OK) {
			dprintf(D_ALWAYS, "Removed volume %s\n", v.name.c_str());
		} else {
			v.left = true;
		}
		if (m_dir_fd >= 0 && ! v.left) {
			unlinkat(m_dir_fd, (v.tag + "/" + v.tag).c_str(), AT_REMOVEDIR);
			unlinkat(m_dir_fd, v.tag.c_str(), AT_REMOVEDIR);
			if (v.lock_fd >= 0) {
				unlinkat(m_dir_fd, htcondor::PluginVolumeLockName(v.tag).c_str(), 0);
			}
		}
		if (v.lock_fd >= 0) {
			close(v.lock_fd);
			v.lock_fd = -1;
		}
		if (v.left) {
			left.insert(left.begin(), v);
		}
	}
	m_vols = std::move(left);
	if (m_dir_fd >= 0) {
		std::string err;
		if ( ! writeRecord(err)) {
			dprintf(D_ERROR, "Updating the record of volumes: %s\n", err.c_str());
		}
		close(m_dir_fd);
		m_dir_fd = -1;
		if (m_vols.empty()) {
			rmdir(m_dir.c_str());
		}
	}
	m_vols.clear();
}

#endif
