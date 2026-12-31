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

#ifndef _CONDOR_VOLUME_PLUGIN_H
#define _CONDOR_VOLUME_PLUGIN_H

// A client for Docker volume plugins (the VolumeDriver protocol of
// https://docs.docker.com/engine/extend/plugins_volume/), for plugins
// that listen on a Unix socket and are not managed by Docker.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace htcondor {

// A plugin name: 1 to 255 bytes of letters, digits, '_', '.' and '-',
// starting with a letter or digit.
bool ValidVolumePluginName(std::string_view name);

// s as a JSON string, with its quotes.
std::string JsonQuote(std::string_view s);

// A starter that gets plugin volumes for a VM job lists them in this
// file, relative to its slot directory (EXECUTE/dir_<pid>), one per line
// as "<driver> <volume name> <mount id>", until it has removed them.
extern const char * const VM_PLUGIN_VOLUMES_RECORD;

// In the same directory, the lock file of the volume for a guest's tag
// (no tag contains '@').  The virtiofs launcher holds a shared lock on
// it, which virtiofsd and its children inherit, so the starter can tell
// when no process still serves the volume.
std::string PluginVolumeLockName(const std::string &tag);
extern const char * const VM_PLUGIN_VOLUME_LOCK_PREFIX;

struct PluginVolumeRecord {
	std::string driver;
	std::string name;
	std::string id;
};

#if !defined(WIN32)

// Where dockerd looks for such plugins.
struct VolumePluginPaths {
	std::string sockets{"/run/docker/plugins"};
	std::vector<std::string> specs{"/etc/docker/plugins", "/usr/lib/docker/plugins"};
};

// Finds the Unix socket of plugin name as dockerd does: a socket
// <sockets>/<name>.sock or <sockets>/<name>/<name>.sock, else the first of
// <dir>/<name>.spec, <dir>/<name>/<name>.spec, <dir>/<name>.json and
// <dir>/<name>/<name>.json in each specs directory.  A .spec file holds
// the plugin's address; a .json file has it as "Addr".  Only unix://
// addresses are accepted.  On failure, sets err.
bool FindVolumePlugin(const std::string &name, std::string &socket_path,
	std::string &err, const VolumePluginPaths &paths = VolumePluginPaths());

// Calls on one plugin.  Each call connects to the socket, sends one HTTP
// POST, and fails if the whole exchange takes longer than timeout
// seconds, if the reply is not HTTP status 200 with a JSON object, or if
// the object's Err is not empty.  Each blocks the calling thread.
class VolumePluginClient {
public:
	VolumePluginClient(const std::string &socket_path, int timeout)
		: m_socket(socket_path), m_timeout(timeout) {}

	void setTimeout(int timeout) { m_timeout = timeout; }

	bool Create(const std::string &name,
		const std::vector<std::pair<std::string, std::string>> &opts, std::string &err);
	bool Mount(const std::string &name, const std::string &id,
		std::string &mountpoint, std::string &err);
	bool Unmount(const std::string &name, const std::string &id, std::string &err);
	bool Remove(const std::string &name, std::string &err);

	// POSTs body to /<method> and returns the reply's body.
	bool Call(const std::string &method, const std::string &body,
		std::string &reply, std::string &err);

private:
	std::string m_socket;
	int m_timeout;
};

// Takes an exclusive lock on lock_fd, a volume's lock file.  If other
// processes hold the file's lock, kills (SIGKILL) every other process
// that has the file open, and waits up to wait_secs for the lock.  On
// failure, sets err.  Must be called as root to kill other users'
// processes.
bool LockOutVolumeUsers(int lock_fd, int wait_secs, std::string &err);

// Replaces the record in directory dir_fd (owned by root, writable only
// by root) with vols.  Must be called as root.
bool WritePluginVolumeRecord(int dir_fd, const std::vector<PluginVolumeRecord> &vols,
	std::string &err);

// Unmounts and removes the volumes in the record below slot_dir, if
// there is one, and removes the record.  First, it locks out (see
// LockOutVolumeUsers) the processes that still serve the volumes.  A record that root does not own
// is ignored.  Each call to a plugin has timeout seconds.  For the
// condor_startd, when it cleans up after a starter that did not.
void CleanupPluginVolumeRecord(const std::string &slot_dir, int timeout,
	const VolumePluginPaths &paths = VolumePluginPaths());

#endif // !WIN32

} // namespace htcondor

#endif
