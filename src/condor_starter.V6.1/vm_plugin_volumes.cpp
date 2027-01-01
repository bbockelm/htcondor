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
#include "starter.h"
#include "volume_plugin.h"
#include "vm_plugin_volumes.h"

#include <functional>
#include <system_error>
#include <thread>

extern class Starter *starter;

// As dockerd allows: two minutes for a mount, one for the rest.
static const int MOUNT_TIMEOUT = 120;
static const int CALL_TIMEOUT = 60;
// How long the processes still serving a volume have to exit once killed.
static const int LOCKOUT_WAIT = 10;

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

	TemporaryPrivSentry sentry(PRIV_ROOT);
	if ( ! htcondor::FindVolumePlugin(vol.driver, vol.socket, err)) {
		return false;
	}
	if ( ! prepareDir(err)) {
		return false;
	}

	std::vector<std::pair<std::string, std::string>> plugin_opts = opts.opts;
	plugin_opts.emplace_back("peer_uid", std::to_string((unsigned long)get_user_uid()));
	htcondor::VolumePluginClient client(vol.socket, CALL_TIMEOUT);
	dprintf(D_ALWAYS, "Creating volume %s with plugin %s (%s)\n", name.c_str(),
		vol.driver.c_str(), vol.socket.c_str());
	// The plugin's errors go only to this log: they may name its files.
	std::string plugin_err;
	if ( ! client.Create(name, plugin_opts, plugin_err)) {
		dprintf(D_ERROR, "Creating volume %s: %s\n", name.c_str(), plugin_err.c_str());
		err = "could not create the volume; see the starter log";
		return false;
	}

	// Recorded before it is mounted, so that the startd can remove it if
	// this starter goes away.
	m_vols.push_back(vol);
	Vol &v = m_vols.back();
	if ( ! writeRecord(err)) {
		if ( ! client.Remove(name, plugin_err)) {
			dprintf(D_ERROR, "Removing volume %s: %s\n", name.c_str(), plugin_err.c_str());
		}
		m_vols.pop_back();
		return false;
	}
	client.setTimeout(MOUNT_TIMEOUT);
	v.mounted = true;
	if ( ! client.Mount(name, v.id, mountpoint, plugin_err)) {
		dprintf(D_ERROR, "Mounting volume %s: %s\n", name.c_str(), plugin_err.c_str());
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
		bool ok{false};
		std::string err;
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
	// all of them run at once, one thread each.  The threads only talk to
	// the plugins.
	auto unmount = [](Call &c) {
		htcondor::VolumePluginClient client(c.v->socket, CALL_TIMEOUT);
		c.ok = client.Unmount(c.v->name, c.v->id, c.err);
	};
	std::vector<std::thread> threads;
	for (auto &c: calls) {
		try {
			threads.emplace_back(unmount, std::ref(c));
		} catch (const std::system_error &) {
			unmount(c);
		}
	}
	for (auto &t: threads) {
		t.join();
	}

	for (const auto &c: calls) {
		if (c.ok) {
			dprintf(D_ALWAYS, "Unmounted volume %s\n", c.v->name.c_str());
			c.v->unmounted = true;
		} else {
			dprintf(D_ERROR, "Unmounting volume %s: %s\n", c.v->name.c_str(), c.err.c_str());
			add_error(*c.v, c.err);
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
		htcondor::VolumePluginClient client(v.socket, CALL_TIMEOUT);
		std::string err;
		if (v.left) {
			dprintf(D_ALWAYS, "Leaving volume %s\n", v.name.c_str());
		} else if (client.Remove(v.name, err)) {
			dprintf(D_ALWAYS, "Removed volume %s\n", v.name.c_str());
		} else {
			dprintf(D_ERROR, "Removing volume %s: %s\n", v.name.c_str(), err.c_str());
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
