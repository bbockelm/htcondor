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
#include "condor_config.h"
#include "condor_uid.h"
#include "stl_string_utils.h"
#include "filesystem_remap.h"
#include "mount_volumes.h"
#include "job_volumes.h"
#if defined(LINUX)
#include "proc_family_direct_cgroup_v2.h"
#endif

#include <map>

#if defined(LINUX)

// Checks that unmounting mountpoint on the host also unmounts it in other
// jobs' mount namespaces, which have a copy of it.  Otherwise every volume
// would stay in use until those jobs end.  A mountpoint that is not a
// mount itself is fine.
static bool
mount_propagates(const std::string &mountpoint, std::string &err)
{
	FILE *fp = fopen("/proc/self/mountinfo", "r");
	if ( ! fp) {
		formatstr(err, "cannot read /proc/self/mountinfo: %s", strerror(errno));
		return false;
	}
	// By mount id: whether the mount is shared, or gets what another has.
	std::map<std::string, bool> propagates;
	std::string line, parent;
	while (readLine(line, fp, false)) {
		std::vector<std::string> f = split(line, " ");
		if (f.size() < 7) {
			continue;
		}
		bool p = false;
		for (size_t i = 6; i < f.size() && f[i] != "-"; ++i) {
			p = p || f[i].starts_with("shared:") || f[i].starts_with("master:");
		}
		propagates[f[0]] = p;
		if (f[4] == mountpoint) {
			parent = f[1];
		}
	}
	fclose(fp);
	auto it = propagates.find(parent);
	if (it != propagates.end() && ! it->second) {
		formatstr(err, "the file system that holds the plugin's mountpoint %s is mounted with "
			"private propagation; it must be shared", mountpoint.c_str());
		return false;
	}
	return true;
}

bool
JobVolumes::Mount(ClassAd *slot_ad, ClassAd *job_ad, const char *cgroup,
	const std::vector<std::string> &avoid, std::string &err)
{
	if (m_mounted) {
		return true;
	}
	std::string why;
	if (m_plugins && ! m_vols.empty()) {
		std::vector<std::string> mountpoints;
		if ( ! m_plugins->Remount(mountpoints, why) || mountpoints.size() != m_vols.size()) {
			formatstr(err, "Job volumes could not be mounted again: %s", why.c_str());
			return false;
		}
		for (size_t i = 0; i < m_vols.size(); ++i) {
			m_vols[i].source = mountpoints[i];
		}
		m_mounted = true;
		return true;
	}

	std::string names;
	htcondor::EvalVolumeParam("VANILLA_MOUNT_VOLUMES", slot_ad, job_ad, names);
	std::vector<std::string> targets;
	for (const auto &name: StringTokenIterator(names)) {
		htcondor::ResolvedVolume vol;
		auto refuse = [&err, &name, &why]() {
			formatstr(err, "Job volume %s refused: %s", name.c_str(), why.c_str());
			return false;
		};
		switch (htcondor::ResolveVolume("VANILLA", name, slot_ad, job_ad, vol, why)) {
		case htcondor::VolumeResolution::Mount:
			break;
		case htcondor::VolumeResolution::Skip:
			dprintf(D_FULLDEBUG, "Not mounting job volume %s: its _MOUNT_IF is false\n", name.c_str());
			continue;
		case htcondor::VolumeResolution::Undefined:
			dprintf(D_ALWAYS, "WARNING: VANILLA_VOLUME_DIR_%s is missing in config file.\n", name.c_str());
			continue;
		case htcondor::VolumeResolution::Refused:
			return refuse();
		}
		if ( ! vol.plugin) {
			formatstr(why, "VANILLA_VOLUME_DIR_%s_TYPE must be volume", name.c_str());
			return refuse();
		}
		if ( ! htcondor::ValidPluginVolumeName(name)) {
			why = "its name has characters other than letters, digits, '_', '.' and '-'";
			return refuse();
		}
		if (vol.target.empty()) {
			formatstr(why, "VANILLA_VOLUME_DIR_%s has no path after the volume's name", name.c_str());
			return refuse();
		}
		if (vol.target.find_first_of(",:") != std::string::npos) {
			formatstr(why, "the target %s has a ',' or ':'", vol.target.c_str());
			return refuse();
		}
		bool readonly = false;
		for (const auto &opt: StringTokenIterator(vol.options, ",")) {
			if (opt != "ro" && opt != "rw") {
				formatstr(why, "'%s' is not ro or rw", opt.c_str());
				return refuse();
			}
			readonly = readonly || opt == "ro";
		}
		htcondor::VolumePluginOptions opts;
		if ( ! htcondor::ParseVolumePluginOptions(vol.mount_opts, opts, why)) {
			why = "_MOUNT_OPTS: " + why;
			return refuse();
		}
		readonly = readonly || opts.readonly;

		// What holds for every volume, checked once one applies to the job.
		if ( ! m_plugins) {
			if ( ! htcondor::JobVolumesSupported(why)) {
				return refuse();
			}
			if ( ! cgroup || ! cgroup[0] || strpbrk(cgroup, " \t\n")) {
				why = "the job has no usable cgroup";
				return refuse();
			}
			m_plugins = std::make_unique<PluginVolumes>(ProcFamilyDirectCgroupV2::tracked_cgroup_name(cgroup));
		}
		bool target_ok = false;
		{
			TemporaryPrivSentry sentry(PRIV_ROOT);
			target_ok = htcondor::CheckVolumeTargetDir(vol.target, avoid, targets, why);
		}
		if ( ! target_ok) {
			return refuse();
		}

		std::string ignored_source, ignored_base, mountpoint;
		if ( ! m_plugins->Acquire(vol.source, name, opts, ignored_source, ignored_base, mountpoint, why) ||
			! mount_propagates(mountpoint, why)) {
			formatstr(err, "Job volume %s (%s from plugin %s) failed: %s", name.c_str(),
				vol.source.c_str(), opts.driver.c_str(), why.c_str());
			return false;
		}
		dprintf(D_ALWAYS, "Job volume %s (%s) will be at %s%s\n", name.c_str(), vol.source.c_str(),
			vol.target.c_str(), readonly ? " (read-only)" : "");
		m_vols.push_back({ mountpoint, vol.target, readonly });
	}
	m_mounted = ! m_vols.empty();
	return true;
}

void
JobVolumes::ProcessStarted()
{
	if (m_plugins) {
		m_plugins->CgroupStarted();
	}
}

bool
JobVolumes::AddTo(FilesystemRemap &remap) const
{
	if (m_mounted) {
		for (const auto &v: m_vols) {
			if (remap.AddVolumeMapping(v.source, v.target, v.readonly) != 0) {
				return false;
			}
		}
	}
	return true;
}

std::vector<std::string>
JobVolumes::Targets() const
{
	std::vector<std::string> targets;
	if (m_mounted) {
		for (const auto &v: m_vols) {
			targets.push_back(v.target);
		}
	}
	return targets;
}

bool
JobVolumes::Unmount(std::string &errors)
{
	m_mounted = false;
	return ! m_plugins || m_plugins->Unmount(errors);
}

void
JobVolumes::Release()
{
	m_mounted = false;
	m_vols.clear();
	m_plugins.reset();
}

#else

bool JobVolumes::Mount(ClassAd *, ClassAd *, const char *, const std::vector<std::string> &, std::string &)
{
	return true;
}

void JobVolumes::ProcessStarted() {}
bool JobVolumes::AddTo(FilesystemRemap &) const { return true; }
std::vector<std::string> JobVolumes::Targets() const { return {}; }
bool JobVolumes::Unmount(std::string &) { return true; }
void JobVolumes::Release() { m_mounted = false; }

#endif
