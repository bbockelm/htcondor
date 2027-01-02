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
#include "condor_config.h"
#include "stl_string_utils.h"
#include "safe_open.h"
#include "directory.h"
#include "mount_volumes.h"
#include "volume_plugin.h"

#include "picojson/picojson.h"

#if defined(LINUX)
#include "filesystem_remap.h"
#include "proc_family_direct_cgroup_v2.h"
#include <linux/capability.h>
#include <sys/prctl.h>
#endif

#include <chrono>
#include <map>
#include <string>
#include <vector>

#if !defined(WIN32)
#include <dirent.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/syscall.h>
#endif

namespace htcondor {

const char * const PLUGIN_VOLUMES_RECORD = "htcondor/plugin-volumes/record";
const char * const PLUGIN_VOLUMES_RECORD_HEADER = "htcondor-plugin-volumes 1";
// Its parts.
static const char * const RECORD_TOP = "htcondor";
static const char * const RECORD_DIR = "plugin-volumes";
static const char * const RECORD_LEAF = "record";
const char * const PLUGIN_VOLUME_LOCK_PREFIX = "lock@";

std::string
PluginVolumeLockName(const std::string &tag)
{
	return PLUGIN_VOLUME_LOCK_PREFIX + tag;
}

// Most bytes read from a plugin or a spec file.
static const size_t MAX_REPLY = 1 << 20;

bool
ValidVolumePluginName(std::string_view name)
{
	if (name.empty() || name.size() > 255 || ! isalnum((unsigned char)name[0])) {
		return false;
	}
	for (char c: name) {
		if ( ! isalnum((unsigned char)c) && c != '_' && c != '.' && c != '-') {
			return false;
		}
	}
	return true;
}

std::string
JsonQuote(std::string_view s)
{
	std::string out = "\"";
	for (char c: s) {
		unsigned char u = (unsigned char)c;
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (u < 0x20 || u == 0x7f) {
				formatstr_cat(out, "\\u%04x", u);
			} else {
				out += c;
			}
		}
	}
	return out + "\"";
}

#if !defined(WIN32)

// Reads a small file that root or the condor user wrote.
static bool
read_small_file(const std::string &path, std::string &contents)
{
	int fd = safe_open_no_create(path.c_str(), O_RDONLY);
	if (fd < 0) {
		return false;
	}
	contents.clear();
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0 && contents.size() < MAX_REPLY) {
		contents.append(buf, (size_t)n);
	}
	close(fd);
	return n == 0;
}

static bool
unix_address(const std::string &addr, std::string &socket_path, std::string &err)
{
	const std::string scheme = "unix://";
	if (addr.compare(0, scheme.size(), scheme) != 0 || addr.size() <= scheme.size() ||
		addr[scheme.size()] != '/') {
		formatstr(err, "address '%s' is not a unix:// address", addr.c_str());
		return false;
	}
	socket_path = addr.substr(scheme.size());
	return true;
}

bool
FindVolumePlugin(const std::string &name, std::string &socket_path, std::string &err,
	const VolumePluginPaths &paths)
{
	if ( ! ValidVolumePluginName(name)) {
		formatstr(err, "'%s' is not a valid plugin name", name.c_str());
		return false;
	}
	auto candidates = [&name](const std::string &dir, const char *ext) {
		return std::vector<std::string>{ dir + "/" + name + ext, dir + "/" + name + "/" + name + ext };
	};

	struct stat st;
	for (const auto &p: candidates(paths.sockets, ".sock")) {
		if (stat(p.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
			socket_path = p;
			return true;
		}
	}

	std::vector<std::string> specs;
	for (const auto &dir: paths.specs) {
		for (const char *ext: { ".spec", ".json" }) {
			auto c = candidates(dir, ext);
			specs.insert(specs.end(), c.begin(), c.end());
		}
	}
	for (const auto &p: specs) {
		if (stat(p.c_str(), &st) != 0) {
			continue;
		}
		std::string text;
		if ( ! read_small_file(p, text)) {
			formatstr(err, "cannot read %s: %s", p.c_str(), strerror(errno));
			return false;
		}
		std::string addr;
		if (p.size() > 5 && p.compare(p.size() - 5, 5, ".json") == 0) {
			picojson::value v;
			std::string perr = picojson::parse(v, text);
			if ( ! perr.empty() || ! v.is<picojson::object>()) {
				formatstr(err, "%s is not a JSON object", p.c_str());
				return false;
			}
			const auto &obj = v.get<picojson::object>();
			auto it = obj.find("Addr");
			if (it == obj.end() || ! it->second.is<std::string>()) {
				formatstr(err, "%s has no Addr", p.c_str());
				return false;
			}
			addr = it->second.get<std::string>();
		} else {
			addr = text;
		}
		trim(addr);
		std::string why;
		if ( ! unix_address(addr, socket_path, why)) {
			formatstr(err, "%s: %s", p.c_str(), why.c_str());
			return false;
		}
		return true;
	}
	formatstr(err, "no volume plugin %s in %s", name.c_str(), paths.sockets.c_str());
	for (const auto &dir: paths.specs) {
		err += " or " + dir;
	}
	return false;
}

// Reads at most max bytes of name in directory dir_fd.
static bool
read_small_at(int dir_fd, const char *name, size_t max, std::string &text)
{
	int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	text.clear();
	char buf[4096];
	ssize_t n;
	while (text.size() < max && (n = read(fd, buf, sizeof(buf))) > 0) {
		text.append(buf, (size_t)n);
	}
	close(fd);
	return true;
}

// Whether the real, effective, saved and file system user ids of the
// process whose /proc directory is pid_fd are all uid.
static bool
process_uids_are(int pid_fd, unsigned long uid)
{
	std::string status;
	if ( ! read_small_at(pid_fd, "status", 65536, status)) {
		return false;
	}
	size_t at = status.find("\nUid:");
	if (at == std::string::npos) {
		return false;
	}
	const char *p = status.c_str() + at + 5;
	for (int i = 0; i < 4; ++i) {
		char *end = nullptr;
		errno = 0;
		unsigned long id = strtoul(p, &end, 10);
		if (errno != 0 || end == p || id != uid) {
			return false;
		}
		p = end;
	}
	return true;
}

// Whether descriptor fd_name of the process whose /proc directory is
// pid_fd is a file named lock_name (with inode ino, where the system
// says), from the descriptor's link and fdinfo, without following it.
static bool
fd_is_lock(int pid_fd, int fd_dir_fd, const char *fd_name, const std::string &lock_name, ino_t ino)
{
	char target[PATH_MAX + 1];
	ssize_t n = readlinkat(fd_dir_fd, fd_name, target, sizeof(target) - 1);
	if (n <= 0) {
		return false;
	}
	std::string link(target, (size_t)n);
	const std::string deleted = " (deleted)";
	if (link.size() > deleted.size() && link.compare(link.size() - deleted.size(), deleted.size(), deleted) == 0) {
		link.resize(link.size() - deleted.size());
	}
	size_t slash = link.rfind('/');
	if (slash == std::string::npos || link.compare(slash + 1, std::string::npos, lock_name) != 0) {
		return false;
	}
	std::string info;
	std::string info_name = std::string("fdinfo/") + fd_name;
	if ( ! read_small_at(pid_fd, info_name.c_str(), 65536, info)) {
		return false;
	}
	size_t at = info.find("\nino:");
	if (at == std::string::npos) {
		// Older kernels do not say.
		return true;
	}
	return strtoull(info.c_str() + at + 5, nullptr, 10) == (unsigned long long)ino;
}

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
static int
open_pidfd(pid_t pid)
{
	return (int)syscall(SYS_pidfd_open, pid, 0);
}

static int
pidfd_kill(int pidfd)
{
	return (int)syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0);
}
#else
static int
open_pidfd(pid_t)
{
	errno = ENOSYS;
	return -1;
}

static int
pidfd_kill(int)
{
	errno = ENOSYS;
	return -1;
}
#endif

// Kills every process other than this one whose user ids are all uid and
// that has the lock file lock_name (inode ino) open.
static void
kill_lock_holders(const std::string &lock_name, ino_t ino, unsigned long uid)
{
	DIR *proc = opendir("/proc");
	if ( ! proc) {
		dprintf(D_ERROR, "Cannot read /proc: %s\n", strerror(errno));
		return;
	}
	pid_t me = getpid();
	struct dirent *de;
	while ((de = readdir(proc))) {
		char *end = nullptr;
		long pid = strtol(de->d_name, &end, 10);
		if (pid <= 0 || *end != '\0' || pid == (long)me) {
			continue;
		}
		// Opened first: if the pid is reused after this, the signal
		// goes nowhere.
		int pidfd = open_pidfd((pid_t)pid);
		if (pidfd < 0 && errno != ENOSYS) {
			continue;
		}
		int pid_fd = openat(dirfd(proc), de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		int fd_dir_fd = pid_fd < 0 ? -1 :
			openat(pid_fd, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		DIR *fd_dir = fd_dir_fd < 0 ? nullptr : fdopendir(fd_dir_fd);
		if ( ! fd_dir && fd_dir_fd >= 0) {
			close(fd_dir_fd);
		}
		if (fd_dir && process_uids_are(pid_fd, uid)) {
			struct dirent *fe;
			while ((fe = readdir(fd_dir))) {
				if (fe->d_name[0] == '.' || ! fd_is_lock(pid_fd, dirfd(fd_dir), fe->d_name, lock_name, ino)) {
					continue;
				}
				dprintf(D_ALWAYS, "Killing process %ld, which still serves a volume\n", pid);
				if (pidfd >= 0) {
					pidfd_kill(pidfd);
				} else {
					kill((pid_t)pid, SIGKILL);
				}
				break;
			}
		}
		if (fd_dir) {
			closedir(fd_dir);
		}
		if (pid_fd >= 0) {
			close(pid_fd);
		}
		if (pidfd >= 0) {
			close(pidfd);
		}
	}
	closedir(proc);
}

bool
LockOutVolumeUsers(int lock_fd, const std::string &tag, unsigned long job_uid, int wait_secs,
	std::string &err)
{
	if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
		return true;
	}
	if (errno != EWOULDBLOCK) {
		formatstr(err, "cannot lock the volume's lock file: %s", strerror(errno));
		return false;
	}
	if (job_uid == 0) {
		err = "the volume's lock is held, and the job's uid is 0";
		return false;
	}
	struct stat st;
	if (fstat(lock_fd, &st) != 0) {
		formatstr(err, "cannot stat the volume's lock file: %s", strerror(errno));
		return false;
	}
	kill_lock_holders(PluginVolumeLockName(tag), st.st_ino, job_uid);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait_secs);
	do {
		if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
			return true;
		}
		usleep(100 * 1000);
	} while (std::chrono::steady_clock::now() < deadline);
	err = "a process serving the volume did not exit";
	return false;
}

bool
WritePluginVolumeRecord(int dir_fd, const std::vector<PluginVolumeRecord> &vols, std::string &err)
{
	const char *leaf = RECORD_LEAF;
	if (vols.empty()) {
		if (unlinkat(dir_fd, leaf, 0) != 0 && errno != ENOENT) {
			formatstr(err, "cannot remove %s: %s", leaf, strerror(errno));
			return false;
		}
		fsync(dir_fd);
		return true;
	}
	std::string text = FormatPluginVolumeRecord(vols);
	static unsigned long serial = 0;
	std::string tmp;
	int fd = -1;
	for (int tries = 0; fd < 0 && tries < 100; ++tries) {
		formatstr(tmp, "%s.new.%d.%lu", leaf, (int)getpid(), serial++);
		fd = openat(dir_fd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0 && errno != EEXIST) {
			break;
		}
	}
	if (fd < 0) {
		formatstr(err, "cannot create %s: %s", tmp.c_str(), strerror(errno));
		return false;
	}
	bool ok = full_write(fd, text.data(), text.size()) == (ssize_t)text.size() && fsync(fd) == 0;
	if (close(fd) != 0) {
		ok = false;
	}
	if ( ! ok || renameat(dir_fd, tmp.c_str(), dir_fd, leaf) != 0) {
		formatstr(err, "cannot write %s: %s", leaf, strerror(errno));
		unlinkat(dir_fd, tmp.c_str(), 0);
		return false;
	}
	if (fsync(dir_fd) != 0) {
		formatstr(err, "cannot sync the directory of %s: %s", leaf, strerror(errno));
		return false;
	}
	return true;
}

int
OpenPluginVolumeDir(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid,
	std::string &err)
{
	err.clear();
	std::string dir = slot_dir;
	while (dir.size() > 1 && dir.back() == '/') {
		dir.pop_back();
	}
	std::string htcondor_dir = dir + "/" + RECORD_TOP;
	struct stat st;
	if (lstat(htcondor_dir.c_str(), &st) != 0 && (errno == ENOENT || errno == ENOTDIR)) {
		return -1;
	}
	int htcondor_fd = OpenVolumeBaseTrusted(htcondor_dir, trusted_uid, trusted_gid, err);
	if (htcondor_fd < 0) {
		return -1;
	}
	const char *leaf = RECORD_DIR;
	int fd = openat(htcondor_fd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	int open_errno = errno;
	close(htcondor_fd);
	if (fd < 0) {
		if (open_errno != ENOENT) {
			formatstr(err, "cannot open %s/%s: %s", htcondor_dir.c_str(), leaf,
				strerror(open_errno));
		}
		return -1;
	}
	if (fstat(fd, &st) != 0 || st.st_uid != 0 || (st.st_mode & 022) != 0) {
		formatstr(err, "%s/%s is not a directory that only root can write", htcondor_dir.c_str(),
			leaf);
		close(fd);
		return -1;
	}
	return fd;
}

bool
HasPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid)
{
	std::string err;
	int dir_fd = OpenPluginVolumeDir(slot_dir, trusted_uid, trusted_gid, err);
	if (dir_fd < 0) {
		if ( ! err.empty()) {
			dprintf(D_FULLDEBUG, "No record of volumes from plugins in %s: %s\n", slot_dir.c_str(), err.c_str());
		}
		return false;
	}
	const char *leaf = RECORD_LEAF;
	struct stat st;
	bool has = fstatat(dir_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0;
	close(dir_fd);
	return has;
}

bool
ReadPluginVolumeRecord(int dir_fd, std::vector<PluginVolumeRecord> &vols, std::string &err)
{
	vols.clear();
	const char *leaf = RECORD_LEAF;
	int fd = openat(dir_fd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT) {
			return true;
		}
		formatstr(err, "cannot open %s: %s", leaf, strerror(errno));
		return false;
	}
	struct stat st;
	std::string text;
	bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 &&
		(st.st_mode & 022) == 0 && st.st_size < (off_t)MAX_REPLY;
	if (ok) {
		char buf[4096];
		ssize_t n;
		while ((n = read(fd, buf, sizeof(buf))) > 0) {
			text.append(buf, (size_t)n);
		}
		ok = n == 0;
	}
	close(fd);
	if ( ! ok) {
		formatstr(err, "%s is not a file that only root can write", leaf);
		return false;
	}
	size_t nl = text.find('\n');
	if (nl == std::string::npos || text.compare(0, nl, PLUGIN_VOLUMES_RECORD_HEADER) != 0) {
		formatstr(err, "%s does not start with \"%s\"", leaf, PLUGIN_VOLUMES_RECORD_HEADER);
		return false;
	}
	for (const auto &line: StringTokenIterator(text.substr(nl + 1), "\n")) {
		PluginVolumeRecord rec;
		if ( ! ParsePluginVolumeRecordLine(line, rec)) {
			dprintf(D_ALWAYS, "Ignoring a bad line in %s\n", leaf);
			continue;
		}
		vols.push_back(rec);
	}
	return true;
}

bool
FindVolumePluginHelper(std::string &path)
{
	path.clear();
	std::string libexec;
	if ( ! param(libexec, "LIBEXEC")) {
		return false;
	}
	path = libexec + "/condor_volume_plugin";
	return access(path.c_str(), X_OK) == 0;
}

bool
JobVolumesSupported(std::string &err)
{
#if defined(LINUX)
	if ( ! can_switch_ids() || prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN) != 1) {
		err = "HTCondor does not run as root with CAP_SYS_ADMIN";
	} else if ( ! param_boolean("PER_JOB_NAMESPACES", true)) {
		err = "PER_JOB_NAMESPACES is false";
	} else if ( ! param_boolean("STARTER_NESTED_SCRATCH", true)) {
		err = "STARTER_NESTED_SCRATCH is false";
	} else if ( ! ProcFamilyDirectCgroupV2::can_create_cgroup_v2()) {
		err = "there is no writable version 2 cgroup";
	} else if ( ! FilesystemRemap::VolumeMappingSupported()) {
		err = "the kernel is older than Linux 5.12";
	} else {
		return true;
	}
#else
	err = "only Linux has them";
#endif
	return false;
}

bool
PluginCreateLeftNoVolume(int status)
{
	return status == VOLUME_PLUGIN_FAILED || status == VOLUME_PLUGIN_USAGE;
}

#endif // !WIN32

#if !defined(WIN32)
// Removes name in parent_fd (the directory parent_path) and, if it is a
// directory, everything in it, without following symbolic links and
// staying on file system dev.  On failure, sets err.
static bool
remove_tree_at(int parent_fd, const std::string &parent_path, const std::string &name, dev_t dev,
	int depth, std::string &err)
{
	std::string path = parent_path + "/" + name;
	struct stat st;
	if (fstatat(parent_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno == ENOENT) {
			return true;
		}
		formatstr(err, "cannot remove %s: %s", path.c_str(), strerror(errno));
		return false;
	}
	if (st.st_dev != dev) {
		formatstr(err, "not removing %s: it is on another file system", path.c_str());
		return false;
	}
	if ( ! S_ISDIR(st.st_mode)) {
		if (unlinkat(parent_fd, name.c_str(), 0) != 0 && errno != ENOENT) {
			formatstr(err, "cannot remove %s: %s", path.c_str(), strerror(errno));
			return false;
		}
		return true;
	}
	if (depth >= 256) {
		formatstr(err, "not removing %s: it is too deep", path.c_str());
		return false;
	}
	int fd = openat(parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	struct stat fst;
	if (fd >= 0 && (fstat(fd, &fst) != 0 || fst.st_dev != st.st_dev || fst.st_ino != st.st_ino)) {
		close(fd);
		formatstr(err, "not removing %s: it changed while it was removed", path.c_str());
		return false;
	}
	DIR *dir = fd >= 0 ? fdopendir(fd) : nullptr;
	if ( ! dir) {
		formatstr(err, "cannot remove %s: %s", path.c_str(), strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return false;
	}
	std::vector<std::string> names;
	struct dirent *ent;
	while ((ent = readdir(dir)) != nullptr) {
		if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
			names.emplace_back(ent->d_name);
		}
	}
	bool ok = true;
	for (const auto &entry: names) {
		if ( ! remove_tree_at(dirfd(dir), path, entry, dev, depth + 1, err)) {
			ok = false;
			break;
		}
	}
	closedir(dir);
	if (ok && unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR) != 0 && errno != ENOENT) {
		formatstr(err, "cannot remove %s: %s", path.c_str(), strerror(errno));
		ok = false;
	}
	return ok;
}

// Removes every entry of directory dir_fd (dir_path) except keep, if
// keep is a directory; dev is dir_fd's file system.  Logs what it could
// not remove.
static bool
remove_all_but(int dir_fd, const std::string &dir_path, const char *keep, dev_t dev)
{
	int fd = dup(dir_fd);
	DIR *dir = fd >= 0 ? fdopendir(fd) : nullptr;
	if ( ! dir) {
		dprintf(D_ALWAYS, "Cannot read %s: %s\n", dir_path.c_str(), strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return false;
	}
	std::vector<std::string> names;
	struct dirent *ent;
	while ((ent = readdir(dir)) != nullptr) {
		if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
			names.emplace_back(ent->d_name);
		}
	}
	closedir(dir);
	bool ok = true;
	for (const auto &name: names) {
		struct stat st;
		if (name == keep && fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
			S_ISDIR(st.st_mode)) {
			continue;
		}
		std::string err;
		if ( ! remove_tree_at(dir_fd, dir_path, name, dev, 0, err)) {
			dprintf(D_ALWAYS, "%s\n", err.c_str());
			ok = false;
		}
	}
	return ok;
}
#endif

bool
RemoveSlotDirExceptPluginVolumes([[maybe_unused]] const std::string &slot_dir,
	[[maybe_unused]] uid_t trusted_uid, [[maybe_unused]] gid_t trusted_gid)
{
#if defined(WIN32)
	return false;
#else
	std::string slot_path = slot_dir;
	while (slot_path.size() > 1 && slot_path.back() == '/') {
		slot_path.pop_back();
	}
	TemporaryPrivSentry sentry(PRIV_ROOT);
	std::string err;
	int slot_fd = OpenVolumeBaseTrusted(slot_path, trusted_uid, trusted_gid, err);
	struct stat st;
	if (slot_fd < 0 || fstat(slot_fd, &st) != 0) {
		dprintf(D_ALWAYS, "Cannot remove %s: %s\n", slot_path.c_str(),
			slot_fd < 0 ? err.c_str() : strerror(errno));
		if (slot_fd >= 0) {
			close(slot_fd);
		}
		return false;
	}
	bool ok = remove_all_but(slot_fd, slot_path, RECORD_TOP, st.st_dev);
	std::string top_path = slot_path + "/" + RECORD_TOP;
	int top_fd = openat(slot_fd, RECORD_TOP, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (top_fd >= 0) {
		struct stat tst;
		if (fstat(top_fd, &tst) != 0 || tst.st_dev != st.st_dev) {
			dprintf(D_ALWAYS, "Not removing what is in %s: it is on another file system\n", top_path.c_str());
			ok = false;
		} else {
			ok = remove_all_but(top_fd, top_path, RECORD_DIR, st.st_dev) && ok;
		}
		close(top_fd);
	} else if (errno != ENOENT) {
		dprintf(D_ALWAYS, "Cannot open %s: %s\n", top_path.c_str(), strerror(errno));
		ok = false;
	}
	close(slot_fd);
	return ok;
#endif
}

static const char *
PluginVolumeStateName(PluginVolumeState state)
{
	switch (state) {
	case PluginVolumeState::Creating: return "creating";
	case PluginVolumeState::Unmounted: return "unmounted";
	case PluginVolumeState::Mounted: break;
	}
	return "mounted";
}

static bool
ParsePluginVolumeState(const std::string &name, PluginVolumeState &state)
{
	for (auto st: { PluginVolumeState::Creating, PluginVolumeState::Mounted, PluginVolumeState::Unmounted }) {
		if (name == PluginVolumeStateName(st)) {
			state = st;
			return true;
		}
	}
	return false;
}

std::string
FormatPluginVolumeRecord(const std::vector<PluginVolumeRecord> &vols)
{
	std::string text = std::string(PLUGIN_VOLUMES_RECORD_HEADER) + "\n";
	for (const auto &v: vols) {
		formatstr_cat(text, "kind=%s driver=%s name=%s id=%s tag=%s uid=%lu state=%s", v.kind.c_str(),
			v.driver.c_str(), v.name.c_str(), v.id.c_str(), v.tag.c_str(), v.uid,
			PluginVolumeStateName(v.state));
		for (const auto &o: v.other) {
			text += " " + o;
		}
		text += "\n";
	}
	return text;
}

bool
ParsePluginVolumeRecordLine(const std::string &line, PluginVolumeRecord &rec)
{
	std::map<std::string, std::string> f;
	std::vector<std::string> other;
	for (const auto &w: StringTokenIterator(line, " ")) {
		size_t eq = w.find('=');
		if (eq == std::string::npos || eq == 0) {
			return false;
		}
		std::string key = w.substr(0, eq);
		if ( ! f.emplace(key, w.substr(eq + 1)).second) {
			return false;
		}
		if (key != "kind" && key != "driver" && key != "name" && key != "id" && key != "tag" &&
			key != "uid" && key != "state") {
			other.push_back(w);
		}
	}
	for (const char *key: { "kind", "driver", "name", "id", "tag", "uid", "state" }) {
		if ( ! f.count(key)) {
			return false;
		}
	}
	const std::string &kind = f["kind"], &tag = f["tag"], &state = f["state"], &uid_text = f["uid"];
	PluginVolumeState rec_state = PluginVolumeState::Mounted;
	if (kind.empty() || kind.find_first_not_of("abcdefghijklmnopqrstuvwxyz") != std::string::npos ||
		! ValidVolumePluginName(f["driver"]) || ! ValidPluginVolumeName(f["name"]) || f["id"].empty() ||
		tag.empty() || tag == "." || tag == ".." || tag.find_first_of("/@") != std::string::npos ||
		! ParsePluginVolumeState(state, rec_state)) {
		return false;
	}
	char *end = nullptr;
	errno = 0;
	unsigned long uid = strtoul(uid_text.c_str(), &end, 10);
	if (errno != 0 || *end != '\0' || ! isdigit((unsigned char)uid_text[0]) || uid == 0) {
		return false;
	}
	rec.kind = kind;
	rec.driver = f["driver"];
	rec.name = f["name"];
	rec.id = f["id"];
	rec.tag = tag;
	rec.uid = uid;
	rec.state = rec_state;
	rec.other = other;
	return true;
}

int
PluginVolumeCleanupDelay(int tries)
{
	int delay = 300;
	for (int i = 1; i < tries && delay < 3600; ++i) {
		delay *= 2;
	}
	return std::min(delay, 3600);
}

} // namespace htcondor
