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

#ifndef _CONDOR_JOB_VOLUMES_H
#define _CONDOR_JOB_VOLUMES_H

#include "plugin_volumes.h"

#include <memory>
#include <string>
#include <vector>

class FilesystemRemap;

// The volumes that a vanilla universe job (with or without a container
// image) gets from Docker volume plugins, as VANILLA_MOUNT_VOLUMES and the
// VANILLA_VOLUME_DIR_<NAME> knobs say.  Each is at the path the
// administrator chose, through a bind mount in the mount namespace of the
// job's processes, so nothing outside the job has it there.
class JobVolumes {
public:
	// Creates and mounts the job's volumes, unless that was done.  All of
	// the job's processes must be in cgroup, or below it; no_cgroup is why
	// there is none.  avoid lists directories that no volume may be at,
	// above or below.  After a good Unmount(), mounts the volumes again.
	// On failure, sets err, which is fit for a hold reason; what was set
	// up is undone by Release().
	bool Mount(ClassAd *slot_ad, ClassAd *job_ad, const char *cgroup,
		const std::vector<std::string> &avoid, std::string &err);

	// Call when a process was started in the cgroup.
	void ProcessStarted();

	// Adds the mounted volumes to remap.  Returns false on failure.
	bool AddTo(FilesystemRemap &remap) const;

	// The paths of the mounted volumes, for a container to bind.
	std::vector<std::string> Targets() const;

	// Whether any volume is mounted.
	bool mounted() const { return m_mounted; }

	// Kills what is left of the job's processes, and then unmounts the
	// volumes.  Returns false if a process remains or an Unmount failed,
	// which may mean that the job's writes did not all reach storage.
	bool Unmount(std::string &errors);

	// Unmounts what is mounted, and removes the volumes.
	void Release();

private:
	struct Mounted {
		std::string source;
		std::string target;
		bool readonly{false};
	};

	std::unique_ptr<PluginVolumes> m_plugins;
	std::vector<Mounted> m_vols;
	bool m_mounted{false};
};

#endif
