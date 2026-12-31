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

// TEST: the Docker volume plugin client in volume_plugin.h, and the
// plugin volume parts of mount_volumes.h

#include "condor_common.h"
#include "condor_debug.h"
#include "condor_config.h"
#include "function_test_driver.h"
#include "unit_test_utils.h"
#include "emit.h"
#include "mount_volumes.h"
#include "volume_plugin.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(WIN32)
#include <poll.h>
#include <sys/file.h>
#include <sys/un.h>
#include <sys/wait.h>
#endif

using namespace htcondor;

//------------------------------------------------------------------------------------
static bool test_parse_options() {
	emit_test("ParseVolumePluginOptions() takes Docker's volume options and refuses the rest");
	struct { const char *text; const char *expected; } cases[] = {
		{ "volume-nocopy,volume-driver=cephfs,volume-opt=share=STAGING,volume-opt=user=alice",
			"cephfs share=STAGING user=alice" },
		{ "volume-driver=local,\"volume-opt=o=addr=10.0.0.1,vers=4\",volume-opt=type=nfs",
			"local o=addr=10.0.0.1,vers=4 type=nfs" },
		{ "volume-driver=x, volume-opt=k=a\"\"b", "error" },
		{ "volume-driver=x,\"volume-opt=k=a\"\"b\"", "x k=a\"b" },
		{ "volume-driver=x,readonly", "x ro" },
		{ "volume-driver=x,ro=false,volume-nocopy=true", "x" },
		{ "volume-driver=x,volume-opt=k=", "x k=" },
		{ "volume-opt=share=S", "error" },
		{ "volume-driver=x,volume-driver=y", "error" },
		{ "volume-driver=x,volume-opt=user=a,volume-opt=user=root", "error" },
		{ "volume-driver=x,volume-subpath=a", "error" },
		{ "volume-driver=x,volume-label=a=b", "error" },
		{ "volume-driver=x,volume-opt=novalue", "error" },
		{ "volume-driver=x,volume-opt==v", "error" },
		{ "volume-driver=x,\"volume-opt=k=v", "error" },
		{ "volume-driver=x,volume-nocopy=maybe", "error" },
		{ "volume-driver=", "error" },
	};
	emit_input_header();
	emit_param("cases", "%d option lists", (int)(sizeof(cases) / sizeof(cases[0])));
	emit_output_expected_header();
	emit_retval("each as listed in the test");
	std::string failures;
	for (const auto &c: cases) {
		VolumePluginOptions o;
		std::string err, actual;
		if ( ! ParseVolumePluginOptions(c.text, o, err)) {
			actual = "error";
		} else {
			actual = o.driver;
			for (const auto &[k, v]: o.opts) {
				actual += " " + k + "=" + v;
			}
			if (o.readonly) {
				actual += " ro";
			}
		}
		if (actual != c.expected) {
			failures += std::string(c.text) + ": got '" + actual + "' (" + err + "); ";
		}
	}
	emit_output_actual_header();
	emit_retval("%s", failures.empty() ? "each as listed in the test" : failures.c_str());
	if ( ! failures.empty()) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_resolve_plugin_volume() {
	emit_test("ResolveVolume() with _TYPE volume");
	param_insert("VPT_VOLUME_DIR_CEPH", "strcat(\"staging_\", TARGET.ClusterId, \"_\", TARGET.ProcId, \":staging\")");
	param_insert("VPT_VOLUME_DIR_CEPH_TYPE", "volume");
	param_insert("VPT_VOLUME_DIR_CEPH_MOUNT_OPTS",
		"strcat(\"volume-driver=cephfs,volume-opt=user=\", TARGET.Owner)");
	param_insert("VPT_VOLUME_DIR_BASED", "vol:tag");
	param_insert("VPT_VOLUME_DIR_BASED_TYPE", "volume");
	param_insert("VPT_VOLUME_DIR_BASED_BASE", "/x");
	param_insert("VPT_VOLUME_DIR_BADNAME", "strcat(\"../\", TARGET.Owner)");
	param_insert("VPT_VOLUME_DIR_BADNAME_TYPE", "volume");
	param_insert("VPT_VOLUME_DIR_BADTYPE", "/x");
	param_insert("VPT_VOLUME_DIR_BADTYPE_TYPE", "tmpfs");
	param_insert("VPT_VOLUME_DIR_BIND", "/x");
	param_insert("VPT_VOLUME_DIR_BIND_TYPE", "bind");

	emit_input_header();
	emit_param("cases", "CEPH (job-ad name and options), BASED (with _BASE), BADNAME, BADTYPE, BIND");
	emit_output_expected_header();
	std::string expected = "Mount:staging_12_3:staging:volume-driver=cephfs,volume-opt=user=smith "
		"Refused Refused Refused Mount:/x";
	emit_retval("%s", expected.c_str());

	ClassAd slot, job;
	job.Assign("ClusterId", 12);
	job.Assign("ProcId", 3);
	job.Assign("Owner", "smith");
	std::string actual;
	for (const char *name: { "CEPH", "BASED", "BADNAME", "BADTYPE", "BIND" }) {
		ResolvedVolume vol;
		std::string err;
		VolumeResolution r = ResolveVolume("VPT", name, &slot, &job, vol, err);
		if ( ! actual.empty()) { actual += " "; }
		if (r == VolumeResolution::Mount) {
			actual += "Mount:" + vol.source;
			if (vol.plugin) {
				actual += ":" + vol.target + ":" + vol.mount_opts;
			}
		} else {
			actual += r == VolumeResolution::Refused ? "Refused" : "Other";
		}
	}
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	if (actual != expected) { FAIL; }
	PASS;
}

#if !defined(WIN32)

//------------------------------------------------------------------------------------
// A fake volume plugin on a Unix socket, with a listening thread that
// lives as long as the object.  Each connection gets the reply that
// `mode` says.
class FakePlugin {
public:
	enum Mode { Normal, Error, Malformed, Slow, Chunked, Status500, Hangup, NoMountpoint };

	explicit FakePlugin(const std::string &path) : m_path(path) {
		m_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		struct sockaddr_un sa;
		memset(&sa, 0, sizeof(sa));
		sa.sun_family = AF_UNIX;
		strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
		m_ok = m_fd >= 0 && bind(m_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(m_fd, 8) == 0;
		if (m_ok) {
			m_thread = std::thread([this] { run(); });
		}
	}
	~FakePlugin() {
		m_stop = true;
		if (m_thread.joinable()) { m_thread.join(); }
		if (m_fd >= 0) { close(m_fd); }
		unlink(m_path.c_str());
	}
	bool ok() const { return m_ok; }
	void mode(Mode m) { m_mode = m; }
	std::vector<std::string> requests() {
		std::lock_guard<std::mutex> guard(m_lock);
		return m_requests;
	}

private:
	void run() {
		while ( ! m_stop) {
			struct pollfd pfd = { m_fd, POLLIN, 0 };
			if (poll(&pfd, 1, 50) <= 0) {
				continue;
			}
			int c = accept(m_fd, nullptr, nullptr);
			if (c < 0) {
				continue;
			}
			serve(c);
			close(c);
		}
	}
	void serve(int c) {
		std::string req;
		char buf[4096];
		size_t need = std::string::npos;
		while (need == std::string::npos || req.size() < need) {
			struct pollfd pfd = { c, POLLIN, 0 };
			if (poll(&pfd, 1, 2000) <= 0) { return; }
			ssize_t n = read(c, buf, sizeof(buf));
			if (n <= 0) { return; }
			req.append(buf, (size_t)n);
			size_t end = req.find("\r\n\r\n");
			if (end != std::string::npos && need == std::string::npos) {
				size_t cl = req.find("Content-Length: ");
				need = end + 4 + (cl == std::string::npos ? 0 : (size_t)atoi(req.c_str() + cl + 16));
			}
		}
		size_t sp = req.find(' ');
		std::string method = req.substr(sp + 2, req.find(' ', sp + 1) - sp - 2);
		std::string body = req.substr(req.find("\r\n\r\n") + 4);
		{
			std::lock_guard<std::mutex> guard(m_lock);
			m_requests.push_back(method + " " + body);
		}

		std::string reply = "{}";
		if (method == "VolumeDriver.Mount") {
			reply = "{\"Mountpoint\":\"/run/fake/mnt\",\"Err\":\"\"}";
		}
		int status = 200;
		switch (m_mode.load()) {
		case Error: reply = "{\"Err\":\"volume x is busy\"}"; break;
		case Malformed: reply = "{\"Mountpoint\": "; break;
		case Status500: reply = "{\"Err\":\"plugin broke\"}"; status = 500; break;
		case NoMountpoint: reply = "{\"Err\":\"\"}"; break;
		case Hangup: return;
		case Slow: {
			// Answer only once the client has given up.
			struct pollfd pfd = { c, POLLIN, 0 };
			poll(&pfd, 1, 5000);
			break;
		}
		default: break;
		}
		std::string out;
		if (m_mode == Chunked) {
			std::string half1 = reply.substr(0, reply.size() / 2), half2 = reply.substr(reply.size() / 2);
			formatstr(out, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%zx\r\n%s\r\n%zx\r\n%s\r\n0\r\n\r\n",
				half1.size(), half1.c_str(), half2.size(), half2.c_str());
		} else {
			formatstr(out, "HTTP/1.1 %d X\r\nContent-Type: application/vnd.docker.plugins.v1.1+json\r\n"
				"Content-Length: %zu\r\n\r\n%s", status, reply.size(), reply.c_str());
		}
		ssize_t ignored = send(c, out.data(), out.size(), MSG_NOSIGNAL);
		(void)ignored;
	}

	std::string m_path;
	int m_fd{-1};
	bool m_ok{false};
	std::atomic<bool> m_stop{false};
	std::atomic<Mode> m_mode{Normal};
	std::thread m_thread;
	std::mutex m_lock;
	std::vector<std::string> m_requests;
};

static std::string
make_temp_dir()
{
	char tmpl[] = "/tmp/volume_plugin_test.XXXXXX";
	char *d = mkdtemp(tmpl);
	return d ? d : "";
}

//------------------------------------------------------------------------------------
static bool test_client_calls() {
	emit_test("VolumePluginClient: Create, Mount, Unmount and Remove, and their failures");
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	FakePlugin plugin(top + "/fake.sock");
	if ( ! plugin.ok()) { FAIL; }

	VolumePluginClient client(top + "/fake.sock", 1);
	std::string err, mp, actual;
	auto mark = [&actual](bool ok) { actual += ok ? 'T' : 'F'; };
	mark(client.Create("v1", { { "share", "S" }, { "user", "a\"b" }, { "peer_uid", "1000" } }, err));
	mark(client.Mount("v1", "id-1", mp, err));
	mark(mp == "/run/fake/mnt");
	mark(client.Unmount("v1", "id-1", err));
	mark(client.Remove("v1", err));

	struct { FakePlugin::Mode mode; const char *want; } fails[] = {
		{ FakePlugin::Error, "VolumeDriver.Mount: volume x is busy" },
		{ FakePlugin::Malformed, "not a JSON object" },
		{ FakePlugin::Slow, "timed out" },
		{ FakePlugin::Status500, "plugin broke (HTTP status 500)" },
		{ FakePlugin::Hangup, "no complete HTTP header" },
		{ FakePlugin::NoMountpoint, "no Mountpoint" },
	};
	std::string errs;
	for (const auto &f: fails) {
		plugin.mode(f.mode);
		err.clear();
		bool ok = client.Mount("v1", "id-1", mp, err);
		mark( ! ok && err.find(f.want) != std::string::npos);
		errs += err + "; ";
	}
	plugin.mode(FakePlugin::Chunked);
	mp.clear();
	mark(client.Mount("v1", "id-1", mp, err) && mp == "/run/fake/mnt");
	VolumePluginClient nobody(top + "/missing.sock", 1);
	mark( ! nobody.Remove("v1", err) && err.find("cannot connect") != std::string::npos);
	errs += err;

	emit_input_header();
	emit_param("calls", "Create, Mount, (Mountpoint), Unmount, Remove; Mount with replies: "
		"Err, malformed JSON, too slow, HTTP 500, hang-up, no Mountpoint, chunked; a missing socket");
	emit_output_expected_header();
	std::string expected = "TTTTTTTTTTTTT";
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	emit_retval("errors: %s", errs.c_str());

	std::vector<std::string> reqs = plugin.requests();
	std::string want_reqs[] = {
		"VolumeDriver.Create {\"Name\":\"v1\",\"Opts\":{\"share\":\"S\",\"user\":\"a\\\"b\",\"peer_uid\":\"1000\"}}",
		"VolumeDriver.Mount {\"Name\":\"v1\",\"ID\":\"id-1\"}",
		"VolumeDriver.Unmount {\"Name\":\"v1\",\"ID\":\"id-1\"}",
		"VolumeDriver.Remove {\"Name\":\"v1\"}",
	};
	bool reqs_ok = reqs.size() >= 4;
	for (size_t i = 0; reqs_ok && i < 4; ++i) {
		if (reqs[i] != want_reqs[i]) {
			emit_retval("request %zu: %s", i, reqs[i].c_str());
			reqs_ok = false;
		}
	}
	rmdir(top.c_str());
	if (actual != expected || ! reqs_ok) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_find_plugin() {
	emit_test("FindVolumePlugin() looks where dockerd does");
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string socks = top + "/run", etc = top + "/etc", lib = top + "/lib";
	bool setup = mkdir(socks.c_str(), 0755) == 0 && mkdir(etc.c_str(), 0755) == 0 &&
		mkdir(lib.c_str(), 0755) == 0 && mkdir((socks + "/nested").c_str(), 0755) == 0 &&
		mkdir((lib + "/deep").c_str(), 0755) == 0;
	FakePlugin direct(socks + "/direct.sock");
	FakePlugin nested(socks + "/nested/nested.sock");
	auto put = [](const std::string &path, const char *text) {
		FILE *f = fopen(path.c_str(), "w");
		if ( ! f) { return false; }
		fputs(text, f);
		fclose(f);
		return true;
	};
	setup = setup && direct.ok() && nested.ok() &&
		put(socks + "/notsock.sock", "x") &&
		put(etc + "/notsock.spec", "unix:///run/notsock.sock\n") &&
		put(etc + "/spec.spec", "  unix:///run/example-plugin/plugin.sock \n") &&
		put(etc + "/tcp.spec", "tcp://127.0.0.1:8080") &&
		put(etc + "/json.json", "{\"Name\":\"json\",\"Addr\":\"unix:///run/j.sock\"}") &&
		put(etc + "/badjson.json", "{\"Name\":") &&
		put(lib + "/deep/deep.spec", "unix:///run/deep.sock") &&
		put(lib + "/spec.spec", "unix:///run/second.sock");
	if ( ! setup) { FAIL; }

	VolumePluginPaths paths;
	paths.sockets = socks;
	paths.specs = { etc, lib };
	struct { const char *name; std::string want; } cases[] = {
		{ "direct", socks + "/direct.sock" },
		{ "nested", socks + "/nested/nested.sock" },
		{ "notsock", "/run/notsock.sock" },
		{ "spec", "/run/example-plugin/plugin.sock" },
		{ "json", "/run/j.sock" },
		{ "deep", "/run/deep.sock" },
		{ "tcp", "error" },
		{ "badjson", "error" },
		{ "missing", "error" },
		{ "../etc/spec", "error" },
	};
	emit_input_header();
	emit_param("cases", "a socket, a nested socket, a non-socket .sock with a .spec, a .spec, "
		"a .json, a nested .spec in the second directory, tcp://, bad JSON, missing, a name with '/'");
	emit_output_expected_header();
	emit_retval("each as listed in the test");
	std::string failures;
	for (const auto &c: cases) {
		std::string sock, err;
		std::string got = FindVolumePlugin(c.name, sock, err, paths) ? sock : "error";
		if (got != c.want) {
			failures += std::string(c.name) + ": got " + got + " (" + err + "); ";
		}
	}
	emit_output_actual_header();
	emit_retval("%s", failures.empty() ? "each as listed in the test" : failures.c_str());

	for (const char *f: { "/run/notsock.sock", "/etc/notsock.spec", "/etc/spec.spec", "/etc/tcp.spec",
			"/etc/json.json", "/etc/badjson.json", "/lib/deep/deep.spec", "/lib/spec.spec" }) {
		unlink((top + f).c_str());
	}
	if ( ! failures.empty()) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_record_cleanup() {
	emit_test("WritePluginVolumeRecord() and CleanupPluginVolumeRecord()");
	if (getuid() != 0) {
		emit_comment("not root: the record must belong to root; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string dir = top + "/htcondor/vm-volumes";
	if (mkdir((top + "/htcondor").c_str(), 0755) != 0 || mkdir(dir.c_str(), 0755) != 0 ||
		mkdir((top + "/run").c_str(), 0755) != 0) {
		FAIL;
	}
	FakePlugin plugin(top + "/run/fake.sock");
	if ( ! plugin.ok()) { FAIL; }
	int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
	std::string err;
	std::vector<PluginVolumeRecord> recs = {
		{ "fake", "v1", "id-1" }, { "fake", "v2", "id-2" }, { "gone", "v3", "id-3" } };
	bool wrote = dfd >= 0 && WritePluginVolumeRecord(dfd, recs, err);
	if (dfd >= 0) { close(dfd); }
	if ( ! wrote) { FAIL; }

	VolumePluginPaths paths;
	paths.sockets = top + "/run";
	paths.specs = {};
	CleanupPluginVolumeRecord(top, 1, paths);
	std::vector<std::string> reqs = plugin.requests();
	std::string actual;
	for (const auto &r: reqs) {
		actual += r.substr(0, r.find(' ')) + ";";
	}
	struct stat st;
	bool kept = stat((dir + "/plugin-volumes").c_str(), &st) == 0;

	emit_input_header();
	emit_param("record", "fake v1, fake v2, gone v3 (no such plugin)");
	emit_output_expected_header();
	std::string expected = "VolumeDriver.Unmount;VolumeDriver.Remove;VolumeDriver.Unmount;VolumeDriver.Remove;";
	emit_retval("%s, record kept", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s, record %s", actual.c_str(), kept ? "kept" : "removed");

	unlink((dir + "/plugin-volumes").c_str());
	rmdir(dir.c_str());
	rmdir((top + "/htcondor").c_str());
	rmdir((top + "/run").c_str());
	rmdir(top.c_str());
	if (actual != expected || ! kept) { FAIL; }
	PASS;
}

#if defined(LINUX)
//------------------------------------------------------------------------------------
static bool test_lockout() {
	emit_test("LockOutVolumeUsers() kills the processes that hold a volume's lock");
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string lock = top + "/" + PluginVolumeLockName("tag");
	int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) { FAIL; }

	// Free: locked at once.
	std::string err;
	bool free_ok = LockOutVolumeUsers(fd, 1, err);
	flock(fd, LOCK_UN);

	// Held by a child, as virtiofsd holds it, and by its own child.
	int ready[2];
	if (pipe(ready) != 0) { FAIL; }
	pid_t child = fork();
	if (child == 0) {
		close(ready[0]);
		int cfd = open(lock.c_str(), O_RDONLY);
		if (cfd < 0 || flock(cfd, LOCK_SH) != 0) { _exit(1); }
		if (fork() == 0) {
			if (write(ready[1], "x", 1) != 1) { _exit(1); }
			pause();
			_exit(0);
		}
		pause();
		_exit(0);
	}
	close(ready[1]);
	char c;
	bool started = child > 0 && read(ready[0], &c, 1) == 1;
	close(ready[0]);
	bool held = started && flock(fd, LOCK_EX | LOCK_NB) != 0;
	err.clear();
	bool held_ok = started && LockOutVolumeUsers(fd, 5, err);
	int status = 0;
	bool killed = child > 0 && waitpid(child, &status, 0) == child &&
		WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;

	emit_input_header();
	emit_param("lock", "free; then held by a child and a grandchild");
	emit_output_expected_header();
	emit_retval("free: locked; held: locked, child killed");
	emit_output_actual_header();
	emit_retval("free: %s; held: %s %s, child %s (%s)", free_ok ? "locked" : "not locked",
		held ? "busy," : "not busy,", held_ok ? "locked" : "not locked",
		killed ? "killed" : "not killed", err.c_str());

	close(fd);
	unlink(lock.c_str());
	rmdir(top.c_str());
	if ( ! free_ok || ! held || ! held_ok || ! killed) { FAIL; }
	PASS;
}
#endif
#endif

//------------------------------------------------------------------------------------
bool FTEST_volume_plugin() {
	emit_function("htcondor::VolumePluginClient / FindVolumePlugin / ParseVolumePluginOptions");
	emit_comment("Docker volume plugins for VM universe volumes.");

	FunctionDriver driver;
	driver.register_function(test_parse_options);
	driver.register_function(test_resolve_plugin_volume);
#if !defined(WIN32)
	driver.register_function(test_client_calls);
	driver.register_function(test_find_plugin);
	driver.register_function(test_record_cleanup);
#endif
#if defined(LINUX)
	driver.register_function(test_lockout);
#endif
	return driver.do_all_functions();
}
