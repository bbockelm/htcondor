/***************************************************************
 *
 * Copyright (C) 1990-2007, Condor Team, Computer Sciences Department,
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
#include "startd.h"
#include "directory.h"
#include "dynuser.h"	// used in cleanup_execute_dir() for WinNT
#include "daemon.h"
#include "filesystem_remap.h"
#include "docker-api.h"
#include "volume_plugin.h"

#include <functional>
#include <map>

#ifndef WIN32
// Volumes from plugins that a job's starter left are removed by
// condor_volume_plugin cleanup, with this many seconds for each call to
// a plugin, and this many for the whole helper.
static const int PLUGIN_VOLUME_CLEANUP_TIMEOUT = 20;
static const int PLUGIN_VOLUME_HELPER_TIMEOUT = 600;

struct PluginVolumeHelper {
	std::string slot_dir;
	std::string name;
	int timer{-1};
	std::function<void(const std::string &, bool)> done;
};
static std::map<int, PluginVolumeHelper> PluginVolumeHelpers;
static int PluginVolumeHelperReaper = -1;

// The tries to remove the volumes below each slot directory that has
// them, by the directory's path.
struct PluginVolumeTries {
	time_t first{0};
	time_t next{0};
	int tries{0};
	bool running{false};
};
static std::map<std::string, PluginVolumeTries> PluginVolumeCleanups;

// Removes slot_dir, except the record of volumes from plugins if some are
// left.
static void
remove_slot_dir(const std::string &slot_dir, bool volumes_left)
{
	if (volumes_left) {
		dprintf(D_ALWAYS, "Removing %s, except the record of the volumes from plugins that are left\n",
			slot_dir.c_str());
		htcondor::RemoveSlotDirExceptPluginVolumes(slot_dir, get_condor_uid(), get_condor_gid());
		return;
	}
	Directory dir(slot_dir.c_str(), PRIV_ROOT);
	dir.Remove_Full_Path(slot_dir.c_str());
}

// Records the end of a try to remove the volumes below slot_dir.  Once
// none are left, the reminder to try again goes, and the resources of
// the slot broken by them come back.
static void
plugin_volume_try_ended(const std::string &slot_dir, bool left)
{
	auto it = PluginVolumeCleanups.find(slot_dir);
	if (it != PluginVolumeCleanups.end()) {
		PluginVolumeTries &tries = it->second;
		tries.running = false;
		tries.next = time(nullptr) + htcondor::PluginVolumeCleanupDelay(tries.tries);
		if ( ! left) {
			PluginVolumeCleanups.erase(it);
		}
	}
	if (left) {
		return;
	}
	auto rit = cleanup_reminders.find(CleanupReminder(slot_dir, CleanupReminder::category::plugin_volume));
	if (rit != cleanup_reminders.end()) {
		unsigned int broken_id = rit->first.broken_id;
		cleanup_reminders.erase(rit);
		if (broken_id) {
			resmgr->RestoreBrokenResources(ResourceLockType::PLUGIN_VOLUME, { broken_id });
		}
	}
}

static int
reap_plugin_volume_helper(int pid, int status)
{
	auto it = PluginVolumeHelpers.find(pid);
	if (it == PluginVolumeHelpers.end()) {
		return 0;
	}
	PluginVolumeHelper helper = std::move(it->second);
	PluginVolumeHelpers.erase(it);
	if (helper.timer >= 0) {
		daemonCore->Cancel_Timer(helper.timer);
	}
	for (int fd: { 1, 2 }) {
		std::string *out = daemonCore->Read_Std_Pipe(pid, fd);
		if (out) {
			for (const auto &line: StringTokenIterator(*out, "\n")) {
				dprintf(D_ALWAYS, "Volume cleanup for %s: %s\n", helper.slot_dir.c_str(), line.c_str());
			}
		}
	}
	bool left = ! WIFEXITED(status) || WEXITSTATUS(status) != 0;
	if (left) {
		dprintf(D_ALWAYS, "Volumes from plugins are left below %s (helper exit status %d)\n",
			helper.slot_dir.c_str(), status);
	}
	plugin_volume_try_ended(helper.slot_dir, left);
	helper.done(helper.name, left);
	return 0;
}

// Renames slot directory name in exec_path to name.cleanup-<n>, so that a
// new starter may use the name.  Returns the new name, or name if it is
// already such a name or cannot be renamed.
static std::string
set_slot_dir_aside(const std::string &exec_path, const std::string &name)
{
	if (name.find(htcondor::SLOT_DIR_ASIDE) != std::string::npos) {
		return name;
	}
	std::string from, to;
	dircat(exec_path.c_str(), name.c_str(), from);
	TemporaryPrivSentry sentry(PRIV_ROOT);
	for (int n = 1; n <= 1000; ++n) {
		std::string aside;
		formatstr(aside, "%s%s%d", name.c_str(), htcondor::SLOT_DIR_ASIDE, n);
		dircat(exec_path.c_str(), aside.c_str(), to);
		struct stat st;
		if (lstat(to.c_str(), &st) == 0) {
			continue;
		}
		if (errno == ENOENT && rename(from.c_str(), to.c_str()) == 0) {
			return aside;
		}
		break;
	}
	dprintf(D_ALWAYS, "Cannot rename %s to %s: %s\n", from.c_str(), to.c_str(), strerror(errno));
	return name;
}

// Starts the helper that removes the volumes below slot directory name
// in exec_path; when it exits, done(name, left) is called, with left true
// if volumes are left.
static void
run_plugin_volume_helper(const std::string &exec_path, const std::string &name,
	std::function<void(const std::string &, bool)> done)
{
	std::string slot_dir;
	dircat(exec_path.c_str(), name.c_str(), slot_dir);
	PluginVolumeTries &tries = PluginVolumeCleanups[slot_dir];
	if ( ! tries.first) {
		tries.first = time(nullptr);
	}
	++tries.tries;
	tries.running = true;

	std::string helper_path;
	bool have_helper = htcondor::FindVolumePluginHelper(helper_path);
	if (PluginVolumeHelperReaper < 0) {
		PluginVolumeHelperReaper = daemonCore->Register_Reaper("plugin volume cleanup",
			[](int pid, int status) { return reap_plugin_volume_helper(pid, status); },
			"plugin volume cleanup");
	}
	ArgList args;
	args.AppendArg(helper_path);
	args.AppendArg("cleanup");
	args.AppendArg("--slot-dir=" + slot_dir);
	args.AppendArg("--trusted-uid=" + std::to_string((unsigned long)get_condor_uid()));
	args.AppendArg("--trusted-gid=" + std::to_string((unsigned long)get_condor_gid()));
	args.AppendArg("--timeout=" + std::to_string(PLUGIN_VOLUME_CLEANUP_TIMEOUT));
	int std_fds[3] = { DC_STD_FD_NOPIPE, DC_STD_FD_PIPE, DC_STD_FD_PIPE };
	std::string create_err;
	OptionalCreateProcessArgs cp_args(create_err);
	cp_args.priv(PRIV_ROOT).reaperID(PluginVolumeHelperReaper).std(std_fds);
	int pid = have_helper ? daemonCore->CreateProcessNew(helper_path, args, cp_args) : FALSE;
	if (pid == FALSE) {
		dprintf(D_ALWAYS, "Cannot run %s to remove the volumes from plugins below %s: %s\n",
			helper_path.c_str(), slot_dir.c_str(), have_helper ? create_err.c_str() : "not executable");
		plugin_volume_try_ended(slot_dir, true);
		done(name, true);
		return;
	}
	dprintf(D_ALWAYS, "Removing the volumes from plugins below %s (helper pid %d)\n", slot_dir.c_str(), pid);
	PluginVolumeHelper &helper = PluginVolumeHelpers[pid];
	helper.slot_dir = slot_dir;
	helper.name = name;
	helper.done = std::move(done);
	helper.timer = daemonCore->Register_Timer(PLUGIN_VOLUME_HELPER_TIMEOUT,
		[pid](int) {
			auto it = PluginVolumeHelpers.find(pid);
			if (it != PluginVolumeHelpers.end()) {
				it->second.timer = -1;
				dprintf(D_ALWAYS, "The helper removing the volumes below %s took too long; killing it\n",
					it->second.slot_dir.c_str());
				daemonCore->Send_Signal(pid, SIGKILL);
			}
		}, "plugin volume cleanup timeout");
}

// If slot directory name in exec_path has a record of volumes from
// plugins, renames it aside (see set_slot_dir_aside()), adds a reminder
// to try again, starts the helper that removes them, and returns the
// directory's path; when the helper exits, done(name, left) is called
// with the directory's new name, and left true if volumes are left.
// Returns "" if there is no record.
static std::string
start_plugin_volume_cleanup(const std::string &exec_path, const std::string &name,
	std::function<void(const std::string &, bool)> done)
{
	std::string slot_dir;
	dircat(exec_path.c_str(), name.c_str(), slot_dir);
	if ( ! htcondor::HasPluginVolumeRecord(slot_dir, get_condor_uid(), get_condor_gid())) {
		return "";
	}
	std::string aside = set_slot_dir_aside(exec_path, name);
	dircat(exec_path.c_str(), aside.c_str(), slot_dir);
	add_cleanup_reminder(slot_dir, CleanupReminder::category::plugin_volume);
	run_plugin_volume_helper(exec_path, aside, std::move(done));
	return slot_dir;
}
#endif

bool
retry_cleanup_plugin_volumes([[maybe_unused]] const std::string &slot_dir,
	[[maybe_unused]] bool ignore_backoff, bool &gone)
{
	gone = false;
#ifdef WIN32
	return true;
#else
	PluginVolumeTries &tries = PluginVolumeCleanups[slot_dir];
	time_t now = time(nullptr);
	if ( ! tries.first) {
		tries.first = now;
	}
	if (tries.running || ( ! ignore_backoff && now < tries.next)) {
		return false;
	}
	if ( ! htcondor::HasPluginVolumeRecord(slot_dir, get_condor_uid(), get_condor_gid())) {
		dprintf(D_ERROR, "The record of the volumes from plugins below %s is gone; "
			"any volumes it listed are abandoned\n", slot_dir.c_str());
		PluginVolumeCleanups.erase(slot_dir);
		remove_slot_dir(slot_dir, false);
		gone = true;
		return true;
	}
	if (now - tries.first >= htcondor::PLUGIN_VOLUME_CLEANUP_LIMIT) {
		dprintf(D_ALWAYS, "Giving up on removing the volumes from plugins below %s after %d tries; "
			"a restart of the condor_startd tries again\n", slot_dir.c_str(), tries.tries);
		PluginVolumeCleanups.erase(slot_dir);
		return true;
	}
	size_t slash = slot_dir.rfind('/');
	std::string exec_path = slot_dir.substr(0, slash);
	run_plugin_volume_helper(exec_path, slot_dir.substr(slash + 1),
		[exec_path](const std::string &name, bool left) {
			std::string path;
			remove_slot_dir(dircat(exec_path.c_str(), name.c_str(), path), left);
		});
	return false;
#endif
}

// helper method to determine whether the given execute directory
// is root-squashed. this function assumes that the given directory
// is owned and writable by condor, and that our real UID is 0. it
// returns true if we can verify that root squash is NOT in effect,
// false if not (i.e. false is returned if we detemine root squash
// is in effect or we hit an error)
//
static bool
not_root_squashed( char const *exec_path )
{
	std::string test_dir;
	formatstr(test_dir,"%s/.root_squash_test", exec_path);

	if (rmdir(test_dir.c_str()) == -1) {
		if (errno != ENOENT) {
			dprintf(D_FULLDEBUG,
			        "not_root_squashed: rmdir of %s failed: %s\n",
			        test_dir.c_str(),
			        strerror(errno));
			return false;
		}
	}
	priv_state priv = set_root_priv();
	int rv = mkdir(test_dir.c_str(), 0755);
	set_priv(priv);
	if (rv == -1) {
		if (errno == EACCES) {
			dprintf(D_FULLDEBUG,
			        "execute directory %s root-squashed\n",
			        exec_path);
		}
		else {
			dprintf(D_FULLDEBUG,
			        "not_root_squashed: mkdir of %s failed: %s\n",
			        test_dir.c_str(),
			        strerror(errno));
		}
		return false;
	}
	struct stat st;
	if (stat(test_dir.c_str(), &st) == -1) {
		dprintf(D_FULLDEBUG,
		        "not_root_squashed: stat of %s failed: %s\n",
		        test_dir.c_str(),
		        strerror(errno));
		return false;
	}
	if (rmdir(test_dir.c_str()) == -1) {
		dprintf(D_FULLDEBUG,
		        "rmdir of %s failed: %s\n",
		        test_dir.c_str(),
		        strerror(errno));
		return false;
	}

	bool not_squashed = (st.st_uid == 0);
	dprintf(D_FULLDEBUG,
	        "execute directory %s %s root-squashed\n",
	        exec_path,
		not_squashed ? "not" : "");
	return not_squashed;
}

bool
check_execute_dir_perms( char const *exec_path, bool abort_on_error )
{
	struct stat st;
	if (stat(exec_path, &st) < 0) {
		dprintf(D_ERROR, "stat() failed on execute path (%s), errno: %d (%s)\n", exec_path, errno,
				strerror( errno ) );
		if (abort_on_error) {
			EXCEPT("Invalid execute directory: %s", exec_path);
		}
		return false;
	}

	// On Windows, we rely on the installer to set the necessary ACLs
	// for the EXECUTE directory.
#if !defined(WIN32)
	// we want to avoid having our execute directory world-writable
	// if possible. it's possible if the execute directory is owned
	// by condor and either:
	//   - we're not switching UIDs. in this case, job sandbox dirs
	//     will just be owned by the condor UID, so we just need
	//     owner-writability
	//   - there's no root squash on the execute dir (since then we
	//     can do a mkdir as the condor UID then a chown to the job
	//     owner UID)
	//
	bool require_perms = false;
	mode_t desired_mode = 0;
	if (st.st_uid != get_condor_uid()) {
		dprintf(D_ERROR, "Execute path (%s) owned by uid %d (not user %s as required)\n", exec_path, (int)st.st_uid, get_condor_username());
		if (abort_on_error) {
			EXCEPT("Invalid execute directory: %s", exec_path);
		}
		return false;
	}
	if (!can_switch_ids() || not_root_squashed(exec_path))
	{
		// The starter will create execute dirs as condor and then
		// chown them to the user (if running as root).
		// The directory should be writeable only by condor but
		// accessible by all users.
		desired_mode = 0755;
	}
	else {
		// The starter will create execute dirs as the user.
		// The directory should be world-writable with the sticky bit.
		desired_mode = 01777;
		require_perms = true;
		dprintf(D_STATUS,
				"WARNING: %s root-squashed: "
				"requiring world-writability\n",
				exec_path);
	}
	if ((st.st_mode & 07777) != desired_mode) {
		dprintf(D_ERROR, "Execute path (%s) doesn't have recommended permissions 0%o\n", exec_path, (int)desired_mode);
		if (require_perms) {
			if (abort_on_error) {
				EXCEPT("Invalid execute directory: %s", exec_path);
			}
			return false;
		}
	}
#endif

	return true;
}

void
check_recovery_file( const char *sandbox_dir, bool abnormal_exit )
{
	FILE *recovery_fp = NULL;
	ClassAd *recovery_ad = NULL;
	if ( sandbox_dir == NULL ) {
		return;
	}

	// the caller might pass the path to a job sandbox dir
	// or a path to the recovery file itself.  so if the passed-in
	// filename does not end in .recovery, append it.
	std::string recovery_file(sandbox_dir);
	if ( ! ends_with(recovery_file, ".recover")) {
		if (ends_with(recovery_file, DIR_DELIM_STRING)) {
			recovery_file.pop_back(); // remove trailing DIR_DELIM_STRING
		} 
		recovery_file += ".recover";
	}

	// The starter always writes a regular file
	recovery_fp = safe_fopen_wrapper( recovery_file.c_str(), "r" );
	if ( recovery_fp == NULL ) {
		int err = errno;
		if (errno != ENOENT) {
			dprintf( D_ALWAYS, "check_recovery_file: could not open '%s', error %d : %s\n",
				recovery_file.c_str(), err, strerror(err));
			if (unlink(recovery_file.c_str()) < 0) {
				dprintf( D_FULLDEBUG, "check_recovery_file: Failed to remove file '%s'\n", recovery_file.c_str() );
			}
		} else if (abnormal_exit) {
			dprintf(D_FULLDEBUG, "check_recovery_file: '%s' does not exist\n", recovery_file.c_str());
		}
		return;
	}

	int eof = 0;
	int error = 0;
	int empty = 0;
	recovery_ad = new ClassAd;
	InsertFromFile( recovery_fp, *recovery_ad, "***", eof, error, empty );
	if ( error || empty ) {
		dprintf( D_ALWAYS, "check_recovery_file(%s): read error %d %s\n",
			recovery_file.c_str(), error, empty?"empty file":"");
		fclose( recovery_fp );
		if (unlink(recovery_file.c_str()) < 0) {
			dprintf( D_FULLDEBUG, "check_recovery_file: Failed to remove file '%s'\n", recovery_file.c_str() );
		} 
		return;
	}

	if (abnormal_exit) {
		std::string buf;
		dprintf(D_FULLDEBUG, "check_recovery_file('%s') ad:%s\n",
			recovery_file.c_str(), formatAd(buf, *recovery_ad, "\t"));
	}

	int universe = 0;
	recovery_ad->LookupInteger( ATTR_JOB_UNIVERSE, universe );
	if ( universe == CONDOR_UNIVERSE_VM ) {
		std::string vm_id;
		recovery_ad->LookupString( "JobVMId", vm_id );
		if (vm_id.length() > 0) {
			resmgr->m_vmuniverse_mgr.killVM( vm_id.c_str() );
		}
	}

	// Check if it is a lost Docker container, and remove it if so.
	// VM universe jobs don't have containers.
	std::string containerId;
	if ( universe != CONDOR_UNIVERSE_VM ) {
		recovery_ad->LookupString("DockerContainerName", containerId);
	}
	if ( !containerId.empty() ) {
		CondorError err;
		dprintf(D_ALWAYS, "Removing orphaned docker container %s\n", containerId.c_str());
		int rval = DockerAPI::rm(containerId, err);
		if (rval == DockerAPI::docker_hung) {
			dprintf(D_ALWAYS, "DockerAPI::rm returned docker_hung. Taking Docker universe offline\n");
			ClassAd update;
			update.Assign( ATTR_HAS_DOCKER, false );
			update.Assign( "DockerOfflineReason", "Docker hung trying to rm an orphaned container" );
			resmgr->updateExtrasClassAd(&update);
		}
	} 

	delete recovery_ad;
	fclose( recovery_fp );
	if (unlink(recovery_file.c_str()) < 0) {
		dprintf( D_FULLDEBUG, "check_recovery_file: Failed to remove file '%s'\n", recovery_file.c_str() );
	}
}

void
cleanup_execute_dirs(const std::string &exec_path)
{
	{ // A for-loop used to be here.
		if (exec_path.empty()) {
			return;
		}
#if defined(WIN32)
		dynuser nobody_login;
		// remove all users matching this prefix
		nobody_login.cleanup_condor_users("condor-run-");

		// get rid of everything in the execute directory
		Directory execute_dir(exec_path.c_str());

		execute_dir.Rewind();
		while ( execute_dir.Next() ) {
			check_recovery_file( execute_dir.GetFullPath(), true );
		}

		execute_dir.Remove_Entire_Directory();
#else
		Directory execute_dir(exec_path.c_str(), PRIV_ROOT);

		// A directory with volumes from plugins that a job's starter left
		// goes once a helper has removed them.
		std::vector<std::string> with_volumes;
		execute_dir.Rewind();
		const char *name;
		while ((name = execute_dir.Next())) {
			check_recovery_file(execute_dir.GetFullPath(), true);
			if (htcondor::HasPluginVolumeRecord(execute_dir.GetFullPath(), get_condor_uid(), get_condor_gid())) {
				with_volumes.emplace_back(name);
			} else {
				execute_dir.Remove_Current_File();
			}
		}
		for (const auto &dir_name: with_volumes) {
			if (start_plugin_volume_cleanup(exec_path, dir_name,
					[exec_path](const std::string &aside, bool left) {
						std::string path;
						remove_slot_dir(dircat(exec_path.c_str(), aside.c_str(), path), left);
					}).empty()) {
				Directory again(exec_path.c_str(), PRIV_ROOT);
				if (again.Find_Named_Entry(dir_name.c_str())) {
					again.Remove_Current_File();
				}
			}
		}
#endif
	}
}

bool retry_cleanup_user_account(const std::string & name, int /*options*/, int & err)
{
	err = 0;
	if (name.empty()) {
		// name is empty, return 'sure, that user is gone'
		return true;
	}

	// TODO: write this.
	EXCEPT("retry_cleanup_user_account is not implemented");

	return false;
}


bool retry_cleanup_execute_dir(const std::string & path, int /*options*/, int & err)
{
	err = 0;
	if (path.empty()) {
		// path is empty, return 'sure, I deleted *everything*...'
		return true;
	}

	struct stat si{};
	if (stat(path.c_str(), &si) != 0 && errno == ENOENT) {
		// it's gone now. return true
		err = EALREADY;
		return true;
	}

	Directory dir( path.c_str() );
	bool success = dir.Remove_Full_Path(path.c_str());
	if ( ! success) {
		// unfortunately Remove_Full_path doesn't tell us why we failed, so assume it's a permissions issue... <sigh>
		err = EPERM;
	}
	return success;
}

bool
retry_cleanup_logical_volume(const std::string& lv_name, int options, int& err) {
	auto * volman = resmgr->getVolumeManager();
	ASSERT(volman);
	ASSERT(volman->is_enabled());

	bool success = true;

	// Attempt LV cleanup
	CondorError error;
	int status = volman->CleanupLV(lv_name, error, options);
	if (status) {
		if (status == 2) {
			dprintf(D_FULLDEBUG, "LV '%s' was already cleaned up by another entity.\n", lv_name.c_str());
		} else {
			dprintf(D_FULLDEBUG, "Failed to cleanup LV %s: %s\n", lv_name.c_str(), error.getFullText().c_str());
			success = false;
			err = status;
		}
	} else {
		dprintf(D_FULLDEBUG, "Successfully cleaned up LV: %s\n", lv_name.c_str());
		err = 0;
	}

	return success;
}

static void finish_cleanup_execute_dir(const std::string &pid_dir, const char *exec_path,
	const char *lv_name, bool remove_exec_path, bool lv_encrypted, bool volumes_left);

std::string
cleanup_execute_dir(int pid, const char *exec_path, const char * lv_name, bool remove_exec_path, bool abnormal_exit, bool lv_encrypted)
{
	ASSERT( pid );

#ifdef WIN32
	std::string buf;
	dynuser nobody_login;

	// note: reusing nobody accounts is the default on Windows, so this code seldom executes...
	if ( nobody_login.reuse_accounts() == false ) {
		// before removing subdir, remove any nobody-user account associated
		// with this starter pid.  this account might have been left around
		// if the starter did not clean up completely.
		formatstr(buf,"condor-run-%d",pid);
		if ( nobody_login.deleteuser(buf.c_str()) ) {
			dprintf(D_FULLDEBUG,"Removed account %s left by starter\n",buf.c_str());
		}
	}

	// now remove the subdirectory.  NOTE: we only remove the 
	// subdirectory _after_ removing the nobody account, because the
	// existence of the subdirectory persistantly tells us that the
	// account may still exist [in case the startd blows up as well].
#endif


	// We're trying to delete a specific subdirectory, either
	// b/c a starter just exited and we might need to clean up
	// after it, or because we're in a recursive call.
	std::string	pid_dir, dirbuf;
	formatstr(pid_dir, "dir_%d", pid );
	const char * pid_dir_path = dirscat(exec_path, pid_dir.c_str(), dirbuf);

	// pid_dir_path ends with a directory separater char here, which check_recovery_file requires

	check_recovery_file(pid_dir_path, abnormal_exit);

#ifndef WIN32
	// Volumes from plugins that a job's starter left: a helper removes
	// them before the rest of the cleanup, since the slot directory lists
	// them.
	std::string exec_dir = exec_path;
	std::string lv = lv_name ? lv_name : "";
	bool has_lv = lv_name != nullptr;
	std::string aside_path = start_plugin_volume_cleanup(exec_dir, pid_dir,
		[=](const std::string &aside, bool left) {
			finish_cleanup_execute_dir(aside, exec_dir.c_str(), has_lv ? lv.c_str() : nullptr,
				remove_exec_path, lv_encrypted, left);
		});
	if ( ! aside_path.empty()) {
		return aside_path;
	}
#endif
	finish_cleanup_execute_dir(pid_dir, exec_path, lv_name, remove_exec_path, lv_encrypted, false);
	return "";
}

// The rest of cleanup_execute_dir(), after any volumes from plugins are
// removed from slot directory pid_dir in exec_path; volumes_left says
// whether some are left.
static void
finish_cleanup_execute_dir(const std::string &pid_dir, const char *exec_path, const char *lv_name,
	bool remove_exec_path, bool lv_encrypted, [[maybe_unused]] bool volumes_left)
{
	std::string dirbuf;
	const char * pid_dir_path = dirscat(exec_path, pid_dir.c_str(), dirbuf);

	auto * volman = resmgr->getVolumeManager();
	if (lv_name && volman && volman->is_enabled()) {
		int err = 0;
		if ( ! retry_cleanup_logical_volume(lv_name, (int)lv_encrypted, err)) {
			dprintf(D_ALWAYS, "Initial cleanup of LV %s failed... will retry later.\n", lv_name);
			add_cleanup_reminder(lv_name, CleanupReminder::category::logical_volume, (int)lv_encrypted);
		}
	}

#ifdef WIN32

	int err = 0;
	if ( ! dirbuf.empty() && IS_ANY_DIR_DELIM_CHAR(dirbuf.back())) {
		// remove any trailing directory char, since the code below uses
		// Directory::Remove_Full_Path which chokes on it.
		dirbuf.pop_back();
		pid_dir_path = dirbuf.c_str();
	}
	if ( ! retry_cleanup_execute_dir(pid_dir_path, 0, err)) {
		dprintf(D_ALWAYS, "Delete of execute directory '%s' failed. will try again later\n", pid_dir_path);
		add_cleanup_reminder(pid_dir_path, CleanupReminder::category::exec_dir);
	}

#else /* UNIX */

	// Instantiate a directory object pointing at the execute directory
	Directory execute_dir( exec_path, PRIV_ROOT );

	if (volumes_left && remove_exec_path) {
		dprintf(D_ALWAYS, "The record of the volumes from plugins that are left below %s "
			"goes with the execute directory\n", pid_dir_path);
	}
	if (volumes_left && ! remove_exec_path) {
		remove_slot_dir(pid_dir_path, true);
	} else if (remove_exec_path) {
		// Remove entire subdirectory; used to remove
		// an encrypted execute directory
		execute_dir.Remove_Full_Path(exec_path);
	} else {
		// Look for specific pid_dir subdir
		if (execute_dir.Find_Named_Entry(pid_dir.c_str())) {
			// Remove the execute directory
			execute_dir.Remove_Current_File();
		}
	}
#endif  /* UNIX */
}

extern void register_cleanup_reminder_timer();
extern int cleanup_reminder_timer_interval;

void add_cleanup_reminder(const std::string& item, CleanupReminder::category cat, int opts) {
	// a timer interval of 0 or negative will disable cleanup reminders,
	// except those to remove volumes from plugins
	if (cleanup_reminder_timer_interval <= 0 && cat != CleanupReminder::category::plugin_volume) { return; }

	CleanupReminder rd(item, cat, opts);
	if ( ! cleanup_reminders.contains(rd)) {
		cleanup_reminders[rd] = 0;
		register_cleanup_reminder_timer();
	}
}

bool
reply( Stream* s, int cmd )
{
	s->encode();
	if( !s->code( cmd ) || !s->end_of_message() ) {
		return false;
	} else {
		return true;
	}
}


bool
refuse( Stream* s, ClassAd* replyAd, bool retry_ok )
{
	s->end_of_message();
	s->encode();
	if( !s->put(retry_ok ? CONDOR_TRY_AGAIN : NOT_OK) ) {
		return false;
	} 
	if (replyAd && ! putClassAd(s, *replyAd)) {
		return false;
	}
	if( !s->end_of_message() ) {
		return false;
	}
	return true;
}

bool refuseX( Stream* s, CONDOR_HOLD_CODE code, const char * reason, bool retry_ok /*=false*/)
{
	if (reason && *reason) {
		ClassAd replyAd;
		replyAd.Assign(ATTR_VACATE_REASON, reason);
		replyAd.Assign(ATTR_VACATE_REASON_CODE, code);
		return refuse(s, &replyAd, retry_ok);
	}
	return refuse(s, nullptr, retry_ok);
}

bool caCopyIfDefined(ClassAd & target, ClassAd & source, const char * attr, bool if_not_in_target /*=false*/)
{
	const auto *tree = source.Lookup(attr);
	if (tree) {
		if (if_not_in_target) {
			if (target.Lookup(attr)) {
				return false;
			}
		}
		target.Insert(attr, tree->Copy());
		return true;
	}
	return false;
}

bool
caInsert( ClassAd* target, ClassAd* source, const char* attr,
		  const char* prefix )
{
	ExprTree* tree;

	ASSERT(attr);
	ASSERT(target);
	ASSERT(source);

	std::string new_attr;
	if( prefix ) {
		new_attr = prefix;
	}
	new_attr += attr;

	tree = source->LookupExpr( attr );
	if( !tree ) {
		target->Delete(new_attr);
		return false;
	}
	tree = tree->Copy();
	if ( !target->Insert(new_attr, tree) ) {
		dprintf( D_ALWAYS, "caInsert: Can't insert %s into target classad.\n", attr );
		delete tree;
		return false;
	}
	return true;
}

bool caRevertToParent(ClassAd* target, const char * attr)
{
	ASSERT(attr);
	ASSERT(target);

	ClassAd * parent = target->GetChainedParentAd();
	if ( ! parent) {
		dprintf(D_ALWAYS | D_BACKTRACE, "caRevertToParent called with parentless classad\n");
	}

	target->Unchain();
	ExprTree * tree = target->Remove(attr);
	target->ChainToAd(parent);
	delete tree;
	return tree != NULL;
}

void caDeleteThruParent(ClassAd* target, const char * attr, const char * prefix)
{
	ASSERT(attr);
	ASSERT(target);

	std::string new_attr;
	if (prefix) {
		new_attr = prefix;
	}
	new_attr += attr;

	// we have to unchain before we delete, otherwise we end up setting attr to undefined, not deleting.
	ClassAd * parent = target->GetChainedParentAd();
	target->Unchain();
	target->Delete(new_attr);
	if (parent) {
		parent->Delete(new_attr);
		target->ChainToAd(parent);
	}
}

/*
  This method takes a pointer to a classad, the name of an attribute
  in the config file, and a flag that says if that attribute isn't
  there, if it should be a fatal error or not.  If the attribute is
  defined, we insert "attribute = value" into the given classad and
  return true.  If the attribute wasn't defined, we return false, and
  if the is_fatal flag is set, we EXCEPT().  If we found the attribute
  but failed to insert it into the ClassAd, there's a syntax error and
  we should EXCEPT(), even if is_fatal is false.  If it's it's in the
  config file, the admin is trying to use it, so if there's a syntax
  error, we should let them know right away. 
  -Derek Wright <wright@cs.wisc.edu> 4/12/00
  -Syntax error checking by Derek on 6/25/03
*/
bool
configInsert( ClassAd* ad, const char* attr, bool is_fatal, const char *default_value)
{
	return configInsert( ad, attr, attr, is_fatal, default_value );
}


/*
  This version just allows for the name of the thing you're looking
  for in the config file to be different than the classad attribute
  name you want to insert it as.
*/
bool
configInsert( ClassAd* ad, const char* param_name, 
			  const char* attr, bool is_fatal, const char *default_value) 
{
	auto_free_ptr val(param(param_name));
	const char * exprstr = default_value;
	if( ! val ) {
		if( is_fatal ) {
			EXCEPT( "Required attribute \"%s\" is not defined", attr );
		}
		if (default_value == nullptr) {
			return false;
		}
	} else {
		exprstr = val.ptr();
	}

	if ( ! ad->AssignExpr( attr, exprstr ) ) {
		if (is_fatal) { 
			EXCEPT( "Syntax error in %s expression: '%s'", attr, exprstr );
		} else {
			dprintf(D_ERROR, "Invalid expression %s: '%s'\n", attr, exprstr);
		}
	}

	return true;
}


/* 
   This function reads of a ClaimId string and eom from the
   given stream.  It looks up that ClaimId in the resmgr to find
   the corresponding Resource*.  If such a Resource is found, we
   return the pointer to it, otherwise, we return NULL.  */
Resource*
stream_to_rip( Stream* stream )
{
	char* id = NULL;
	Resource* rip;

	stream->decode();
	if( ! stream->get_secret(id) ) {
		dprintf( D_ALWAYS, "Can't read ClaimId\n" );
		free( id );
		return NULL;
	}
	if( ! stream->end_of_message() ) {
		dprintf( D_ALWAYS, "Can't read end_of_message\n" );
		free( id );
		return NULL;
	}
	rip = resmgr->get_by_cur_id( id );
	if( !rip ) {
		ClaimIdParser idp( id );
		dprintf( D_ALWAYS, 
				 "Error: can't find resource with ClaimId (%s) -- perhaps this claim was already removed?\n", idp.publicClaimId() );
		free( id );
		return NULL;
	}
	free( id );
	return rip;
}


VacateType
getVacateType( ClassAd* ad )
{
	VacateType vac_t;
	char* vac_t_str = NULL;
	if( ! ad->LookupString(ATTR_VACATE_TYPE, &vac_t_str) ) { 
		return VACATE_GRACEFUL;
	}
	vac_t = getVacateTypeNum( vac_t_str );
	free( vac_t_str );
	return vac_t;
}

void StartdEventLog::flush()
{
	if (current.eventNumber != (ULogEventNumber)ULOG_EP_FUTURE_EVENT) {
		writeEvent(current);
	}
	current.clear();
}

bool StartdEventLog::inEvent(ULogEPEventNumber event_num, Resource* rip) const
{
	int id = rip?rip->r_id:0;
	int subid = rip?rip->r_sub_id:0;
	return current.is(event_num, id, subid);
}

bool StartdEventLog::noEvent() const { return current.empty(); }

EPLogEvent& StartdEventLog::composeEvent(ULogEPEventNumber event_num, Resource* rip)
{
	int id = rip?rip->r_id:0;
	int subid = rip?rip->r_sub_id:0;
	if (current.is(event_num, id, subid)) {
		return current;
	} else {
		if ( ! current.empty()) {
			writeEvent(current);
		}
		current.init(event_num, id, subid);
	}
	return current;
}




