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

// TEST: Docker volume plugin support in volume_plugin.h, the plugin
// volume parts of mount_volumes.h, and condor_volume_plugin

#include "condor_common.h"
#include "condor_debug.h"
#include "condor_config.h"
#include "function_test_driver.h"
#include "unit_test_utils.h"
#include "emit.h"
#include "mount_volumes.h"
#include "volume_plugin.h"
#include "exit.h"

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if !defined(WIN32)
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/un.h>
#include <sys/wait.h>
extern char **environ;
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
	enum Mode { Normal, Error, Malformed, Slow, Chunked, Status500, Hangup, NoMountpoint, Huge };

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
	// The plugin does not have volume name: it fails its Unmount and
	// Remove, and does not list it.
	void gone(const std::string &name) {
		std::lock_guard<std::mutex> guard(m_lock);
		m_gone.insert(name);
	}
	// The Remove of volume name gets no answer until release() or the
	// caller hangs up.
	void hang(const std::string &name) {
		std::lock_guard<std::mutex> guard(m_lock);
		m_hang = name;
	}
	void release() {
		std::lock_guard<std::mutex> guard(m_lock);
		m_hang.clear();
	}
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
		std::string name;
		size_t at = body.find("\"Name\":\"");
		if (at != std::string::npos) {
			at += 8;
			name = body.substr(at, body.find('"', at) - at);
		}
		bool gone = false, hang = false;
		std::string listed;
		{
			std::lock_guard<std::mutex> guard(m_lock);
			m_requests.push_back(method + " " + body);
			if ( ! name.empty()) {
				m_seen.insert(name);
			}
			gone = m_gone.count(name) > 0;
			hang = method == "VolumeDriver.Remove" && ! name.empty() && name == m_hang;
			for (const auto &n: m_seen) {
				if ( ! m_gone.count(n)) {
					listed += std::string(listed.empty() ? "" : ",") + "{\"Name\":\"" + n + "\"}";
				}
			}
		}
		while (hang) {
			struct pollfd pfd = { c, POLLIN, 0 };
			if (poll(&pfd, 1, 50) > 0) {
				// The caller hung up.
				return;
			}
			std::lock_guard<std::mutex> guard(m_lock);
			hang = ! m_stop && name == m_hang;
		}

		std::string reply = "{}";
		if (method == "VolumeDriver.Mount") {
			reply = "{\"Mountpoint\":\"/run/fake/mnt\",\"Err\":\"\"}";
		} else if (method == "VolumeDriver.Unmount" && name == "busy") {
			reply = "{\"Err\":\"volume busy is in use\"}";
		} else if ((method == "VolumeDriver.Unmount" || method == "VolumeDriver.Remove") && name == "stuck") {
			reply = "{\"Err\":\"volume stuck is in use\"}";
		} else if (method == "VolumeDriver.List") {
			reply = "{\"Volumes\":[" + listed + "],\"Err\":\"\"}";
		} else if (gone && (method == "VolumeDriver.Unmount" || method == "VolumeDriver.Remove")) {
			reply = "{\"Err\":\"no such volume: " + name + "\"}";
		}
		int status = 200;
		switch (m_mode.load()) {
		case Error: reply = "{\"Err\":\"volume x is busy\"}"; break;
		case Malformed: reply = "{\"Mountpoint\": "; break;
		case Status500: reply = "{\"Err\":\"plugin broke\"}"; status = 500; break;
		case NoMountpoint: reply = "{\"Err\":\"\"}"; break;
		case Huge: reply = "{\"Mountpoint\":\"/run/fake/mnt\",\"X\":\"" + std::string(2 << 20, 'x') + "\"}"; break;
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
	std::set<std::string> m_seen;
	std::set<std::string> m_gone;
	std::string m_hang;
};

static std::string
make_temp_dir()
{
	char tmpl[] = "/tmp/volume_plugin_test.XXXXXX";
	char *d = mkdtemp(tmpl);
	return d ? d : "";
}

// Where the build puts condor_volume_plugin, or "" if it is not there.
static std::string
helper_path()
{
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0) { return ""; }
	exe[n] = '\0';
	std::string dir = exe;
	dir = dir.substr(0, dir.rfind('/'));
	for (const char *rel: { "/../condor_volume_plugin/condor_volume_plugin", "/condor_volume_plugin" }) {
		std::string path = dir + rel;
		if (access(path.c_str(), X_OK) == 0) { return path; }
	}
	return "";
}

struct HelperRun {
	int status{-1};
	std::string out;
	std::string err;
};

// Runs condor_volume_plugin with args, and waits up to 30 seconds.
static HelperRun
run_helper(const std::string &helper, const std::vector<std::string> &args)
{
	HelperRun run;
	int out_pipe[2], err_pipe[2];
	if (pipe(out_pipe) != 0) { return run; }
	if (pipe(err_pipe) != 0) { close(out_pipe[0]); close(out_pipe[1]); return run; }
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
	posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
	posix_spawn_file_actions_addclose(&fa, out_pipe[0]);
	posix_spawn_file_actions_addclose(&fa, err_pipe[0]);
	std::vector<std::string> all = { helper };
	all.insert(all.end(), args.begin(), args.end());
	std::vector<char *> argv;
	for (auto &a: all) { argv.push_back(a.data()); }
	argv.push_back(nullptr);
	pid_t pid = -1;
	int rc = posix_spawn(&pid, helper.c_str(), &fa, nullptr, argv.data(), environ);
	posix_spawn_file_actions_destroy(&fa);
	close(out_pipe[1]);
	close(err_pipe[1]);
	if (rc == 0) {
		struct pollfd pfds[2] = { { out_pipe[0], POLLIN, 0 }, { err_pipe[0], POLLIN, 0 } };
		std::string *bufs[2] = { &run.out, &run.err };
		int open_fds = 2;
		time_t deadline = time(nullptr) + 30;
		while (open_fds > 0 && time(nullptr) < deadline) {
			if (poll(pfds, 2, 1000) <= 0) { continue; }
			for (int i = 0; i < 2; ++i) {
				if (pfds[i].fd < 0 || ! pfds[i].revents) { continue; }
				char buf[4096];
				ssize_t n = read(pfds[i].fd, buf, sizeof(buf));
				if (n > 0) {
					bufs[i]->append(buf, (size_t)n);
				} else {
					pfds[i].fd = -1;
					--open_fds;
				}
			}
		}
		if (open_fds > 0) { kill(pid, SIGKILL); }
		int status = 0;
		if (waitpid(pid, &status, 0) == pid && WIFEXITED(status)) {
			run.status = WEXITSTATUS(status);
		}
	}
	close(out_pipe[0]);
	close(err_pipe[0]);
	return run;
}

//------------------------------------------------------------------------------------
static bool test_helper_calls() {
	emit_test("condor_volume_plugin: create, mount, unmount and remove, and their failures");
	std::string helper = helper_path();
	if (helper.empty()) {
		emit_comment("condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string sock = top + "/fake.sock";
	FakePlugin plugin(sock);
	if ( ! plugin.ok()) { FAIL; }

	std::string s = "--socket=" + sock;
	std::string actual, outputs;
	auto mark = [&](const HelperRun &r, int want_status, const char *want_out, const char *want_err) {
		bool ok = r.status == want_status && r.out == want_out && r.err.find(want_err) != std::string::npos &&
			(want_err[0] || r.err.empty());
		actual += ok ? 'T' : 'F';
		outputs += std::to_string(r.status) + " [" + r.out + "] [" + r.err + "]; ";
	};
	mark(run_helper(helper, { "create", s, "--name=v1", "--opt=share=S", "--opt=user=a\"b",
		"--opt=k=v=w", "--opt=peer_uid=1000", "--timeout=5" }), 0, "", "");
	mark(run_helper(helper, { "mount", s, "--name=v1", "--id=id-1", "--timeout=5" }), 0, "/run/fake/mnt\n", "");
	mark(run_helper(helper, { "unmount", s, "--name=v1", "--id=id-1", "--timeout=5" }), 0, "", "");
	mark(run_helper(helper, { "remove", s, "--name=v1", "--timeout=5" }), 0, "", "");
	size_t good_requests = plugin.requests().size();
	// A failed Unmount of a volume the plugin no longer has stands; a
	// failed Remove of it counts as done.
	plugin.gone("v9");
	mark(run_helper(helper, { "unmount", s, "--name=v9", "--id=id-9", "--timeout=5" }), VOLUME_PLUGIN_FAILED,
		"", "no such volume: v9");
	mark(run_helper(helper, { "remove", s, "--name=v9", "--timeout=5" }), 0, "", "");
	mark(run_helper(helper, { "unmount", s, "--name=busy", "--id=id-b", "--timeout=5" }), VOLUME_PLUGIN_FAILED,
		"", "volume busy is in use");

	struct { FakePlugin::Mode mode; int status; const char *want; } fails[] = {
		{ FakePlugin::Error, VOLUME_PLUGIN_FAILED, "VolumeDriver.Mount: volume x is busy" },
		{ FakePlugin::Status500, VOLUME_PLUGIN_FAILED, "plugin broke (HTTP status 500)" },
		{ FakePlugin::Malformed, VOLUME_PLUGIN_NO_ANSWER, "not a JSON object" },
		{ FakePlugin::Slow, VOLUME_PLUGIN_NO_ANSWER, "no answer" },
		{ FakePlugin::Hangup, VOLUME_PLUGIN_NO_ANSWER, "VolumeDriver.Mount: " },
		{ FakePlugin::NoMountpoint, VOLUME_PLUGIN_NO_ANSWER, "no usable Mountpoint" },
		{ FakePlugin::Huge, VOLUME_PLUGIN_NO_ANSWER, "longer than" },
	};
	for (const auto &f: fails) {
		plugin.mode(f.mode);
		mark(run_helper(helper, { "mount", s, "--name=v1", "--id=id-1", "--timeout=1" }), f.status, "", f.want);
	}
	plugin.mode(FakePlugin::Chunked);
	mark(run_helper(helper, { "mount", s, "--name=v1", "--id=id-1", "--timeout=5" }), 0, "/run/fake/mnt\n", "");
	plugin.mode(FakePlugin::Normal);
	mark(run_helper(helper, { "remove", "--socket=" + top + "/missing.sock", "--name=v1", "--timeout=1" }),
		VOLUME_PLUGIN_UNREACHABLE, "", "cannot connect");
	mark(run_helper(helper, { "mount", s, "--name=v1", "--timeout=5" }), VOLUME_PLUGIN_USAGE, "", "needs --id");
	mark(run_helper(helper, { "remove", s, "--name=v1", "--id=x", "--timeout=5" }), VOLUME_PLUGIN_USAGE, "", "no --id");
	mark(run_helper(helper, { "remove", s, "--name=v1", "--timeout=0" }), VOLUME_PLUGIN_USAGE, "", "--timeout");
	mark(run_helper(helper, { "remove", s, "--name=v1", "--opt=a=b", "--timeout=5" }), VOLUME_PLUGIN_USAGE, "", "unknown");
	mark(run_helper(helper, { "frob", s }), VOLUME_PLUGIN_USAGE, "", "unknown command");

	emit_input_header();
	emit_param("calls", "create (with options), mount, unmount, remove; mount with replies: "
		"Err, HTTP 500, malformed JSON, too slow, hang-up, no Mountpoint, too long, chunked; "
		"unmount (fails) and remove (done) of a volume the plugin does not have, unmount of one it has that fails; "
		"a missing socket; bad arguments");
	emit_output_expected_header();
	std::string expected = "TTTTTTTTTTTTTTTTTTTTT";
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	emit_retval("outputs: %s", outputs.c_str());

	std::vector<std::string> reqs = plugin.requests();
	std::string want_reqs[] = {
		"VolumeDriver.Create {\"Name\":\"v1\",\"Opts\":{\"share\":\"S\",\"user\":\"a\\\"b\",\"k\":\"v=w\",\"peer_uid\":\"1000\"}}",
		"VolumeDriver.Mount {\"Name\":\"v1\",\"ID\":\"id-1\"}",
		"VolumeDriver.Unmount {\"Name\":\"v1\",\"ID\":\"id-1\"}",
		"VolumeDriver.Remove {\"Name\":\"v1\"}",
	};
	bool reqs_ok = good_requests == 4 && reqs.size() >= 4;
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
static bool test_create_left_no_volume() {
	emit_test("Which failed creates leave no volume to remove");
	std::string helper = helper_path();
	if (helper.empty()) {
		emit_comment("condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string sock = top + "/fake.sock";
	FakePlugin plugin(sock);
	if ( ! plugin.ok()) { FAIL; }

	std::string s = "--socket=" + sock;
	std::string actual;
	auto mark = [&](const char *what, const HelperRun &r) {
		formatstr_cat(actual, "%s %d %s; ", what, r.status, PluginCreateLeftNoVolume(r.status) ? "none" : "remove");
	};
	plugin.mode(FakePlugin::Error);
	mark("error", run_helper(helper, { "create", s, "--name=v1", "--timeout=1" }));
	plugin.mode(FakePlugin::Status500);
	mark("500", run_helper(helper, { "create", s, "--name=v1", "--timeout=1" }));
	plugin.mode(FakePlugin::Slow);
	mark("slow", run_helper(helper, { "create", s, "--name=v1", "--timeout=1" }));
	plugin.mode(FakePlugin::Hangup);
	mark("hangup", run_helper(helper, { "create", s, "--name=v1", "--timeout=1" }));
	plugin.mode(FakePlugin::Normal);
	mark("unreachable", run_helper(helper, { "create", "--socket=" + top + "/missing.sock", "--name=v1",
		"--timeout=1" }));
	mark("usage", run_helper(helper, { "create", s, "--name=v1", "--id=x", "--timeout=1" }));
	mark("ok", run_helper(helper, { "create", s, "--name=v1", "--timeout=1" }));
	std::string expected = "error 1 none; 500 1 none; slow 4 remove; hangup 4 remove; unreachable 3 remove; "
		"usage 2 none; ok 0 remove; ";
	emit_input_header();
	emit_param("creates", "Err, HTTP 500, too slow, hang-up, a missing socket, bad arguments, success");
	emit_output_expected_header();
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	rmdir(top.c_str());
	if (actual != expected) { FAIL; }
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
static bool test_record_lines() {
	emit_test("FormatPluginVolumeRecord() and ParsePluginVolumeRecordLine()");
	std::vector<PluginVolumeRecord> recs(3);
	recs[0] = { "vm", "fake", "v1", "id-1", "t1", 4242, PluginVolumeState::Mounted, {} };
	recs[1] = { "vm", "fake", "v2", "id-2", "t2", 4243, PluginVolumeState::Unmounted, { "cgroup=/x" } };
	recs[2] = { "vm", "fake", "v3", "id-3", "t3", 4244, PluginVolumeState::Creating, {} };
	std::string text = FormatPluginVolumeRecord(recs);
	std::string expected_text = "htcondor-plugin-volumes 1\n"
		"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=mounted\n"
		"kind=vm driver=fake name=v2 id=id-2 tag=t2 uid=4243 state=unmounted cgroup=/x\n"
		"kind=vm driver=fake name=v3 id=id-3 tag=t3 uid=4244 state=creating\n";
	const char *good = "kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=mounted";
	std::string actual;
	PluginVolumeRecord rec;
	for (const char *line: { good,
			"state=unmounted uid=4243 tag=t2 id=id-2 name=v2 driver=fake kind=job cgroup=/x",
			"kind=vm driver=fake name=v3 id=id-3 tag=t3 uid=4244 state=creating",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=0 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=-1 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=t/1 uid=4242 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=.. uid=4242 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=t@1 uid=4242 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=gone",
			"kind=vm driver=../x name=v1 id=id-1 tag=t1 uid=4242 state=mounted",
			"kind=VM driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=mounted",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=mounted tag=t2",
			"kind=vm driver=fake name=v1 id=id-1 tag=t1 uid=4242 state=mounted extra",
			"fake v1 id-1 t1 4242 mounted" }) {
		actual += ParsePluginVolumeRecordLine(line, rec) ? 'T' : 'F';
	}
	ParsePluginVolumeRecordLine("state=unmounted uid=4243 tag=t2 id=id-2 name=v2 driver=fake kind=job cgroup=/x", rec);
	bool fields = rec.kind == "job" && rec.driver == "fake" && rec.name == "v2" && rec.id == "id-2" &&
		rec.tag == "t2" && rec.uid == 4243 && rec.state == PluginVolumeState::Unmounted && rec.other.size() == 1 && rec.other[0] == "cgroup=/x";

	emit_input_header();
	emit_param("lines", "three good (the second reordered, kind job, an extra key; the third creating); then no state, uid 0, "
		"uid -1, tag t/1, tag .., tag t@1, state gone, driver ../x, kind VM, tag twice, a field without =, "
		"the old format");
	emit_output_expected_header();
	std::string expected = "TTTFFFFFFFFFFFF";
	emit_retval("%s, fields read, text %s", expected.c_str(), expected_text.c_str());
	emit_output_actual_header();
	emit_retval("%s, fields %s, text %s", actual.c_str(), fields ? "read" : "wrong", text.c_str());
	if (actual != expected || ! fields || text != expected_text) { FAIL; }
	PASS;
}

static bool
put_file(const std::string &path, const std::string &text, mode_t mode)
{
	int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0) { return false; }
	bool ok = write(fd, text.data(), text.size()) == (ssize_t)text.size();
	return close(fd) == 0 && ok;
}

static std::string
get_file(const std::string &path)
{
	std::string text;
	FILE *f = fopen(path.c_str(), "r");
	if ( ! f) { return "(none)"; }
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) { text.append(buf, n); }
	fclose(f);
	return text;
}

//------------------------------------------------------------------------------------
static bool test_record_cleanup() {
	emit_test("WritePluginVolumeRecord() and condor_volume_plugin cleanup");
	if (getuid() != 0) {
		emit_comment("not root: the record must belong to root; skipped");
		PASS;
	}
	std::string helper = helper_path();
	if (helper.empty()) {
		emit_comment("condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string dir = top + "/htcondor/plugin-volumes";
	if (mkdir((top + "/htcondor").c_str(), 0755) != 0 || mkdir(dir.c_str(), 0755) != 0 ||
		mkdir((top + "/run").c_str(), 0755) != 0) {
		FAIL;
	}
	FakePlugin plugin(top + "/run/fake.sock");
	if ( ! plugin.ok()) { FAIL; }
	int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
	std::string err;
	std::vector<PluginVolumeRecord> recs(10);
	recs[0] = { "vm", "fake", "v1", "id-1", "t1", 4242, PluginVolumeState::Mounted, {} };
	recs[1] = { "vm", "fake", "v2", "id-2", "t2", 4242, PluginVolumeState::Unmounted, {} };
	recs[2] = { "vm", "gone", "v3", "id-3", "t3", 4242, PluginVolumeState::Mounted, {} };
	recs[3] = { "vm", "fake", "v4", "id-4", "t4", 4242, PluginVolumeState::Mounted, {} };
	recs[4] = { "vm", "fake", "busy", "id-5", "t5", 4242, PluginVolumeState::Mounted, {} };
	recs[5] = { "job", "fake", "v6", "id-6", "t6", 4242, PluginVolumeState::Mounted, { "cgroup=/x" } };
	recs[6] = { "vm", "fake", "v7", "id-7", "t7", 4242, PluginVolumeState::Creating, {} };
	recs[7] = { "vm", "fake", "v8", "id-8", "t8", 4242, PluginVolumeState::Mounted, {} };
	recs[8] = { "vm", "fake", "v9", "id-9", "t9", 4242, PluginVolumeState::Creating, {} };
	recs[9] = { "vm", "fake", "stuck", "id-10", "t10", 4242, PluginVolumeState::Mounted, {} };
	// The plugin no longer has v8 and v9.
	plugin.gone("v8");
	plugin.gone("v9");
	bool wrote = dfd >= 0 && WritePluginVolumeRecord(dfd, recs, err);
	if (dfd >= 0) { close(dfd); }
	// t1: a free lock; t4: a lock file that is not root's, so v4 is not
	// locked out; t5: a free lock, but the plugin fails the Unmount, so
	// busy is removed anyway.
	wrote = wrote && put_file(dir + "/lock@t1", "", 0600) && put_file(dir + "/lock@t4", "", 0600) &&
		chown((dir + "/lock@t4").c_str(), 4242, 4242) == 0 && put_file(dir + "/lock@t5", "", 0600) &&
		mkdir((dir + "/t1").c_str(), 0755) == 0 && mkdir((dir + "/t1/t1").c_str(), 0755) == 0;
	if ( ! wrote) { FAIL; }

	auto cleanup = [&](const std::string &slot_dir) {
		return run_helper(helper, { "cleanup", "--slot-dir=" + slot_dir, "--trusted-uid=0",
			"--trusted-gid=0", "--timeout=1", "--plugin-sockets=" + top + "/run",
			"--plugin-specs=" + top + "/nospecs" }).status;
	};
	int cleanup_status = cleanup(top + "/");
	bool none_left = cleanup_status == VOLUME_PLUGIN_OK;
	std::vector<std::string> reqs = plugin.requests();
	std::string actual;
	for (const auto &r: reqs) {
		size_t at = r.find("\"Name\":\"");
		actual += r.substr(0, r.find(' '));
		if (at != std::string::npos) {
			at += 8;
			actual += " " + r.substr(at, r.find('"', at) - at);
		}
		actual += ";";
	}
	std::string left = get_file(dir + "/record");
	struct stat st;
	std::string files;
	files += stat((dir + "/lock@t1").c_str(), &st) == 0 ? "lock@t1 " : "";
	files += stat((dir + "/t1").c_str(), &st) == 0 ? "t1 " : "";
	files += stat((dir + "/lock@t4").c_str(), &st) == 0 ? "lock@t4 " : "";
	files += stat((dir + "/lock@t5").c_str(), &st) == 0 ? "lock@t5 " : "";

	// A plugin-volumes that is a symbolic link, and an htcondor directory
	// that others can write, are ignored.
	std::string other = top + "/other";
	bool ignored = mkdir(other.c_str(), 0755) == 0 && mkdir((other + "/htcondor").c_str(), 0755) == 0 &&
		symlink(dir.c_str(), (other + "/htcondor/plugin-volumes").c_str()) == 0 &&
		cleanup(other) == VOLUME_PLUGIN_OK;
	unlink((other + "/htcondor/plugin-volumes").c_str());

	// A record in another format is left as it is.
	std::string odd = top + "/odd", odd_dir = odd + "/htcondor/plugin-volumes";
	std::string odd_text = "htcondor-plugin-volumes 2\nkind=vm driver=fake name=v7 id=id-7 tag=t7 uid=4242 state=mounted\n";
	bool odd_left = mkdir(odd.c_str(), 0755) == 0 && mkdir((odd + "/htcondor").c_str(), 0755) == 0 &&
		mkdir(odd_dir.c_str(), 0755) == 0 && put_file(odd_dir + "/record", odd_text, 0600) &&
		cleanup(odd) == VOLUME_PLUGIN_LEFT && get_file(odd_dir + "/record") == odd_text;
	unlink((odd_dir + "/record").c_str());
	rmdir(odd_dir.c_str());
	rmdir((odd + "/htcondor").c_str());
	rmdir(odd.c_str());
	ignored = ignored && chmod((top + "/htcondor").c_str(), 0777) == 0 &&
		cleanup(top) == VOLUME_PLUGIN_OK && ! HasPluginVolumeRecord(top, 0, 0);
	chmod((top + "/htcondor").c_str(), 0755);
	ignored = ignored && plugin.requests().size() == reqs.size() && HasPluginVolumeRecord(top, 0, 0);

	emit_input_header();
	emit_param("record", "fake v1 (free lock), fake v2 (unmounted), gone v3 (no such plugin), "
		"fake v4 (lock not root's), fake busy (Unmount fails), kind job v6, fake v7 (creating), "
		"fake v8 (the plugin no longer has it), fake v9 (creating; the plugin does not have it), "
		"fake stuck (Unmount and Remove fail); "
		"another record in format 2");
	emit_output_expected_header();
	std::string expected = "VolumeDriver.Unmount v1;VolumeDriver.Remove v1;VolumeDriver.Remove v2;"
		"VolumeDriver.Unmount busy;VolumeDriver.Remove busy;VolumeDriver.Remove v7;"
		"VolumeDriver.Unmount v8;VolumeDriver.Remove v8;VolumeDriver.List;"
		"VolumeDriver.Remove v9;VolumeDriver.List;"
		"VolumeDriver.Unmount stuck;VolumeDriver.Remove stuck;VolumeDriver.List;";
	std::string expected_left = "htcondor-plugin-volumes 1\n"
		"kind=vm driver=gone name=v3 id=id-3 tag=t3 uid=4242 state=mounted\n"
		"kind=vm driver=fake name=v4 id=id-4 tag=t4 uid=4242 state=mounted\n"
		"kind=job driver=fake name=v6 id=id-6 tag=t6 uid=4242 state=mounted cgroup=/x\n"
		"kind=vm driver=fake name=stuck id=id-10 tag=t10 uid=4242 state=mounted\n";
	std::string expected_files = "lock@t4 ";
	emit_retval("%s volumes left: %s files: %s; others ignored; format 2 left", expected.c_str(),
		expected_left.c_str(), expected_files.c_str());
	emit_output_actual_header();
	emit_retval("%s volumes %s (status %d): %s files: %s; others %s; %s", actual.c_str(),
		none_left ? "not left" : "left", cleanup_status, left.c_str(), files.c_str(),
		ignored ? "ignored" : "not ignored", odd_left ? "format 2 left" : "format 2 not left");

	for (const char *f: { "/record", "/lock@t1", "/lock@t4", "/lock@t5", "/t1/t1", "/t1" }) {
		unlink((dir + f).c_str());
		rmdir((dir + f).c_str());
	}
	rmdir(dir.c_str());
	rmdir((top + "/htcondor").c_str());
	rmdir((other + "/htcondor").c_str());
	rmdir(other.c_str());
	rmdir((top + "/run").c_str());
	rmdir(top.c_str());
	if (actual != expected || cleanup_status != VOLUME_PLUGIN_LEFT || left != expected_left ||
		files != expected_files || ! ignored || ! odd_left) { FAIL; }
	PASS;
}

// Makes <top>/htcondor/plugin-volumes, with the record recs, and returns
// the directory, or "".
static std::string
make_record(const std::string &top, const std::vector<PluginVolumeRecord> &recs)
{
	std::string dir = top + "/htcondor/plugin-volumes";
	if (mkdir((top + "/htcondor").c_str(), 0755) != 0 || mkdir(dir.c_str(), 0755) != 0) {
		return "";
	}
	int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
	std::string err;
	bool wrote = dfd >= 0 && WritePluginVolumeRecord(dfd, recs, err);
	if (dfd >= 0) { close(dfd); }
	return wrote ? dir : "";
}

static void
remove_record(const std::string &top)
{
	std::string dir = top + "/htcondor/plugin-volumes";
	unlink((dir + "/record").c_str());
	rmdir(dir.c_str());
	rmdir((top + "/htcondor").c_str());
	rmdir((top + "/run").c_str());
	rmdir(top.c_str());
}

// The calls in reqs from the first on, as "method name;".
static std::string
call_names(const std::vector<std::string> &reqs, size_t first = 0)
{
	std::string names;
	for (size_t i = first; i < reqs.size(); ++i) {
		const std::string &r = reqs[i];
		size_t at = r.find("\"Name\":\"");
		names += r.substr(0, r.find(' '));
		if (at != std::string::npos) {
			at += 8;
			names += " " + r.substr(at, r.find('"', at) - at);
		}
		names += ";";
	}
	return names;
}

static std::vector<std::string>
cleanup_args(const std::string &top)
{
	return { "cleanup", "--slot-dir=" + top, "--trusted-uid=0", "--trusted-gid=0", "--timeout=5",
		"--plugin-sockets=" + top + "/run", "--plugin-specs=" + top + "/nospecs" };
}

//------------------------------------------------------------------------------------
static bool test_cleanup_killed() {
	emit_test("condor_volume_plugin cleanup, killed partway, resumes where it was");
	std::string helper = helper_path();
	if (getuid() != 0 || helper.empty()) {
		emit_comment("not root, or condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty() || mkdir((top + "/run").c_str(), 0755) != 0) { FAIL; }
	FakePlugin plugin(top + "/run/fake.sock");
	if ( ! plugin.ok()) { FAIL; }
	std::vector<PluginVolumeRecord> recs = {
		{ "vm", "fake", "v1", "id-1", "t1", 4242, PluginVolumeState::Mounted, {} },
		{ "vm", "fake", "v2", "id-2", "t2", 4242, PluginVolumeState::Mounted, {} },
		{ "vm", "fake", "v3", "id-3", "t3", 4242, PluginVolumeState::Mounted, {} },
	};
	std::string dir = make_record(top, recs);
	if (dir.empty()) { FAIL; }

	// The first cleanup is killed while v2's Remove gets no answer.
	plugin.hang("v2");
	std::vector<std::string> args = cleanup_args(top);
	args.insert(args.begin(), helper);
	std::vector<char *> argv;
	for (auto &a: args) { argv.push_back(a.data()); }
	argv.push_back(nullptr);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	pid_t pid = -1;
	bool spawned = posix_spawn(&pid, helper.c_str(), &fa, nullptr, argv.data(), environ) == 0;
	posix_spawn_file_actions_destroy(&fa);
	bool hung = false;
	for (int i = 0; spawned && i < 200 && ! hung; ++i) {
		for (const auto &r: plugin.requests()) {
			hung = hung || call_names({ r }) == "VolumeDriver.Remove v2;";
		}
		if ( ! hung) { usleep(50 * 1000); }
	}
	std::string at_kill = get_file(dir + "/record");
	if (spawned) {
		kill(pid, SIGKILL);
		waitpid(pid, nullptr, 0);
	}
	plugin.release();
	size_t first = plugin.requests().size();

	// The second finds v1 gone from the record, v2 unmounted, and v3 as
	// it was.
	int status = run_helper(helper, cleanup_args(top)).status;
	std::string second = call_names(plugin.requests(), first);
	std::string expected_at_kill = "htcondor-plugin-volumes 1\n"
		"kind=vm driver=fake name=v2 id=id-2 tag=t2 uid=4242 state=unmounted\n"
		"kind=vm driver=fake name=v3 id=id-3 tag=t3 uid=4242 state=mounted\n";
	std::string expected_second = "VolumeDriver.Remove v2;VolumeDriver.Unmount v3;VolumeDriver.Remove v3;";
	std::string after = get_file(dir + "/record");

	emit_input_header();
	emit_param("record", "v1, v2, v3, mounted; the first cleanup is killed during v2's Remove");
	emit_output_expected_header();
	emit_retval("record when killed: %s second run: %s status 0, no record", expected_at_kill.c_str(),
		expected_second.c_str());
	emit_output_actual_header();
	emit_retval("record when killed: %s second run: %s status %d, record %s", at_kill.c_str(), second.c_str(),
		status, after.c_str());
	remove_record(top);
	if ( ! hung || at_kill != expected_at_kill || second != expected_second || status != VOLUME_PLUGIN_OK ||
		after != "(none)") { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_cleanup_busy() {
	emit_test("condor_volume_plugin cleanup leaves a record that another cleanup holds");
	std::string helper = helper_path();
	if (getuid() != 0 || helper.empty()) {
		emit_comment("not root, or condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty() || mkdir((top + "/run").c_str(), 0755) != 0) { FAIL; }
	FakePlugin plugin(top + "/run/fake.sock");
	if ( ! plugin.ok()) { FAIL; }
	std::vector<PluginVolumeRecord> recs = {
		{ "vm", "fake", "v1", "id-1", "t1", 4242, PluginVolumeState::Mounted, {} },
	};
	std::string dir = make_record(top, recs);
	if (dir.empty()) { FAIL; }
	std::string before = get_file(dir + "/record");
	int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
	bool held = dfd >= 0 && flock(dfd, LOCK_EX | LOCK_NB) == 0;
	int busy_status = run_helper(helper, cleanup_args(top)).status;
	size_t busy_requests = plugin.requests().size();
	std::string busy_record = get_file(dir + "/record");
	if (dfd >= 0) { close(dfd); }
	int free_status = run_helper(helper, cleanup_args(top)).status;

	emit_input_header();
	emit_param("record", "v1, mounted; its directory locked, then not");
	emit_output_expected_header();
	emit_retval("locked: status %d, no calls, record kept; unlocked: status 0", VOLUME_PLUGIN_LEFT);
	emit_output_actual_header();
	emit_retval("locked: status %d, %zu calls, record %s; unlocked: status %d", busy_status, busy_requests,
		busy_record == before ? "kept" : "changed", free_status);
	remove_record(top);
	if ( ! held || busy_status != VOLUME_PLUGIN_LEFT || busy_requests != 0 || busy_record != before ||
		free_status != VOLUME_PLUGIN_OK) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_remove_slot_dir() {
	emit_test("RemoveSlotDirExceptPluginVolumes() keeps the record and follows no link");
	if (getuid() != 0) {
		emit_comment("not root; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	std::string outside = make_temp_dir();
	if (top.empty() || outside.empty()) { FAIL; }
	std::string slot = top + "/dir_1";
	std::string dir = slot + "/htcondor/plugin-volumes";
	bool made = mkdir(slot.c_str(), 0755) == 0 && mkdir((slot + "/htcondor").c_str(), 0755) == 0 &&
		mkdir(dir.c_str(), 0755) == 0 && put_file(dir + "/record", "x", 0600) &&
		mkdir((slot + "/scratch").c_str(), 0700) == 0 && mkdir((slot + "/scratch/a").c_str(), 0) == 0 &&
		put_file(slot + "/scratch/f", "f", 0) && put_file(slot + "/htcondor/.update.ad", "u", 0600) &&
		put_file(outside + "/keep", "k", 0600) && mkdir((outside + "/sub").c_str(), 0755) == 0 &&
		put_file(outside + "/sub/keep", "k", 0600) &&
		symlink(outside.c_str(), (slot + "/scratch/link").c_str()) == 0 &&
		symlink((outside + "/sub").c_str(), (slot + "/htcondor/link").c_str()) == 0 &&
		chown((slot + "/scratch").c_str(), 4242, 4242) == 0;
	// A slot directory whose htcondor is a link to elsewhere.
	std::string slot2 = top + "/dir_2";
	made = made && mkdir(slot2.c_str(), 0755) == 0 &&
		symlink(outside.c_str(), (slot2 + "/htcondor").c_str()) == 0;
	if ( ! made) { FAIL; }
	bool ok1 = RemoveSlotDirExceptPluginVolumes(slot + "/", 0, 0);
	bool ok2 = RemoveSlotDirExceptPluginVolumes(slot2, 0, 0);
	struct stat st;
	std::string left;
	for (const char *f: { "/scratch", "/htcondor/.update.ad", "/htcondor/link", "/htcondor/plugin-volumes/record" }) {
		if (lstat((slot + f).c_str(), &st) == 0) { left += std::string(f) + " "; }
	}
	if (lstat((slot2 + "/htcondor").c_str(), &st) == 0) { left += "dir_2/htcondor "; }
	for (const char *f: { "/keep", "/sub/keep" }) {
		if (lstat((outside + f).c_str(), &st) == 0) { left += "outside" + std::string(f) + " "; }
	}
	std::string expected = "/htcondor/plugin-volumes/record outside/keep outside/sub/keep ";

	emit_input_header();
	emit_param("slot", "scratch (a user's, with an unreadable directory and file, and a link out), "
		"htcondor with a file, a link out and the record; a slot whose htcondor is a link out");
	emit_output_expected_header();
	emit_retval("true true, left: %s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s %s, left: %s", ok1 ? "true" : "false", ok2 ? "true" : "false", left.c_str());
	unlink((dir + "/record").c_str());
	rmdir(dir.c_str());
	rmdir((slot + "/htcondor").c_str());
	rmdir(slot.c_str());
	rmdir(slot2.c_str());
	rmdir(top.c_str());
	unlink((outside + "/sub/keep").c_str());
	rmdir((outside + "/sub").c_str());
	unlink((outside + "/keep").c_str());
	rmdir(outside.c_str());
	if ( ! ok1 || ! ok2 || left != expected) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_cleanup_retries() {
	emit_test("The condor_startd's tries to remove volumes, and the starter's exit code for one left");
	std::string actual;
	for (int tries = 1; tries <= 7; ++tries) {
		formatstr_cat(actual, "%d ", PluginVolumeCleanupDelay(tries));
	}
	bool breaks = STARTER_EXIT_PLUGIN_VOLUME_LEFT >= STARTER_EXIT_BROKEN_RES_FIRST &&
		STARTER_EXIT_PLUGIN_VOLUME_LEFT <= STARTER_EXIT_BROKEN_RES_LAST;
	formatstr_cat(actual, "limit %d, exit code %s", PLUGIN_VOLUME_CLEANUP_LIMIT,
		breaks ? "breaks the slot" : "does not break the slot");
	std::string expected = "300 600 1200 2400 3600 3600 3600 limit 86400, exit code breaks the slot";
	emit_input_header();
	emit_param("tries", "1 to 7");
	emit_output_expected_header();
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	if (actual != expected) { FAIL; }
	PASS;
}

//------------------------------------------------------------------------------------
static bool test_cleanup_command() {
	emit_test("condor_volume_plugin cleanup checks its arguments");
	std::string helper = helper_path();
	if (helper.empty()) {
		emit_comment("condor_volume_plugin was not built; skipped");
		PASS;
	}
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string slot = "--slot-dir=" + top;
	std::vector<std::vector<std::string>> cases = {
		{ slot, "--trusted-uid=0", "--trusted-gid=0", "--timeout=1" },
		{ slot, "--trusted-uid=0", "--trusted-gid=0" },
		{ "--slot-dir=rel", "--trusted-uid=0", "--trusted-gid=0", "--timeout=1" },
		{ slot, "--trusted-uid=-1", "--trusted-gid=0", "--timeout=1" },
		{ slot, "--trusted-uid=0", "--trusted-gid=0", "--timeout=0" },
		{ slot, "--trusted-uid=0", "--trusted-gid=0", "--timeout=1", "--other=1" },
		{ slot, "--trusted-uid=0", "--trusted-gid=0", "--timeout=1", slot },
		{ slot, "--trusted-uid=0", "--trusted-gid=0", "--timeout=1", "--socket=/x" },
	};
	std::string actual;
	for (auto &c: cases) {
		c.insert(c.begin(), "cleanup");
		actual += std::to_string(run_helper(helper, c).status);
	}
	rmdir(top.c_str());
	// With no record, the first is 0 as root and 2 otherwise.
	std::string expected = std::string(getuid() == 0 ? "0" : "2") + "2222222";
	emit_input_header();
	emit_param("arguments", "good (no record); no --timeout; relative directory; uid -1; timeout 0; "
		"an unknown option; the directory twice; --socket");
	emit_output_expected_header();
	emit_retval("%s", expected.c_str());
	emit_output_actual_header();
	emit_retval("%s", actual.c_str());
	if (actual != expected) { FAIL; }
	PASS;
}

#if defined(LINUX)
//------------------------------------------------------------------------------------
// Forks a child that opens lock, takes a shared lock on it, switches to
// uid (if this process is root), and forks a grandchild that keeps it
// open too, in a process group of their own.  Returns the child's pid
// once both are ready, or -1.
static pid_t
hold_lock(const std::string &lock, uid_t uid)
{
	int ready[2];
	if (pipe(ready) != 0) { return -1; }
	pid_t child = fork();
	if (child == 0) {
		close(ready[0]);
		setpgid(0, 0);
		int cfd = open(lock.c_str(), O_RDONLY);
		if (cfd < 0 || flock(cfd, LOCK_SH) != 0) { _exit(1); }
		if (getuid() == 0 && (setresgid(uid, uid, uid) != 0 || setresuid(uid, uid, uid) != 0)) { _exit(1); }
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
	if ( ! started && child > 0) {
		kill(child, SIGKILL);
		waitpid(child, nullptr, 0);
		return -1;
	}
	return child;
}

static bool test_lockout() {
	emit_test("LockOutVolumeUsers() kills the job's processes that hold a volume's lock");
	std::string top = make_temp_dir();
	if (top.empty()) { FAIL; }
	std::string lock = top + "/" + PluginVolumeLockName("tag");
	int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) { FAIL; }
	uid_t job_uid = getuid() == 0 ? 4242 : getuid();

	// Free: locked at once.
	std::string err;
	bool free_ok = LockOutVolumeUsers(fd, "tag", job_uid, 1, err);
	flock(fd, LOCK_UN);

	// Held by a child of the job's user, as virtiofsd holds it, and by
	// its own child.
	pid_t child = hold_lock(lock, job_uid);
	int status = 0;
	char link[PATH_MAX];
	if (child > 0 && getuid() == 0 &&
		readlink(("/proc/" + std::to_string(child) + "/fd/0").c_str(), link, sizeof(link)) < 0) {
		// Without CAP_SYS_PTRACE, root cannot see what other users'
		// processes have open.
		emit_comment("cannot read /proc/<pid>/fd of another user's process; skipped");
		kill(-child, SIGKILL);
		waitpid(child, &status, 0);
		close(fd);
		unlink(lock.c_str());
		rmdir(top.c_str());
		PASS;
	}
	bool held = child > 0 && flock(fd, LOCK_EX | LOCK_NB) != 0;
	err.clear();
	bool held_ok = child > 0 && LockOutVolumeUsers(fd, "tag", job_uid, 5, err);
	if (child > 0 && ! held_ok) {
		kill(-child, SIGKILL);
	}
	bool killed = child > 0 && waitpid(child, &status, 0) == child &&
		WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && held_ok;
	flock(fd, LOCK_UN);

	// Held by another user's process: not killed, so not locked.
	child = hold_lock(lock, job_uid);
	std::string other_err;
	bool other_ok = child > 0 && LockOutVolumeUsers(fd, "tag", job_uid + 1, 1, other_err);
	bool alive = child > 0 && waitpid(child, &status, WNOHANG) == 0;
	if (child > 0) {
		kill(-child, SIGKILL);
		waitpid(child, &status, 0);
	}

	emit_input_header();
	emit_param("lock", "free; held by the job's user (a child and a grandchild); held by another user");
	emit_output_expected_header();
	emit_retval("free: locked; job's: locked, child killed; other's: not locked, child alive");
	emit_output_actual_header();
	emit_retval("free: %s; job's: %s %s, child %s (%s); other's: %s, child %s", free_ok ? "locked" : "not locked",
		held ? "busy," : "not busy,", held_ok ? "locked" : "not locked",
		killed ? "killed" : "not killed", err.c_str(), other_ok ? "locked" : "not locked",
		alive ? "alive" : "not alive");

	close(fd);
	unlink(lock.c_str());
	rmdir(top.c_str());
	if ( ! free_ok || ! held || ! held_ok || ! killed || other_ok || ! alive) { FAIL; }
	PASS;
}
#endif
#endif

//------------------------------------------------------------------------------------
bool FTEST_volume_plugin() {
	emit_function("condor_volume_plugin / FindVolumePlugin / ParseVolumePluginOptions");
	emit_comment("Docker volume plugins for VM universe volumes.");

	FunctionDriver driver;
	driver.register_function(test_parse_options);
	driver.register_function(test_resolve_plugin_volume);
#if !defined(WIN32)
	driver.register_function(test_helper_calls);
	driver.register_function(test_create_left_no_volume);
	driver.register_function(test_find_plugin);
	driver.register_function(test_record_lines);
	driver.register_function(test_record_cleanup);
	driver.register_function(test_cleanup_killed);
	driver.register_function(test_cleanup_busy);
	driver.register_function(test_remove_slot_dir);
	driver.register_function(test_cleanup_retries);
	driver.register_function(test_cleanup_command);
#endif
#if defined(LINUX)
	driver.register_function(test_lockout);
#endif
	return driver.do_all_functions();
}
