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

#ifndef _CONDOR_MOUNT_VOLUMES_H
#define _CONDOR_MOUNT_VOLUMES_H

// Host directories that an administrator configures for jobs, as
//
//     <PREFIX>_VOLUME_DIR_<NAME>          = source[:target[:options]]
//     <PREFIX>_VOLUME_DIR_<NAME>_MOUNT_IF = <expression>
//     <PREFIX>_VOLUME_DIR_<NAME>_BASE     = <directory>
//
// for PREFIX DOCKER, VM or VANILLA.  The value knobs are evaluated as ClassAd
// expressions against the slot ad (MY) and the job ad (TARGET), falling
// back to the literal value when they are not a valid expression.

#include "condor_classad.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace htcondor {

// The parts of source[:target[:options]].  With no colon, target is
// empty and has_target is false.
struct VolumeSpec {
	std::string source;
	std::string target;
	std::string options;
	bool has_target{false};
};

VolumeSpec ParseVolumeSpec(std::string_view value);

// The volume knobs are ClassAd expressions evaluated with the slot ad as
// MY. (or SLOT.) and the job ad as TARGET. (or JOB.).

// Sets value to the knob param_name evaluated against the slot and job
// ads, or to its literal value if it does not evaluate to a string.
// Returns false if the knob is not defined.
bool EvalVolumeParam(const std::string &param_name, ClassAd *slot_ad,
	ClassAd *job_ad, std::string &value);

// The volume's <volume_param>_MOUNT_IF: true if it is not defined,
// otherwise its value against the slot and job ads (false if it is not
// a boolean).
bool EvalVolumeMountIf(const std::string &volume_param, ClassAd *slot_ad,
	ClassAd *job_ad);

// Whether the expression in knob param_name can read the job ad: any
// attribute reference other than MY. or SLOT. (an unscoped one too, even
// if the slot ad defines it), a MY. attribute whose definition reads the
// job ad, or a call to eval().  A value that is not a valid expression is
// a literal, and reads nothing.
bool VolumeParamReadsJobAd(const std::string &param_name,
	const ClassAd &slot_ad);

// An absolute path with no empty, "." or ".." components, at most
// PATH_MAX bytes long.  "/" alone is allowed.  On failure, sets err.
bool CheckVolumePath(std::string_view path, std::string &err);

// Whether path is base or lies below it, compared component by
// component.  Both must pass CheckVolumePath().
bool VolumePathWithin(std::string_view path, std::string_view base);

// Opens path, which must be base or below it, as a directory, with
// safe_open_dir_below(): a symbolic link at or above base is followed,
// and one below it is refused.  Returns an O_PATH descriptor (where the
// system has O_PATH) with close-on-exec set, or -1 with err set.  Runs
// with the caller's privileges.
int OpenVolumeDirBelow(const std::string &base, const std::string &path,
	std::string &err);

// The same, but starting from base_fd, a descriptor of the directory
// base (for example from OpenVolumeBaseTrusted()), with
// safe_openat_dir_below().  base is used only to find the part of path
// below it and for messages.  The caller's privileges apply to the walk
// below base_fd, which may have been opened with more.
int OpenVolumeDirBelow(int base_fd, const std::string &base,
	const std::string &path, std::string &err);

#if !defined(WIN32)
// Opens the directory base (following a symbolic link at base itself)
// and checks that base, and every directory above it, can be changed
// only by root and trusted_uid (or groups root and trusted_gid), per
// safe_is_path_trusted(); a sticky directory is not trusted.  Then checks
// that base still names the opened directory.  Returns the descriptor,
// with close-on-exec set, or -1 with err set.  Changes and restores the
// working directory.
int OpenVolumeBaseTrusted(const std::string &base, uid_t trusted_uid,
	gid_t trusted_gid, std::string &err);
#endif

#if !defined(WIN32)
// Checks that target can be where a job's mount namespace has a volume: an
// existing directory that only root can replace, and not /, nor at, above
// or below a system directory (such as /usr), a directory in avoid, or the
// target of another volume, in others.  Adds it to others.  Paths are
// compared after following symbolic links.  On failure, sets err.  Runs as
// root.
bool CheckVolumeTargetDir(const std::string &target, const std::vector<std::string> &avoid,
	std::vector<std::string> &others, std::string &err);
#endif

// A volume resolved from the <prefix>_VOLUME_DIR_<name> knobs.
struct ResolvedVolume {
	std::string name;    // the NAME in <prefix>_VOLUME_DIR_<NAME>
	std::string source;  // evaluated host path
	std::string target;  // empty if the value gave none
	std::string options; // the raw option list
	std::string base;    // the _BASE, or source itself if there is none
	// With <prefix>_VOLUME_DIR_<name>_TYPE = volume, source is the name of
	// a volume that a Docker volume plugin provides, base is empty, and
	// mount_opts is the evaluated _MOUNT_OPTS.
	bool plugin{false};
	std::string mount_opts;
};

enum class VolumeResolution {
	Mount,     // vol is filled in
	Skip,      // _MOUNT_IF is false
	Undefined, // <prefix>_VOLUME_DIR_<name> is not defined
	Refused,   // a check failed; err says which
};

// Evaluates and checks the volume's knobs, in this order:
//  1. _MOUNT_IF (Skip if false);
//  2. a _BASE is required if the volume's value can read the job ad,
//     and the _BASE itself must not;
//  3. the evaluated source and base must pass CheckVolumePath();
//  4. the source must be the base or lie below it.
// It does not open the source; see OpenVolumeDirBelow().  With _TYPE
// volume, steps 2 to 4 are replaced by: there is no _BASE, and the source
// is a valid plugin volume name (ValidPluginVolumeName()).  A _TYPE other
// than bind or volume is refused.
VolumeResolution ResolveVolume(const std::string &prefix,
	const std::string &name, ClassAd *slot_ad, ClassAd *job_ad,
	ResolvedVolume &vol, std::string &err);

// A volume name a Docker volume plugin accepts: 1 to 255 bytes of
// letters, digits, '_', '.' and '-', starting with a letter or digit.
bool ValidPluginVolumeName(std::string_view name);

// The parts of a Docker --mount option list (the _MOUNT_OPTS of a volume
// with _TYPE volume) that apply to a volume plugin outside Docker.
struct VolumePluginOptions {
	std::string driver;     // volume-driver=
	// volume-opt=key=value, in order; each key at most once.
	std::vector<std::pair<std::string, std::string>> opts;
	bool readonly{false};   // readonly, ro, readonly=true
};

// Parses a comma-separated option list, as Docker's --mount does (a field
// may be in double quotes, with "" for a quote).  Accepts volume-driver,
// volume-opt, volume-nocopy (which has no effect) and readonly or ro;
// refuses any other option (such as volume-subpath or volume-label), a
// second volume-driver, a repeated volume-opt key, and a list without
// volume-driver.  On failure, sets err.
bool ParseVolumePluginOptions(std::string_view text, VolumePluginOptions &out,
	std::string &err);

// For a volume with <prefix>_VOLUME_DIR_<name>_TYPE = volume, the plugin
// that its _MOUNT_OPTS names with volume-driver=, found without a job ad:
// in _MOUNT_OPTS evaluated against the slot ad, or, if that needs the
// job ad, in its text.  Returns false if the volume is not of _TYPE
// volume or does not name exactly one plugin.
bool VolumePluginDriverName(const std::string &prefix, const std::string &name,
	ClassAd *slot_ad, std::string &driver);

} // namespace htcondor

#endif
