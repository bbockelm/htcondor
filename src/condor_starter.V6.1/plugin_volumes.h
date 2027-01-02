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

#ifndef _CONDOR_PLUGIN_VOLUMES_H
#define _CONDOR_PLUGIN_VOLUMES_H

#include "mount_volumes.h"
#include "volume_plugin.h"

#include <string>
#include <vector>

// The volumes a job gets from Docker volume plugins: a kvm job's guest
// (VM_VOLUME_DIR_<NAME>_TYPE = volume), or a vanilla universe job
// (VANILLA_VOLUME_DIR_<NAME>_TYPE = volume; see JobVolumes).
//
// For each volume of a kvm job, the starter asks the plugin to create and mount the volume,
// with the option peer_uid set to the job's uid.  The plugin's
// mountpoint is not exported itself: the starter makes the root-owned
// directories
//
//     <slot dir>/htcondor/plugin-volumes/<tag>/<tag>
//
// and exports <slot dir>/htcondor/plugin-volumes/<tag> (with base
// <slot dir>/htcondor/plugin-volumes) under the tag.  The VM helper's
// virtiofs launcher bind-mounts the plugin's mountpoint on the inner
// <tag> directory, in a mount namespace of its own, just before it
// starts virtiofsd; so the guest sees the volume as the directory <tag>
// at the top of the tag's file system, and the host's mount table never
// has the bind mount.  The launcher also takes a shared lock on the
// root-owned file <slot dir>/htcondor/plugin-volumes/lock@<tag>, which
// virtiofsd inherits, so the starter can tell when nothing serves the
// volume any more.
//
// The starter calls the plugins through condor_volume_plugin, run as
// root.  Each call blocks the starter, for at most two minutes for a
// mount and one minute for the others, as dockerd allows, and the helper
// is killed if it takes much longer; the Unmounts when the guest has
// stopped run at the same time.
//
// A vanilla universe job's processes use the plugin's mountpoint, through
// a bind mount in their mount namespace.  They are all in the job's
// cgroup, so the starter kills what is left there, and waits until it is
// empty, before it unmounts the volumes.
class PluginVolumes {
public:
	// For a kvm job.
	PluginVolumes() = default;
	// For a vanilla universe job whose processes are all in this cgroup, or
	// below it.
	explicit PluginVolumes(const std::string &cgroup) : m_cgroup(cgroup) {}
	~PluginVolumes();
	PluginVolumes(const PluginVolumes &) = delete;
	PluginVolumes &operator=(const PluginVolumes &) = delete;

	// Creates and mounts volume name for the guest's tag (a valid tag),
	// and sets source and base, the directory to export and its base (not
	// for a vanilla universe job), and mountpoint, the plugin's.  On failure, sets err, which is fit for a
	// hold reason: a plugin's own error goes only to the log, as it may
	// name the plugin's files.  What was set up is undone by Release().
	bool Acquire(const std::string &name, const std::string &tag,
		const htcondor::VolumePluginOptions &opts, std::string &source,
		std::string &base, std::string &mountpoint, std::string &err);

	// For a vanilla universe job: call when a process was started in the
	// cgroup, which may then be new.  Records which cgroup it is.
	void CgroupStarted();

	// Mounts the volumes again after an Unmount() that succeeded, and sets
	// mountpoints, in the order of the calls to Acquire().  For a vanilla
	// universe job.  On failure, sets err as Acquire() does.
	bool Remount(std::vector<std::string> &mountpoints, std::string &err);

	// Unmounts every mounted volume, once, all at the same time; call
	// when the guest has stopped.  First, it kills any process that still
	// serves a volume (see htcondor::LockOutVolumeUsers), and does not
	// unmount a volume if one remains.  Returns false if that happened or
	// an Unmount failed, with errors set to which volumes and why; a
	// plugin's own error goes only to the log.  A plugin may use its
	// reply to report that the job's writes did not all reach storage.
	bool Unmount(std::string &errors);

	// Unmounts (logging any error) the volumes still mounted, removes
	// them, even if their Unmount failed, and removes the directories.  A
	// volume that could not be locked out (see Unmount()) is neither
	// unmounted nor removed, and keeps its lock file.  Such volumes, and
	// those that a plugin did not remove, stay in the record of the
	// volumes, and the condor_startd tries again when it cleans up the
	// slot.
	void Release();

	bool empty() const { return m_vols.empty(); }

private:
	struct Vol {
		std::string driver;
		std::string socket;
		std::string name;
		std::string id;
		std::string tag;
		// What the record says.
		htcondor::PluginVolumeState state{htcondor::PluginVolumeState::Creating};
		// Needs an Unmount.
		bool mounted{false};
		// Not locked out, or not removed.
		bool left{false};
		int lock_fd{-1};
	};

	bool prepareDir(std::string &err);
	bool mountVolume(Vol &v, std::string &mountpoint, std::string &err);
	bool emptyCgroup(std::string &err);
	bool lockOut(Vol &v, std::string &err);
	bool writeRecord(std::string &err);

	std::vector<Vol> m_vols;
	// For a vanilla universe job, its cgroup.
	std::string m_cgroup;
	std::string m_cgroup_id;
	// A process was started, but its cgroup was not found.
	bool m_cgroup_lost{false};
	std::string m_helper;
	std::string m_dir;
	int m_dir_fd{-1};
};

#endif
