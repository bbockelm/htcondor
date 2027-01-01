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

// condor_virtiofs_launcher: runs virtiofsd for one virtiofs export of a
// VM universe job, as the job's user.  libvirt starts it, through a
// per-VM wrapper that the VM GAHP writes, as
//
//   condor_virtiofs_launcher --uid=U --gid=G --base=DIR --virtiofsd=PATH
//       [--trusted-uid=C --trusted-gid=D] [--guest-uid=N [--guest-gid=M]]
//       [--plugin-mountpoint=PATH --plugin-dir=NAME]
//       -- <virtiofsd arguments from libvirt>
//
// With --trusted-uid, it first opens DIR as root and checks that no user
// other than root and C (and no group other than root and D) can write
// it or any directory above it.  It then switches to U and G for good,
// opens the --shared-dir libvirt passes, which must be DIR or below it,
// from that descriptor (or from DIR without --trusted-uid) with no
// symbolic link below DIR, and runs virtiofsd on the opened directory.
// virtiofsd always runs as the job's user, never as root.
//
// With --guest-uid, guest user N reads and writes as U, and every other
// guest user is squashed to U; otherwise libvirt's <idmap> maps guest
// root to U.  --guest-gid (default: N) does the same for groups.
//
// With --plugin-mountpoint=PATH --plugin-dir=NAME (which need
// --trusted-uid), it first moves to a mount namespace of its own and
// bind-mounts PATH, a Docker volume plugin's mountpoint,
// on <shared dir>/NAME, so that virtiofsd, and only it, sees the volume
// there.  Only root may be able to change the directories above PATH;
// NAME must be a directory below DIR.  It also takes a shared lock on
// DIR/lock@NAME, a file root owns, and leaves it open for virtiofsd and
// its children, so the starter can tell when they have all exited.

#include "condor_common.h"
#include "stl_string_utils.h"
#include "mount_volumes.h"
#include "vm_univ_utils.h"
#include "volume_plugin.h"

#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/mount.h>

#include <string>
#include <vector>

static const char *Me = "condor_virtiofs_launcher";

// Bind-mounts args.plugin_mountpoint on <shared dir>/<plugin dir>, in a
// new mount namespace that receives the host's mounts but sends none
// back.  Runs as root; the descriptors are opened in the new namespace,
// where the mounts are.
static bool
bind_plugin_mountpoint(const VirtiofsLauncherArgs &args, std::string &err)
{
	if (unshare(CLONE_NEWNS) != 0) {
		formatstr(err, "cannot create a mount namespace: %s", strerror(errno));
		return false;
	}
	if (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) {
		formatstr(err, "cannot make the mounts slaves: %s", strerror(errno));
		return false;
	}

	// The target: below the base, which root and the trusted ids own.
	int base_fd = htcondor::OpenVolumeBaseTrusted(args.base, (uid_t)args.trusted_uid,
		(gid_t)args.trusted_gid, err);
	if (base_fd < 0) {
		return false;
	}
	// The volume's lock: held, on purpose without close-on-exec, until
	// virtiofsd and all its children have exited.  The starter holds it
	// exclusively once it unmounts the volume.
	std::string lock = htcondor::PluginVolumeLockName(args.plugin_dir);
	int lock_fd = openat(base_fd, lock.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	struct stat st;
	if (lock_fd < 0 || fstat(lock_fd, &st) != 0) {
		formatstr(err, "cannot open %s/%s: %s", args.base.c_str(), lock.c_str(), strerror(errno));
		close(base_fd);
		return false;
	}
	if ( ! S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022) != 0) {
		formatstr(err, "%s/%s is not a file that only root can write", args.base.c_str(), lock.c_str());
		close(base_fd);
		return false;
	}
	if (flock(lock_fd, LOCK_SH | LOCK_NB) != 0) {
		formatstr(err, "cannot lock %s/%s (the volume is being unmounted?): %s",
			args.base.c_str(), lock.c_str(), strerror(errno));
		close(base_fd);
		return false;
	}

	std::string target = args.shared_dir + "/" + args.plugin_dir;
	int target_fd = htcondor::OpenVolumeDirBelow(base_fd, args.base, target, err);
	close(base_fd);
	if (target_fd < 0) {
		return false;
	}

	// The source: its parent and everything above that only root can
	// change.
	std::string mp = args.plugin_mountpoint;
	size_t slash = mp.rfind('/');
	std::string parent = slash == 0 ? "/" : mp.substr(0, slash);
	int parent_fd = htcondor::OpenVolumeBaseTrusted(parent, 0, 0, err);
	if (parent_fd < 0) {
		close(target_fd);
		return false;
	}
	int source_fd = htcondor::OpenVolumeDirBelow(parent_fd, parent, mp, err);
	close(parent_fd);
	if (source_fd < 0) {
		close(target_fd);
		return false;
	}

	std::string source_path, target_path;
	formatstr(source_path, "/proc/self/fd/%d", source_fd);
	formatstr(target_path, "/proc/self/fd/%d", target_fd);
	bool ok = mount(source_path.c_str(), target_path.c_str(), nullptr, MS_BIND, nullptr) == 0;
	if ( ! ok) {
		formatstr(err, "cannot bind-mount %s on %s: %s", mp.c_str(), target.c_str(), strerror(errno));
	}
	close(source_fd);
	close(target_fd);
	if (ok && mount(nullptr, target.c_str(), nullptr,
			MS_BIND | MS_REMOUNT | MS_NOSUID | MS_NODEV, nullptr) != 0) {
		formatstr(err, "cannot remount %s nosuid,nodev: %s", target.c_str(), strerror(errno));
		ok = false;
	}
	return ok;
}

int
main(int argc, char *argv[])
{
	VirtiofsLauncherArgs args;
	std::string err;
	int rc = parse_virtiofs_launcher_args(argc, argv, args, err);
	if (rc == 2) {
		fprintf(stderr, "%s: %s\nUsage: %s --uid=UID --gid=GID --base=DIR --virtiofsd=PATH "
			"[--trusted-uid=C --trusted-gid=D] [--guest-uid=N [--guest-gid=M]] "
			"[--plugin-mountpoint=PATH --plugin-dir=NAME] -- VIRTIOFSD-ARGS...\n", Me, err.c_str(), Me);
		return 2;
	}
	if (rc != 0) {
		fprintf(stderr, "%s: %s\n", Me, err.c_str());
		return 1;
	}

	// First, as the descriptors below must be of the new namespace's
	// mounts.
	if ( ! args.query && ! args.plugin_mountpoint.empty() && ! bind_plugin_mountpoint(args, err)) {
		fprintf(stderr, "%s: refusing to export %s: %s\n", Me, args.shared_dir.c_str(), err.c_str());
		return 1;
	}

	int base_fd = -1;
	if ( ! args.query && args.have_trusted) {
		base_fd = htcondor::OpenVolumeBaseTrusted(args.base, (uid_t)args.trusted_uid,
			(gid_t)args.trusted_gid, err);
		if (base_fd < 0) {
			fprintf(stderr, "%s: refusing to export %s: %s\n", Me, args.shared_dir.c_str(),
				err.c_str());
			return 1;
		}
	}

	// Become the job's user for good.
	struct passwd *pw = getpwuid((uid_t)args.uid);
	rc = pw ? initgroups(pw->pw_name, (gid_t)args.gid) : -1;
	if (rc != 0) {
		gid_t g = (gid_t)args.gid;
		rc = setgroups(1, &g);
	}
	if (rc != 0 || setresgid((gid_t)args.gid, (gid_t)args.gid, (gid_t)args.gid) != 0 ||
		setresuid((uid_t)args.uid, (uid_t)args.uid, (uid_t)args.uid) != 0) {
		fprintf(stderr, "%s: cannot switch to uid %lu gid %lu: %s\n", Me, args.uid, args.gid,
			strerror(errno));
		return 1;
	}
	if (getuid() != (uid_t)args.uid || geteuid() != (uid_t)args.uid ||
		getgid() != (gid_t)args.gid || getegid() != (gid_t)args.gid || setuid(0) == 0) {
		fprintf(stderr, "%s: uid switch did not take\n", Me);
		return 1;
	}

	// As the job's user, open the directory virtiofsd exports.
	if ( ! args.query) {
		int fd = base_fd >= 0 ?
			htcondor::OpenVolumeDirBelow(base_fd, args.base, args.shared_dir, err) :
			htcondor::OpenVolumeDirBelow(args.base, args.shared_dir, err);
		if (base_fd >= 0) {
			close(base_fd);
		}
		if (fd < 0) {
			fprintf(stderr, "%s: refusing to export %s: as uid %lu: %s\n", Me,
				args.shared_dir.c_str(), args.uid, err.c_str());
			return 1;
		}
		// virtiofsd 1.15 mounts over /proc before it opens the shared
		// directory, so hand it the directory as the working directory.
		if (fchdir(fd) != 0) {
			fprintf(stderr, "%s: fchdir: %s\n", Me, strerror(errno));
			return 1;
		}
		close(fd);
		args.virtiofsd_args[args.shared_dir_at] = "--shared-dir=.";
	}

	std::vector<char *> argv_out;
	for (auto &a: args.virtiofsd_args) {
		argv_out.push_back(a.data());
	}
	argv_out.push_back(nullptr);
	execv(args.virtiofsd.c_str(), argv_out.data());
	fprintf(stderr, "%s: cannot run %s: %s\n", Me, args.virtiofsd.c_str(), strerror(errno));
	return 1;
}
