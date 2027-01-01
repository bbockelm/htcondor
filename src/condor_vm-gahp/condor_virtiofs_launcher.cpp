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
//       [--plugin-mountpoint=PATH --plugin-dir=NAME] [--launcher-sandbox]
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
// virtiofsd isolates itself with --sandbox=namespace, which needs user
// namespaces that a process without privileges can create.  Where they
// are not available, the VM GAHP passes --launcher-sandbox: the launcher
// opens the directory as U, builds the same sandbox as root (new mount,
// PID, network and IPC namespaces, and a root holding only the
// directory, /proc and a read-only /usr), switches to U and G for good,
// and runs virtiofsd there with --sandbox=none.
//
// With --guest-uid, guest user N reads and writes as U, and every other
// guest user is squashed to U; otherwise guest root reads and writes as
// U, through libvirt's <idmap> or, with --launcher-sandbox, through
// virtiofsd's --translate-uid.  --guest-gid (default: N) does the same
// for groups.
//
// With --plugin-mountpoint=PATH --plugin-dir=NAME (which need
// --trusted-uid), it first moves to a mount namespace of its own and
// bind-mounts PATH, a Docker volume plugin's mountpoint,
// on <shared dir>/NAME, so that virtiofsd, and only it, sees the volume
// there.  Only root may be able to change the directories above PATH;
// NAME must be a directory below DIR.  It also takes a shared lock on
// DIR/lock@NAME, a file root owns, and leaves it open for virtiofsd and
// its children, so the starter can tell when they have all exited.  With
// --launcher-sandbox, the bind mount goes into virtiofsd's root with the
// directory, and only virtiofsd, not the launcher's parent, keeps the
// lock.

#include "condor_common.h"
#include "mount_volumes.h"
#include "safe_open.h"
#include "stl_string_utils.h"
#include "vm_univ_utils.h"
#include "virtiofs_sandbox.h"
#include "volume_plugin.h"

#include <grp.h>
#include <linux/capability.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <string>
#include <vector>

namespace vs = vfs_sandbox;

static const char *Me = "condor_virtiofs_launcher";

extern char **environ;

// Sets the job's supplementary groups, as root.
static bool
set_job_groups(const VirtiofsLauncherArgs &args)
{
	struct passwd *pw = getpwuid((uid_t)args.uid);
	if (pw && initgroups(pw->pw_name, (gid_t)args.gid) == 0) {
		return true;
	}
	gid_t g = (gid_t)args.gid;
	return setgroups(1, &g) == 0;
}

// Becomes the job's user for good, keeping the groups set_job_groups()
// set, and checks that root cannot be regained.
static bool
become_job_user(const VirtiofsLauncherArgs &args)
{
	uid_t uid = (uid_t)args.uid;
	gid_t gid = (gid_t)args.gid;
	if (setresgid(gid, gid, gid) != 0 || setresuid(uid, uid, uid) != 0) {
		fprintf(stderr, "%s: cannot switch to uid %lu gid %lu: %s\n", Me, args.uid, args.gid,
			strerror(errno));
		return false;
	}
	uid_t ru, eu, su;
	gid_t rg, eg, sg;
	if (getresuid(&ru, &eu, &su) != 0 || getresgid(&rg, &eg, &sg) != 0 ||
		ru != uid || eu != uid || su != uid || rg != gid || eg != gid || sg != gid ||
		setuid(0) == 0) {
		fprintf(stderr, "%s: uid switch did not take\n", Me);
		return false;
	}
	return true;
}

// Raises the limit on open files, as root, to what virtiofsd asks for
// (the smaller of 1000000 and fs.nr_open), which it cannot do itself as
// the job's user.
static void
raise_nofile_limit()
{
	rlim_t want = 1000000;
	int fd = safe_open_no_create("/proc/sys/fs/nr_open", O_RDONLY);
	if (fd >= 0) {
		char buf[32];
		ssize_t n = full_read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			buf[n] = '\0';
			unsigned long long nr_open = strtoull(buf, nullptr, 10);
			if (nr_open > 0 && nr_open < want) {
				want = (rlim_t)nr_open;
			}
		}
	}
	struct rlimit rl;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_max != RLIM_INFINITY && rl.rlim_max < want) {
		rl.rlim_max = want;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
			fprintf(stderr, "%s: cannot raise the limit on open files to %llu: %s\n", Me,
				(unsigned long long)want, strerror(errno));
		}
	}
}

// --launcher-sandbox: the sandbox virtiofsd builds with
// --sandbox=namespace, built as root.  Every step uses descriptors or
// paths that only root controls ("/", "/usr", "/lib", "/lib64", "." and
// names in the new root); none uses a path the job can change.

// Moves to a new mount namespace and, with sandbox, new PID, network and
// IPC namespaces, as root.  This comes before the launcher opens any
// directory to mount: open_tree() copies only mounts of the caller's
// namespace, so a directory must be opened in the namespace where it is
// mounted.  Mounts made here below the directory to export, before
// run_sandboxed(), go with it into virtiofsd's root.  The mount namespace
// receives the host's mounts but sends none back.  The PID namespace
// applies to the child run_sandboxed() forks.
static bool
enter_namespaces(bool sandbox, std::string &err)
{
	int flags = CLONE_NEWNS;
	if (sandbox) {
		flags |= CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC;
	}
	if (unshare(flags) != 0) {
		formatstr(err, "cannot create new namespaces: %s", strerror(errno));
		return false;
	}
	if (mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0) {
		formatstr(err, "cannot make the mounts slaves: %s", strerror(errno));
		return false;
	}
	return true;
}

// Bind-mounts args.plugin_mountpoint on <shared dir>/<plugin dir>, in the
// mount namespace enter_namespaces() made.  Runs as root; the descriptors
// are opened in the new namespace, where the mounts are.
static bool
bind_plugin_mountpoint(const VirtiofsLauncherArgs &args, std::string &err)
{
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

	// The target is opened by name from its parent, before and after the
	// bind mount, so that the second open finds the new mount.
	std::string target = args.shared_dir + "/" + args.plugin_dir;
	int target_parent_fd = htcondor::OpenVolumeDirBelow(base_fd, args.base, args.shared_dir, err);
	close(base_fd);
	if (target_parent_fd < 0) {
		return false;
	}
	auto open_target = [&]() {
		return openat(target_parent_fd, args.plugin_dir.c_str(),
			O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	};
	int target_fd = open_target();
	if (target_fd < 0) {
		formatstr(err, "cannot open %s: %s", target.c_str(), strerror(errno));
		close(target_parent_fd);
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
		close(target_parent_fd);
		return false;
	}
	int source_fd = htcondor::OpenVolumeDirBelow(parent_fd, parent, mp, err);
	close(parent_fd);
	if (source_fd < 0) {
		close(target_fd);
		close(target_parent_fd);
		return false;
	}

	// The bind mount keeps the source mount's flags, such as read-only,
	// and adds nosuid and nodev.
	struct statvfs sv;
	unsigned long flags = MS_BIND | MS_REMOUNT | MS_NOSUID | MS_NODEV;
	bool ok = fstatvfs(source_fd, &sv) == 0;
	if ( ! ok) {
		formatstr(err, "cannot read the mount flags of %s: %s", mp.c_str(), strerror(errno));
	} else {
		const struct { unsigned long st, ms; } flag_map[] = {
			{ ST_RDONLY, MS_RDONLY }, { ST_NOEXEC, MS_NOEXEC }, { ST_NOATIME, MS_NOATIME },
			{ ST_NODIRATIME, MS_NODIRATIME }, { ST_RELATIME, MS_RELATIME },
		};
		for (const auto &f: flag_map) {
			if (sv.f_flag & f.st) {
				flags |= f.ms;
			}
		}
		if ( ! (sv.f_flag & (ST_NOATIME | ST_RELATIME))) {
			flags |= MS_STRICTATIME;
		}
	}

	std::string source_path, target_path;
	formatstr(source_path, "/proc/self/fd/%d", source_fd);
	formatstr(target_path, "/proc/self/fd/%d", target_fd);
	if (ok && mount(source_path.c_str(), target_path.c_str(), nullptr, MS_BIND, nullptr) != 0) {
		formatstr(err, "cannot bind-mount %s on %s: %s", mp.c_str(), target.c_str(), strerror(errno));
		ok = false;
	}
	close(source_fd);
	close(target_fd);
	int mounted_fd = ok ? open_target() : -1;
	close(target_parent_fd);
	if (ok && mounted_fd < 0) {
		formatstr(err, "cannot open %s: %s", target.c_str(), strerror(errno));
		ok = false;
	}
	if (ok) {
		formatstr(target_path, "/proc/self/fd/%d", mounted_fd);
		if (mount(nullptr, target_path.c_str(), nullptr, flags, nullptr) != 0) {
			formatstr(err, "cannot remount %s nosuid,nodev: %s", target.c_str(), strerror(errno));
			ok = false;
		}
	}
	if (mounted_fd >= 0) {
		close(mounted_fd);
	}
	return ok;
}

// Opens the directory to export as the job's user, with the groups
// set_job_groups() set, and returns to root.
static int
open_shared_dir_as_user(const VirtiofsLauncherArgs &args, int base_fd, std::string &err)
{
	if (setresgid((gid_t)-1, (gid_t)args.gid, (gid_t)-1) != 0 ||
		setresuid((uid_t)-1, (uid_t)args.uid, (uid_t)-1) != 0) {
		formatstr(err, "cannot switch to uid %lu: %s", args.uid, strerror(errno));
		return -1;
	}
	int fd = base_fd >= 0 ?
		htcondor::OpenVolumeDirBelow(base_fd, args.base, args.shared_dir, err) :
		htcondor::OpenVolumeDirBelow(args.base, args.shared_dir, err);
	if (setresuid((uid_t)-1, 0, (uid_t)-1) != 0 || setresgid((gid_t)-1, 0, (gid_t)-1) != 0) {
		fprintf(stderr, "%s: cannot return to root: %s\n", Me, strerror(errno));
		_exit(1);
	}
	return fd;
}

// A read-only, nosuid, nodev copy of the host's dir (with the mounts
// below it), detached, or -1.
static int
clone_read_only(const char *dir, std::string &err)
{
	int fd = vs::open_tree(AT_FDCWD, dir, vs::OPEN_TREE_CLONE_ | O_CLOEXEC | vs::AT_RECURSIVE_);
	if (fd < 0) {
		formatstr(err, "cannot copy the mount of %s: %s", dir, strerror(errno));
		return -1;
	}
	if (vs::mount_setattr(fd, "", AT_EMPTY_PATH | vs::AT_RECURSIVE_,
			vs::MOUNT_ATTR_RDONLY_ | vs::MOUNT_ATTR_NOSUID_ | vs::MOUNT_ATTR_NODEV_) != 0) {
		formatstr(err, "cannot make the copy of %s read-only: %s", dir, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

// Mounts the detached mount tree at name, a new directory below root_fd.
static bool
attach_at(int root_fd, const char *name, int tree_fd, mode_t mode, std::string &err)
{
	if (mkdirat(root_fd, name, mode) != 0 ||
		vs::move_mount(tree_fd, "", root_fd, name, vs::MOVE_MOUNT_F_EMPTY_PATH_) != 0) {
		formatstr(err, "cannot mount /%s in virtiofsd's root: %s", name, strerror(errno));
		return false;
	}
	return true;
}

// The host's /lib or /lib64 (dir, without the slash) in the new root: the
// same symbolic link (into /usr on most distributions), or a read-only
// copy of the directory.
static bool
add_lib_dir(int root_fd, const char *dir, std::string &err)
{
	std::string host = std::string("/") + dir;
	char target[PATH_MAX];
	ssize_t n = readlink(host.c_str(), target, sizeof(target) - 1);
	if (n >= 0) {
		target[n] = '\0';
		if (symlinkat(target, root_fd, dir) != 0) {
			formatstr(err, "cannot link /%s in virtiofsd's root: %s", dir, strerror(errno));
			return false;
		}
		return true;
	}
	if (errno == ENOENT) {
		return true;
	}
	int tree = clone_read_only(host.c_str(), err);
	if (tree < 0) {
		return false;
	}
	bool ok = attach_at(root_fd, dir, tree, 0755, err);
	close(tree);
	return ok;
}

// Builds virtiofsd's root, a read-only tmpfs holding
//
//   /shared  the directory to export (shared_fd), with the mounts below it
//   /proc    a new proc for the new PID namespace, read-only
//   /usr     the host's, read-only, with /lib and /lib64, for the dynamic
//            loader and the libraries virtiofsd links
//
// and mounts it over the directory to export, where pivot_root() can
// reach it.  Runs as root, in the new PID namespace (for /proc).  Returns
// the root's descriptor or -1.
static int
build_root(int shared_fd, std::string &err)
{
	int shared = vs::open_tree(shared_fd, "",
		vs::OPEN_TREE_CLONE_ | O_CLOEXEC | vs::AT_RECURSIVE_ | AT_EMPTY_PATH);
	if (shared < 0) {
		formatstr(err, "cannot copy the mount of the shared directory: %s", strerror(errno));
		return -1;
	}
	int usr = clone_read_only("/usr", err);
	if (usr < 0) {
		close(shared);
		return -1;
	}

	int root = -1;
	int fs = vs::fsopen("tmpfs", vs::FSOPEN_CLOEXEC_);
	if (fs < 0 || vs::fsconfig(fs, vs::FSCONFIG_SET_STRING_, "mode", "0755", 0) != 0 ||
		vs::fsconfig(fs, vs::FSCONFIG_SET_STRING_, "size", "64k", 0) != 0 ||
		vs::fsconfig(fs, vs::FSCONFIG_CMD_CREATE_, nullptr, nullptr, 0) != 0 ||
		(root = vs::fsmount(fs, vs::FSMOUNT_CLOEXEC_,
			vs::MOUNT_ATTR_NOSUID_ | vs::MOUNT_ATTR_NODEV_ | vs::MOUNT_ATTR_NOEXEC_)) < 0 ||
		vs::move_mount(root, "", shared_fd, "",
			vs::MOVE_MOUNT_F_EMPTY_PATH_ | vs::MOVE_MOUNT_T_EMPTY_PATH_) != 0) {
		formatstr(err, "cannot mount a tmpfs for virtiofsd's root: %s", strerror(errno));
		if (fs >= 0) {
			close(fs);
		}
		if (root >= 0) {
			close(root);
		}
		close(shared);
		close(usr);
		return -1;
	}
	close(fs);

	bool ok = attach_at(root, "shared", shared, 0755, err) &&
		attach_at(root, "usr", usr, 0755, err) &&
		add_lib_dir(root, "lib", err) && add_lib_dir(root, "lib64", err);
	close(shared);
	close(usr);

	// A new proc, which shows only this PID namespace.
	if (ok) {
		int proc = -1;
		fs = vs::fsopen("proc", vs::FSOPEN_CLOEXEC_);
		ok = fs >= 0 && vs::fsconfig(fs, vs::FSCONFIG_CMD_CREATE_, nullptr, nullptr, 0) == 0 &&
			(proc = vs::fsmount(fs, vs::FSMOUNT_CLOEXEC_, vs::MOUNT_ATTR_RDONLY_ |
				vs::MOUNT_ATTR_NOSUID_ | vs::MOUNT_ATTR_NODEV_ | vs::MOUNT_ATTR_NOEXEC_)) >= 0;
		if ( ! ok) {
			formatstr(err, "cannot mount proc: %s", strerror(errno));
		}
		if (fs >= 0) {
			close(fs);
		}
		ok = ok && attach_at(root, "proc", proc, 0555, err);
		if (proc >= 0) {
			close(proc);
		}
	}

	if (ok && vs::mount_setattr(root, "", AT_EMPTY_PATH, vs::MOUNT_ATTR_RDONLY_) != 0) {
		formatstr(err, "cannot make virtiofsd's root read-only: %s", strerror(errno));
		ok = false;
	}
	if ( ! ok) {
		close(root);
		return -1;
	}
	return root;
}

// Makes root_fd the root directory and the working directory, and
// detaches the old root, as virtiofsd's --sandbox=namespace does.
static bool
switch_root(int root_fd, std::string &err)
{
	int old_root = open("/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (old_root < 0) {
		formatstr(err, "cannot open /: %s", strerror(errno));
		return false;
	}
	bool ok = fchdir(root_fd) == 0 && syscall(SYS_pivot_root, ".", ".") == 0 &&
		fchdir(old_root) == 0 && mount(nullptr, ".", nullptr, MS_REC | MS_SLAVE, nullptr) == 0 &&
		umount2(".", MNT_DETACH) == 0 && fchdir(root_fd) == 0;
	if ( ! ok) {
		formatstr(err, "cannot switch to virtiofsd's root: %s", strerror(errno));
	}
	close(old_root);
	return ok;
}

// Drops every capability from the bounding set, as root.
static bool
drop_bounding_set(std::string &err)
{
	for (int cap = 0; cap < 64; ++cap) {
		if (prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) != 0 && errno != EINVAL) {
			formatstr(err, "cannot drop capability %d from the bounding set: %s", cap, strerror(errno));
			return false;
		}
	}
	return true;
}

// Whether the process holds no capabilities at all.
static bool
no_capabilities()
{
	struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct data[2];
	memset(data, 0, sizeof(data));
	if (syscall(SYS_capget, &header, data) != 0) {
		return false;
	}
	for (const auto &d: data) {
		if (d.effective != 0 || d.permitted != 0 || d.inheritable != 0) {
			return false;
		}
	}
	return true;
}

static volatile sig_atomic_t Child = 0;

static void
forward_signal(int /*sig*/)
{
	if (Child > 0) {
		kill(Child, SIGTERM);
	}
}

static const int ForwardedSignals[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT };

// The parent, which libvirt knows as virtiofsd: drops to the job's user,
// passes SIGTERM, SIGHUP, SIGINT and SIGQUIT on to the child as SIGTERM,
// and exits as the child does.  If the parent is killed, the child gets
// SIGKILL.  keep_fd is the pipe that tells the child the parent is alive.
[[noreturn]] static void
wait_for_child(const VirtiofsLauncherArgs &args, pid_t child, int keep_fd, const sigset_t &old_mask)
{
	// Only the child keeps the shared directory, virtiofsd, and libvirt's
	// socket.
	if (keep_fd > 3) {
		vs::close_range(3, (unsigned)keep_fd - 1);
	}
	vs::close_range((unsigned)keep_fd + 1, ~0U);
	if ( ! become_job_user(args) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		kill(child, SIGKILL);
		_exit(1);
	}
	Child = child;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = forward_signal;
	sigemptyset(&sa.sa_mask);
	for (int sig: ForwardedSignals) {
		sigaction(sig, &sa, nullptr);
	}
	sigprocmask(SIG_SETMASK, &old_mask, nullptr);

	int status = 0;
	pid_t pid;
	while ((pid = waitpid(child, &status, 0)) < 0 && errno == EINTR) {
	}
	if (pid != child) {
		_exit(1);
	}
	if (WIFEXITED(status)) {
		_exit(WEXITSTATUS(status));
	}
	if (WIFSIGNALED(status)) {
		fprintf(stderr, "%s: virtiofsd was killed by signal %d\n", Me, WTERMSIG(status));
		_exit(128 + WTERMSIG(status));
	}
	_exit(1);
}

// Builds virtiofsd's sandbox and runs it there as the job's user.  As
// root: forks the child that is PID 1 of the new PID namespace, which
// builds virtiofsd's root, switches to it, drops every capability from
// the bounding set and sets no_new_privs, becomes the job's user for good,
// and runs exe_fd (virtiofsd, opened before the switch).  Returns only on
// error.
static void
run_sandboxed(const VirtiofsLauncherArgs &args, int shared_fd, int exe_fd,
	std::vector<char *> &argv_out)
{
	std::string err;
	int alive[2];
	if (pipe2(alive, O_CLOEXEC) != 0) {
		fprintf(stderr, "%s: pipe: %s\n", Me, strerror(errno));
		return;
	}
	sigset_t block, old_mask;
	sigemptyset(&block);
	for (int sig: ForwardedSignals) {
		sigaddset(&block, sig);
	}
	sigprocmask(SIG_BLOCK, &block, &old_mask);
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "%s: fork: %s\n", Me, strerror(errno));
		return;
	}
	if (child > 0) {
		close(alive[0]);
		wait_for_child(args, child, alive[1], old_mask);
	}
	close(alive[1]);
	sigprocmask(SIG_SETMASK, &old_mask, nullptr);

	int root = build_root(shared_fd, err);
	close(shared_fd);
	if (root < 0 || ! switch_root(root, err) || ! drop_bounding_set(err)) {
		fprintf(stderr, "%s: %s\n", Me, err.c_str());
		_exit(1);
	}
	close(root);
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		fprintf(stderr, "%s: cannot set no_new_privs: %s\n", Me, strerror(errno));
		_exit(1);
	}
	if ( ! become_job_user(args)) {
		_exit(1);
	}
	if ( ! no_capabilities()) {
		fprintf(stderr, "%s: capabilities remain after the uid switch\n", Me);
		_exit(1);
	}
	// Changing ids clears the parent-death signal, so set it now, then
	// make sure the parent did not die first.
	struct pollfd pfd = { alive[0], POLLIN, 0 };
	if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) != 0 || poll(&pfd, 1, 0) != 0) {
		_exit(1);
	}

	syscall(SYS_execveat, exe_fd, "", argv_out.data(), environ, AT_EMPTY_PATH);
	fprintf(stderr, "%s: cannot run %s: %s\n", Me, args.virtiofsd.c_str(), strerror(errno));
	_exit(1);
}

int
main(int argc, char *argv[])
{
	// For the condor_startd; see htcondor::CleanupPluginVolumesCommand().
	if (argc > 1 && strncmp(argv[1], "--cleanup-plugin-volumes=", 25) == 0) {
		dprintf_config_tool("TOOL", "");
		return htcondor::CleanupPluginVolumesCommand(argc, argv, Me);
	}

	VirtiofsLauncherArgs args;
	std::string err;
	int rc = parse_virtiofs_launcher_args(argc, argv, args, err);
	if (rc == 2) {
		fprintf(stderr, "%s: %s\nUsage: %s --uid=UID --gid=GID --base=DIR --virtiofsd=PATH "
			"[--trusted-uid=C --trusted-gid=D] [--guest-uid=N [--guest-gid=M]] "
			"[--plugin-mountpoint=PATH --plugin-dir=NAME] [--launcher-sandbox] "
			"-- VIRTIOFSD-ARGS...\n", Me, err.c_str(), Me);
		return 2;
	}
	if (rc != 0) {
		fprintf(stderr, "%s: %s\n", Me, err.c_str());
		return 1;
	}
	bool sandbox = args.launcher_sandbox && ! args.query;
	if (sandbox) {
		fprintf(stderr, "%s: user namespaces are not available, so building virtiofsd's "
			"sandbox as root and running it with --sandbox=none as uid %lu\n", Me, args.uid);
	}

	if ( ! set_job_groups(args)) {
		fprintf(stderr, "%s: cannot set the groups of uid %lu: %s\n", Me, args.uid, strerror(errno));
		return 1;
	}
	raise_nofile_limit();
	// Before any descriptor below is opened: they must be of the new
	// namespace's mounts.
	bool plugin = ! args.query && ! args.plugin_mountpoint.empty();
	if ((sandbox || plugin) && ! enter_namespaces(sandbox, err)) {
		fprintf(stderr, "%s: refusing to export %s: %s\n", Me, args.shared_dir.c_str(), err.c_str());
		return 1;
	}
	if (plugin && ! bind_plugin_mountpoint(args, err)) {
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

	std::vector<char *> argv_out;
	if (sandbox) {
		int fd = open_shared_dir_as_user(args, base_fd, err);
		if (base_fd >= 0) {
			close(base_fd);
		}
		if (fd < 0) {
			fprintf(stderr, "%s: refusing to export %s: as uid %lu: %s\n", Me,
				args.shared_dir.c_str(), args.uid, err.c_str());
			return 1;
		}
		int exe_fd = open(args.virtiofsd.c_str(), O_PATH | O_CLOEXEC);
		if (exe_fd < 0) {
			fprintf(stderr, "%s: cannot open %s: %s\n", Me, args.virtiofsd.c_str(), strerror(errno));
			return 1;
		}
		args.virtiofsd_args[args.shared_dir_at] = "--shared-dir=/shared";
		for (auto &a: args.virtiofsd_args) {
			argv_out.push_back(a.data());
		}
		argv_out.push_back(nullptr);
		run_sandboxed(args, fd, exe_fd, argv_out);
		return 1;
	}

	// Become the job's user for good.
	if ( ! become_job_user(args)) {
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

	for (auto &a: args.virtiofsd_args) {
		argv_out.push_back(a.data());
	}
	argv_out.push_back(nullptr);
	execv(args.virtiofsd.c_str(), argv_out.data());
	fprintf(stderr, "%s: cannot run %s: %s\n", Me, args.virtiofsd.c_str(), strerror(errno));
	return 1;
}
