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

// TEST: what vanilla universe jobs' volumes need from mount_volumes.h and
// proc_family_direct_cgroup_v2.h

#include "condor_common.h"
#include "condor_debug.h"
#include "condor_config.h"
#include "function_test_driver.h"
#include "unit_test_utils.h"
#include "emit.h"
#include "mount_volumes.h"
#if defined(LINUX)
#include "proc_family_direct_cgroup_v2.h"
#include <sys/wait.h>
#endif

#include <string>
#include <vector>

using namespace htcondor;

#if !defined(WIN32)
//------------------------------------------------------------------------------------
static bool test_target_dir() {
	emit_test("CheckVolumeTargetDir() refuses unsafe places for a job's volume");
	if (getuid() != 0) {
		emit_comment("not root: the directories must belong to root; skipped");
		PASS;
	}
	std::string top;
	formatstr(top, "/htcondor-target-test.%d", (int)getpid());
	bool made = mkdir(top.c_str(), 0755) == 0;
	for (const char *d: { "/a", "/a/b", "/open", "/execute", "/execute/x" }) {
		made = made && mkdir((top + d).c_str(), 0755) == 0;
	}
	made = made && chmod((top + "/open").c_str(), 0777) == 0 &&
		symlink("/usr/share", (top + "/usr-link").c_str()) == 0 &&
		symlink((top + "/execute/x").c_str(), (top + "/execute-link").c_str()) == 0;

	std::vector<std::string> targets;
	std::string actual;
	for (const std::string &t: { std::string("relative"), std::string("/"), std::string("/usr"),
			std::string("/usr/share"), std::string("/etc"), std::string("/tmp"), top + "/a/..",
			top + "/missing", top + "/usr-link", top + "/execute", top + "/execute/x",
			top + "/execute-link", top, top + "/open", top + "/a", top + "/a", top + "/a/b" }) {
		std::string err;
		actual += CheckVolumeTargetDir(t, { top + "/execute" }, targets, err) ? 'T' : 'F';
	}
	// Above the target of another volume.
	std::string err;
	targets = { top + "/a/b" };
	actual += CheckVolumeTargetDir(top + "/a", {}, targets, err) ? 'T' : 'F';

	for (const char *f: { "/usr-link", "/execute-link" }) {
		unlink((top + f).c_str());
	}
	for (const char *d: { "/execute/x", "/execute", "/open", "/a/b", "/a", "" }) {
		rmdir((top + d).c_str());
	}
	std::string expected = "FFFFFFFFFFFFFFTFFF";
	emit_output_expected_header();
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	if ( ! made || actual != expected) { FAIL; }
	PASS;
}
#endif

#if defined(LINUX)
//------------------------------------------------------------------------------------
static bool test_cgroup_empty() {
	emit_test("wait_until_empty() kills the processes of one cgroup, and not of a later one of that name");
	if (getuid() != 0 || ! ProcFamilyDirectCgroupV2::can_create_cgroup_v2()) {
		emit_comment("not root, or no writable version 2 cgroup; skipped");
		PASS;
	}
	std::string name, err;
	formatstr(name, "htcondor-empty-test.%d", (int)getpid());
	std::string dir = "/sys/fs/cgroup/" + name;
	uint64_t id = 0, wrong = 0;
	bool missing = ! ProcFamilyDirectCgroupV2::get_cgroup_id(name, id) &&
		ProcFamilyDirectCgroupV2::wait_until_empty(name, true, 0);
	if (mkdir(dir.c_str(), 0755) != 0 || mkdir((dir + "/below").c_str(), 0755) != 0) {
		rmdir(dir.c_str());
		emit_comment("cannot make a cgroup; skipped");
		PASS;
	}
	bool empty = ProcFamilyDirectCgroupV2::wait_until_empty(name, false, 0);
	pid_t child = fork();
	if (child == 0) {
		for (;;) { pause(); }
	}
	FILE *f = fopen((dir + "/below/cgroup.procs").c_str(), "w");
	bool moved = f && fprintf(f, "%d", (int)child) > 0;
	moved = f && fclose(f) == 0 && moved;
	bool have_id = ProcFamilyDirectCgroupV2::get_cgroup_id(name, id);
	wrong = id + 1;
	bool busy = ! ProcFamilyDirectCgroupV2::wait_until_empty(name, false, 0, &id);
	bool other = ProcFamilyDirectCgroupV2::wait_until_empty(name, true, 0, &wrong);
	int status = 0;
	bool alive = waitpid(child, &status, WNOHANG) == 0;
	bool emptied = ProcFamilyDirectCgroupV2::wait_until_empty(name, true, 10, &id);
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	rmdir((dir + "/below").c_str());
	rmdir(dir.c_str());

	emit_output_expected_header();
	emit_retval("1 1 1 1 1 1 1 1");
	emit_output_actual_header();
	emit_retval("%d %d %d %d %d %d %d %d", missing, empty, moved, have_id, busy, other, alive, emptied);
	if ( ! missing || ! empty || ! moved || ! have_id || ! busy || ! other || ! alive || ! emptied) { FAIL; }
	PASS;
}
#endif

//------------------------------------------------------------------------------------
bool FTEST_job_volumes() {
	emit_function("CheckVolumeTargetDir / ProcFamilyDirectCgroupV2::wait_until_empty");
	emit_comment("Volumes for vanilla universe jobs.");

	FunctionDriver driver;
#if !defined(WIN32)
	driver.register_function(test_target_dir);
#endif
#if defined(LINUX)
	driver.register_function(test_cgroup_empty);
#endif
	return driver.do_all_functions();
}
