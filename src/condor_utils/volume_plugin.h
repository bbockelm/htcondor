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
// as "<driver> <volume name> <mount id> <tag> <job uid> <state>", until
// it has removed them.  The state is "mounted" (the volume may be
// mounted) or "unmounted".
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
	std::string tag;
	unsigned long uid{0};
	bool unmounted{false};
};

// The text of a record of vols.
std::string FormatPluginVolumeRecord(const std::vector<PluginVolumeRecord> &vols);

// Parses one line of a record.  Returns false if it is not valid.
bool ParsePluginVolumeRecordLine(const std::string &line, PluginVolumeRecord &rec);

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

// Takes an exclusive lock on lock_fd, the lock file of the volume for
// tag.  If other processes hold the file's lock, kills (SIGKILL) every
// process whose user ids are all job_uid and that has a file of that name
// open, and waits up to wait_secs for the lock.  It reads only /proc, and
// does not look at the files that the processes have open.  On failure,
// sets err.  Must be called as root.
bool LockOutVolumeUsers(int lock_fd, const std::string &tag, unsigned long job_uid,
	int wait_secs, std::string &err);

// Replaces the record in directory dir_fd (owned by root, writable only
// by root) with vols, or removes it if vols is empty.  Must be called as
// root.
bool WritePluginVolumeRecord(int dir_fd, const std::vector<PluginVolumeRecord> &vols,
	std::string &err);

// Opens <slot_dir>/htcondor/vm-volumes, the directory of the record, if
// <slot_dir>/htcondor and every directory above it can be changed only by
// root and trusted_uid (or groups root and trusted_gid), and vm-volumes is
// a directory that root owns and only root can write.  Returns -1 if it
// does not exist or is not such a directory (err says which, or is empty
// if it does not exist).  Must be called as root.
int OpenPluginVolumeDir(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid,
	std::string &err);

// Whether slot_dir has a record (see OpenPluginVolumeDir()).
bool HasPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid);

// For each volume in the record below slot_dir, if there is one: locks
// out (see LockOutVolumeUsers) the processes that still serve it, then
// unmounts and removes it.  A volume that cannot be locked out is not
// unmounted, and a volume that cannot be unmounted is not removed; both
// stay in the record, with their lock files, as does a volume whose
// removal failed.  The record is removed when no volume is left.  Each
// call to a plugin has timeout seconds.  Returns false if volumes are
// left.  Must be called as root.
bool CleanupPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid,
	gid_t trusted_gid, int timeout, const VolumePluginPaths &paths = VolumePluginPaths());

// condor_virtiofs_launcher --cleanup-plugin-volumes=SLOT_DIR
//     --trusted-uid=C --trusted-gid=D --timeout=SECONDS
// which the condor_startd runs as root: CleanupPluginVolumeRecord() for
// SLOT_DIR, C and D, with SECONDS for each call to a plugin.  Takes the
// arguments from argv[1], and returns the exit status: 0 if no volume is
// left, 3 if some are, and 2 (with a message, prefixed with me, on
// stderr) for bad arguments or if not run as root.
int CleanupPluginVolumesCommand(int argc, char *argv[], const char *me);

#endif // !WIN32

// Removes everything in slot_dir except htcondor/vm-volumes, which holds
// the record of volumes that are left.  Runs as root.
bool RemoveSlotDirExceptPluginVolumes(const std::string &slot_dir);

} // namespace htcondor

#endif
