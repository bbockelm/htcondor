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

// Support for Docker volume plugins (the VolumeDriver protocol of
// https://docs.docker.com/engine/extend/plugins_volume/), for plugins
// that listen on a Unix socket and are not managed by Docker.  The calls
// themselves are made by condor_volume_plugin.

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

// A starter that gets volumes from plugins for a job lists them in this
// file, relative to its slot directory (EXECUTE/dir_<pid>), until it has
// removed them.  The first line is PLUGIN_VOLUMES_RECORD_HEADER; each
// other line is one volume, as space-separated key=value fields:
//
//   kind=vm driver=<plugin> name=<volume> id=<mount id> tag=<tag>
//   uid=<job uid> state=creating|mounted|unmounted
//
// kind says what uses the volume and how to stop it: "vm" (a VM
// universe job's virtiofsd, which holds the volume's lock file) or "job" (a
// vanilla universe job's processes, which are in its cgroup).  A line of
// kind job also has cgroup=<name>, from below /sys/fs/cgroup; once the job
// has started, cgroup_id=<inode number> of that cgroup, as another job's
// may get the same name; and killed=1 once the cgroup's processes were
// killed and given time to exit.  Its tag is the volume's <NAME> in the
// configuration.  state
// "creating" means the volume may exist but was never mounted, and
// "mounted" that it may be mounted.  Other keys are kept as they are.
// Whoever changes a volume's state rewrites the record at once.
extern const char * const PLUGIN_VOLUMES_RECORD;
extern const char * const PLUGIN_VOLUMES_RECORD_HEADER;

// In the same directory, the lock file of the volume for a tag (no tag
// contains '@').  For kind vm, the virtiofs launcher holds a shared lock
// on it, which virtiofsd and its children inherit, so the starter can
// tell when no process still serves the volume.
std::string PluginVolumeLockName(const std::string &tag);
extern const char * const PLUGIN_VOLUME_LOCK_PREFIX;

enum class PluginVolumeState {
	Creating,
	Mounted,
	Unmounted,
};

struct PluginVolumeRecord {
	std::string kind{"vm"};
	std::string driver;
	std::string name;
	std::string id;
	std::string tag;
	unsigned long uid{0};
	PluginVolumeState state{PluginVolumeState::Mounted};
	// Fields with other keys, as key=value.
	std::vector<std::string> other;
};

// The text of a record of vols, with its header.
std::string FormatPluginVolumeRecord(const std::vector<PluginVolumeRecord> &vols);

// Parses one volume's line of a record.  Returns false if it is not
// valid: a field is not key=value, a key is repeated, or kind, driver,
// name, id, tag, uid or state is missing or bad.  Any lowercase word is
// a valid kind.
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

// Takes an exclusive lock on lock_fd, the lock file of the volume for
// tag.  If other processes hold the file's lock, kills (SIGKILL) every
// process whose user ids are all job_uid and that has a file of that name
// open, and waits up to wait_secs for the lock.  It reads only /proc, and
// does not look at the files that the processes have open.  On failure,
// sets err.  Must be called as root.
bool LockOutVolumeUsers(int lock_fd, const std::string &tag, unsigned long job_uid,
	int wait_secs, std::string &err);

// Replaces the record in directory dir_fd (owned by root, writable only
// by root) with vols, or removes it if vols is empty, and syncs it to
// disk.  Must be called as root.
bool WritePluginVolumeRecord(int dir_fd, const std::vector<PluginVolumeRecord> &vols,
	std::string &err);

// Opens <slot_dir>/htcondor/plugin-volumes, the directory of the record,
// if <slot_dir>/htcondor and every directory above it can be changed only
// by root and trusted_uid (or groups root and trusted_gid), and
// plugin-volumes is a directory that root owns and only root can write.
// Returns -1 if it does not exist or is not such a directory (err says
// which, or is empty if it does not exist).  Must be called as root.
int OpenPluginVolumeDir(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid,
	std::string &err);

// Whether slot_dir has a record (see OpenPluginVolumeDir()).
bool HasPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid);

// Reads the record in directory dir_fd (see OpenPluginVolumeDir()) into
// vols, skipping (and logging) bad lines.  No record is an empty one.
// Fails, with err set, if the record is not a regular file that only
// root can write, or its header is not PLUGIN_VOLUMES_RECORD_HEADER.
bool ReadPluginVolumeRecord(int dir_fd, std::vector<PluginVolumeRecord> &vols, std::string &err);

// Sets path to $(LIBEXEC)/condor_volume_plugin, and returns whether it
// is executable.  HTCondor calls volume plugins only through it.
bool FindVolumePluginHelper(std::string &path);

// Whether this machine can give vanilla universe jobs volumes from
// plugins (see JobVolumes in the starter).  If not, sets err.
bool JobVolumesSupported(std::string &err);

// The exit statuses of condor_volume_plugin.
enum VolumePluginHelperStatus {
	VOLUME_PLUGIN_OK = 0,
	// The plugin answered the call with an error.
	VOLUME_PLUGIN_FAILED = 1,
	// Bad arguments, or not run as root.
	VOLUME_PLUGIN_USAGE = 2,
	// The plugin could not be reached.
	VOLUME_PLUGIN_UNREACHABLE = 3,
	// The plugin gave no usable answer in time.
	VOLUME_PLUGIN_NO_ANSWER = 4,
	// cleanup: some volumes are left.
	VOLUME_PLUGIN_LEFT = 5,
};

// Whether a create that ended with condor_volume_plugin exit status
// status left no volume to remove: the plugin answered with an error, or
// was never called.
bool PluginCreateLeftNoVolume(int status);

#endif // !WIN32

// What the condor_startd renames a slot directory that records volumes
// from plugins to while it removes them: <name>.cleanup-<n>.
inline constexpr const char *SLOT_DIR_ASIDE = ".cleanup-";

// Removes everything in slot_dir except htcondor/plugin-volumes, which
// holds the record of volumes that are left, if slot_dir and every
// directory above it can be changed only by root and trusted_uid (or
// groups root and trusted_gid).  It follows no symbolic link below
// slot_dir and stays on slot_dir's file system.  Runs as root.
bool RemoveSlotDirExceptPluginVolumes(const std::string &slot_dir, uid_t trusted_uid,
	gid_t trusted_gid);

// How long, in seconds, the condor_startd keeps trying to remove the
// volumes from plugins that a slot directory records: a day.
const int PLUGIN_VOLUME_CLEANUP_LIMIT = 24 * 3600;

// How long, in seconds, the condor_startd waits after try number tries
// (1 for the first) before it tries again: five minutes, doubling up to
// an hour.
int PluginVolumeCleanupDelay(int tries);

} // namespace htcondor

#endif
