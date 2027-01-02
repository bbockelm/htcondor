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

// condor_volume_plugin: the only part of HTCondor that calls Docker
// volume plugins (VolumeDriver.Create, Mount, Unmount and Remove, over
// the plugin's Unix socket).
//
//   condor_volume_plugin create  --socket=PATH --name=VOL [--opt=KEY=VALUE]... --timeout=SECS
//   condor_volume_plugin mount   --socket=PATH --name=VOL --id=ID --timeout=SECS
//   condor_volume_plugin unmount --socket=PATH --name=VOL --id=ID --timeout=SECS
//   condor_volume_plugin remove  --socket=PATH --name=VOL --timeout=SECS
//   condor_volume_plugin cleanup --slot-dir=DIR --trusted-uid=UID --trusted-gid=GID
//       --timeout=SECS [--plugin-sockets=DIR] [--plugin-specs=DIR]...
//
// mount prints the volume's Mountpoint on stdout.  A remove that fails
// counts as done if the plugin's VolumeDriver.List does not have the
// volume.  cleanup, which must run as root, locks out, unmounts
// and removes the volumes in the record below DIR (see volume_plugin.h),
// each call with SECS, and keeps in the record the volumes it could not
// remove.  Errors go to stderr, one line each.  The exit status is a
// htcondor::VolumePluginHelperStatus.

#include "condor_common.h"
#include "condor_debug.h"
#include "stl_string_utils.h"
#include "mount_volumes.h"
#include "volume_plugin.h"
#include "proc_family_direct_cgroup_v2.h"

#include "picojson/picojson.h"

#include <curl/curl.h>
#include <sys/file.h>
#include <sys/un.h>

#include <map>
#include <string>
#include <vector>

using namespace htcondor;

static const char *Me = "condor_volume_plugin";

// Most bytes read from a plugin.
static const size_t MAX_REPLY = 1 << 20;

// How long the processes still serving a volume have to exit once killed.
static const int LOCKOUT_WAIT = 10;
// The same for a vanilla universe job's processes: one that waits for a
// file server may take about 30 seconds.
static const int CGROUP_WAIT = 45;

// s with each control character replaced by a space.
static std::string
one_line(const std::string &s)
{
	std::string out = s;
	for (auto &c: out) {
		unsigned char u = (unsigned char)c;
		if (u < 0x20 || u == 0x7f) {
			c = ' ';
		}
	}
	return out;
}

namespace {

struct Reply {
	std::string body;
	bool too_long{false};
};

size_t
on_data(char *data, size_t size, size_t count, void *arg)
{
	Reply *reply = static_cast<Reply *>(arg);
	size_t len = size * count;
	if (reply->body.size() + len > MAX_REPLY) {
		reply->too_long = true;
		return 0;
	}
	reply->body.append(data, len);
	return len;
}

} // namespace

// POSTs body to /<method> on the plugin at socket_path, and sets obj to
// the reply's JSON object.  On failure, sets err.
static int
call(const std::string &socket_path, const std::string &method, const std::string &body,
	long timeout, picojson::object &obj, std::string &err)
{
	struct sockaddr_un sa;
	if (socket_path.empty() || socket_path.size() >= sizeof(sa.sun_path)) {
		formatstr(err, "%s: socket path '%s' is empty or too long", method.c_str(), socket_path.c_str());
		return VOLUME_PLUGIN_UNREACHABLE;
	}
	CURL *h = curl_easy_init();
	if ( ! h) {
		formatstr(err, "%s: cannot set up libcurl", method.c_str());
		return VOLUME_PLUGIN_NO_ANSWER;
	}
	// As dockerd sends it.
	std::string url = "http://plugin.moby.localhost/" + method;
	struct curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Accept: application/vnd.docker.plugins.v1.2+json");
	headers = curl_slist_append(headers, "Content-Type: application/json");
	headers = curl_slist_append(headers, "Expect:");
	Reply reply;
	char curl_err[CURL_ERROR_SIZE] = "";
	curl_easy_setopt(h, CURLOPT_UNIX_SOCKET_PATH, socket_path.c_str());
	curl_easy_setopt(h, CURLOPT_URL, url.c_str());
	curl_easy_setopt(h, CURLOPT_PROXY, "");
	curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(h, CURLOPT_TIMEOUT, timeout);
	curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.c_str());
	curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)body.size());
	curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_data);
	curl_easy_setopt(h, CURLOPT_WRITEDATA, &reply);
	curl_easy_setopt(h, CURLOPT_ERRORBUFFER, curl_err);
	CURLcode rc = curl_easy_perform(h);
	long status = 0;
	curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
	curl_easy_cleanup(h);
	curl_slist_free_all(headers);

	std::string why = curl_err[0] ? curl_err : curl_easy_strerror(rc);
	if (reply.too_long) {
		formatstr(err, "%s: the reply is longer than %zu bytes", method.c_str(), MAX_REPLY);
		return VOLUME_PLUGIN_NO_ANSWER;
	}
	if (rc == CURLE_COULDNT_CONNECT) {
		formatstr(err, "%s: cannot connect to %s: %s", method.c_str(), socket_path.c_str(), why.c_str());
		return VOLUME_PLUGIN_UNREACHABLE;
	}
	if (rc == CURLE_OPERATION_TIMEDOUT) {
		formatstr(err, "%s: no answer from %s within %ld seconds", method.c_str(),
			socket_path.c_str(), timeout);
		return VOLUME_PLUGIN_NO_ANSWER;
	}
	if (rc != CURLE_OK) {
		formatstr(err, "%s: %s: %s", method.c_str(), socket_path.c_str(), why.c_str());
		return VOLUME_PLUGIN_NO_ANSWER;
	}

	picojson::value v;
	bool is_object = picojson::parse(v, reply.body).empty() && v.is<picojson::object>();
	std::string plugin_err;
	if (is_object) {
		obj = v.get<picojson::object>();
		auto it = obj.find("Err");
		if (it != obj.end() && it->second.is<std::string>()) {
			plugin_err = it->second.get<std::string>();
		}
	}
	if (status != 200) {
		if ( ! plugin_err.empty()) {
			formatstr(err, "%s: %s (HTTP status %ld)", method.c_str(), plugin_err.c_str(), status);
		} else {
			formatstr(err, "%s: HTTP status %ld", method.c_str(), status);
		}
		return VOLUME_PLUGIN_FAILED;
	}
	if ( ! is_object) {
		formatstr(err, "%s: the reply is not a JSON object", method.c_str());
		return VOLUME_PLUGIN_NO_ANSWER;
	}
	if ( ! plugin_err.empty()) {
		formatstr(err, "%s: %s", method.c_str(), plugin_err.c_str());
		return VOLUME_PLUGIN_FAILED;
	}
	return VOLUME_PLUGIN_OK;
}

static std::string
name_body(const std::string &name, const std::string *id)
{
	std::string body = "{\"Name\":" + JsonQuote(name);
	if (id) {
		body += ",\"ID\":" + JsonQuote(*id);
	}
	return body + "}";
}

static int
plugin_create(const std::string &sock, const std::string &name,
	const std::vector<std::pair<std::string, std::string>> &opts, long timeout, std::string &err)
{
	std::string body = "{\"Name\":" + JsonQuote(name) + ",\"Opts\":{";
	bool first = true;
	for (const auto &[k, v]: opts) {
		if ( ! first) {
			body += ",";
		}
		first = false;
		body += JsonQuote(k) + ":" + JsonQuote(v);
	}
	body += "}}";
	picojson::object obj;
	return call(sock, "VolumeDriver.Create", body, timeout, obj, err);
}

static int
plugin_mount(const std::string &sock, const std::string &name, const std::string &id,
	long timeout, std::string &mountpoint, std::string &err)
{
	picojson::object obj;
	const std::string method = "VolumeDriver.Mount";
	int rc = call(sock, method, name_body(name, &id), timeout, obj, err);
	if (rc != VOLUME_PLUGIN_OK) {
		return rc;
	}
	auto it = obj.find("Mountpoint");
	if (it == obj.end() || ! it->second.is<std::string>() || it->second.get<std::string>().empty() ||
		one_line(it->second.get<std::string>()) != it->second.get<std::string>()) {
		formatstr(err, "%s: the reply has no usable Mountpoint", method.c_str());
		return VOLUME_PLUGIN_NO_ANSWER;
	}
	mountpoint = it->second.get<std::string>();
	return VOLUME_PLUGIN_OK;
}

// Whether the plugin at sock, asked with VolumeDriver.List, does not
// have volume name.  False if it could not say.
static bool
plugin_lacks(const std::string &sock, const std::string &name, long timeout)
{
	picojson::object obj;
	std::string err;
	if (call(sock, "VolumeDriver.List", "{}", timeout, obj, err) != VOLUME_PLUGIN_OK) {
		return false;
	}
	auto it = obj.find("Volumes");
	if (it == obj.end() || ! it->second.is<picojson::array>()) {
		return false;
	}
	for (const auto &v: it->second.get<picojson::array>()) {
		if ( ! v.is<picojson::object>()) {
			return false;
		}
		const auto &vol = v.get<picojson::object>();
		auto n = vol.find("Name");
		if (n == vol.end() || ! n->second.is<std::string>() || n->second.get<std::string>() == name) {
			return false;
		}
	}
	return true;
}

// A failed Unmount stands, whether or not the plugin still has the volume.
static int
plugin_unmount(const std::string &sock, const std::string &name, const std::string &id,
	long timeout, std::string &err)
{
	picojson::object obj;
	return call(sock, "VolumeDriver.Unmount", name_body(name, &id), timeout, obj, err);
}

// If the Remove fails and the plugin does not have the volume, that
// counts as done.
static int
plugin_remove(const std::string &sock, const std::string &name, long timeout, std::string &err)
{
	picojson::object obj;
	int rc = call(sock, "VolumeDriver.Remove", name_body(name, nullptr), timeout, obj, err);
	if (rc != VOLUME_PLUGIN_OK && rc != VOLUME_PLUGIN_UNREACHABLE && plugin_lacks(sock, name, timeout)) {
		dprintf(D_ALWAYS, "The plugin no longer has volume %s (%s)\n", name.c_str(), one_line(err).c_str());
		err.clear();
		return VOLUME_PLUGIN_OK;
	}
	return rc;
}

// Makes sure that none of the processes of the vanilla universe job that had
// the volume of rec (kind job) is left: kills what is in the job's cgroup,
// and waits until it is empty.  Kills only once, and only in the cgroup the
// record identifies, as later jobs may use a cgroup of the same name.  Sets
// changed if it changed rec.
static bool
stop_job(PluginVolumeRecord &rec, bool &changed, std::string &err)
{
	std::string cgroup, id_text;
	bool killed = false;
	for (const auto &o: rec.other) {
		if (o.starts_with("cgroup=")) {
			cgroup = o.substr(7);
		} else if (o.starts_with("cgroup_id=")) {
			id_text = o.substr(10);
		} else if (o == "killed=1") {
			killed = true;
		}
	}
	std::string why;
	if (cgroup.empty() || ! CheckVolumePath("/" + cgroup, why)) {
		err = "its record names no valid cgroup";
		return false;
	}
	bool has_id = ! id_text.empty() && id_text.size() <= 20 &&
		id_text.find_first_not_of("0123456789") == std::string::npos;
	uint64_t id = has_id ? strtoull(id_text.c_str(), nullptr, 10) : 0;
	bool send_kill = has_id && ! killed;
	if (ProcFamilyDirectCgroupV2::wait_until_empty(cgroup, send_kill, send_kill ? CGROUP_WAIT : 0,
			has_id ? &id : nullptr)) {
		return true;
	}
	if (send_kill) {
		rec.other.push_back("killed=1");
		changed = true;
	}
	formatstr(err, "processes remain in the cgroup %s", cgroup.c_str());
	return false;
}

// For each volume in the record below slot_dir: locks out the processes
// that still serve it, then unmounts and removes it, even if the Unmount
// fails.  A volume that cannot be locked out is neither unmounted nor
// removed; it stays in the record, with its lock file, as does a volume
// whose removal failed.  The record is rewritten
// after each volume is unmounted or removed, and is removed when no
// volume is left.  If another cleanup holds the directory of the record,
// this one leaves it alone.
static int
cleanup(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid, long timeout,
	const VolumePluginPaths &paths)
{
	std::string err;
	int dir_fd = OpenPluginVolumeDir(slot_dir, trusted_uid, trusted_gid, err);
	if (dir_fd < 0) {
		if ( ! err.empty()) {
			dprintf(D_ALWAYS, "Ignoring the volumes from plugins below %s: %s\n", slot_dir.c_str(), err.c_str());
		}
		return VOLUME_PLUGIN_OK;
	}
	if (flock(dir_fd, LOCK_EX | LOCK_NB) != 0) {
		dprintf(D_ALWAYS, "Leaving the volumes from plugins below %s: %s\n", slot_dir.c_str(),
			errno == EWOULDBLOCK ? "another cleanup is removing them" : strerror(errno));
		close(dir_fd);
		return VOLUME_PLUGIN_LEFT;
	}
	std::vector<PluginVolumeRecord> vols;
	if ( ! ReadPluginVolumeRecord(dir_fd, vols, err)) {
		dprintf(D_ALWAYS, "Leaving the volumes from plugins below %s: %s\n", slot_dir.c_str(), err.c_str());
		close(dir_fd);
		return VOLUME_PLUGIN_LEFT;
	}

	// The volumes not yet removed, as the record lists them.
	std::vector<bool> removed(vols.size(), false);
	auto save = [&]() {
		std::vector<PluginVolumeRecord> left;
		for (size_t i = 0; i < vols.size(); ++i) {
			if ( ! removed[i]) {
				left.push_back(vols[i]);
			}
		}
		std::string werr;
		if ( ! WritePluginVolumeRecord(dir_fd, left, werr)) {
			dprintf(D_ALWAYS, "Cannot update the record of volumes from plugins below %s: %s\n",
				slot_dir.c_str(), werr.c_str());
		}
	};

	for (size_t i = 0; i < vols.size(); ++i) {
		PluginVolumeRecord &rec = vols[i];
		// The processes serving kind vm are stopped below, by the lock.
		if (rec.kind == "job") {
			bool changed = false;
			if ( ! stop_job(rec, changed, err)) {
				dprintf(D_ALWAYS, "Leaving volume %s left by a job: %s\n", rec.name.c_str(), err.c_str());
				if (changed) {
					save();
				}
				continue;
			}
		} else if (rec.kind != "vm") {
			dprintf(D_ALWAYS, "Leaving volume %s: unknown kind %s\n", rec.name.c_str(), rec.kind.c_str());
			continue;
		}
		std::string sock;
		if ( ! FindVolumePlugin(rec.driver, sock, err, paths)) {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a job: %s\n", rec.name.c_str(), err.c_str());
			continue;
		}

		// Stop what still serves the volume, if anything does.  Without
		// a lock file, no launcher could have served it.
		std::string lock = PluginVolumeLockName(rec.tag);
		int lock_fd = openat(dir_fd, lock.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
		if (lock_fd < 0 && errno != ENOENT) {
			dprintf(D_ALWAYS, "Leaving volume %s left by a job: cannot open %s: %s\n",
				rec.name.c_str(), lock.c_str(), strerror(errno));
			continue;
		}
		if (lock_fd >= 0) {
			struct stat lst;
			bool ok = false;
			if (fstat(lock_fd, &lst) != 0 || ! S_ISREG(lst.st_mode) || lst.st_uid != 0) {
				err = lock + " is not root's file";
			} else {
				ok = LockOutVolumeUsers(lock_fd, rec.tag, rec.uid, LOCKOUT_WAIT, err);
			}
			if ( ! ok) {
				dprintf(D_ALWAYS, "Leaving volume %s left by a job: %s\n", rec.name.c_str(), err.c_str());
				close(lock_fd);
				continue;
			}
		}

		// A volume that was being created was never mounted.  A volume
		// that no process holds is removed even if its Unmount fails.
		if (rec.state == PluginVolumeState::Mounted) {
			if (plugin_unmount(sock, rec.name, rec.id, timeout, err) == VOLUME_PLUGIN_OK) {
				rec.state = PluginVolumeState::Unmounted;
				save();
			} else {
				dprintf(D_ALWAYS, "Unmounting volume %s left by a job failed: %s\n", rec.name.c_str(),
					one_line(err).c_str());
			}
		}
		if (plugin_remove(sock, rec.name, timeout, err) == VOLUME_PLUGIN_OK) {
			dprintf(D_ALWAYS, "Removed volume %s (plugin %s) left by a job\n", rec.name.c_str(), rec.driver.c_str());
			removed[i] = true;
			save();
			unlinkat(dir_fd, (rec.tag + "/" + rec.tag).c_str(), AT_REMOVEDIR);
			unlinkat(dir_fd, rec.tag.c_str(), AT_REMOVEDIR);
			if (lock_fd >= 0) {
				unlinkat(dir_fd, lock.c_str(), 0);
			}
		} else {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a job: %s\n", rec.name.c_str(),
				one_line(err).c_str());
		}
		if (lock_fd >= 0) {
			close(lock_fd);
		}
	}
	save();
	close(dir_fd);
	for (bool r: removed) {
		if ( ! r) {
			return VOLUME_PLUGIN_LEFT;
		}
	}
	return VOLUME_PLUGIN_OK;
}

static int
usage(const char *why)
{
	fprintf(stderr, "%s: %s\n"
		"Usage: %s create  --socket=PATH --name=VOL [--opt=KEY=VALUE]... --timeout=SECS\n"
		"       %s mount   --socket=PATH --name=VOL --id=ID --timeout=SECS\n"
		"       %s unmount --socket=PATH --name=VOL --id=ID --timeout=SECS\n"
		"       %s remove  --socket=PATH --name=VOL --timeout=SECS\n"
		"       %s cleanup --slot-dir=DIR --trusted-uid=UID --trusted-gid=GID --timeout=SECS\n"
		"                  [--plugin-sockets=DIR] [--plugin-specs=DIR]...\n",
		Me, why, Me, Me, Me, Me, Me);
	return VOLUME_PLUGIN_USAGE;
}

// A decimal number below 2^32, or -1.
static long long
number(const std::string &s)
{
	if (s.empty() || s.size() > 10 || s.find_first_not_of("0123456789") != std::string::npos) {
		return -1;
	}
	long long n = strtoll(s.c_str(), nullptr, 10);
	return n < 4294967295LL ? n : -1;
}

int
main(int argc, char *argv[])
{
	if (argc < 2) {
		return usage("no command");
	}
	std::string cmd = argv[1];
	bool calls = cmd == "create" || cmd == "mount" || cmd == "unmount" || cmd == "remove";
	if ( ! calls && cmd != "cleanup") {
		return usage("unknown command");
	}

	std::map<std::string, std::string> args;
	std::vector<std::pair<std::string, std::string>> opts;
	VolumePluginPaths paths;
	bool specs_given = false;
	for (int i = 2; i < argc; ++i) {
		std::string a = argv[i];
		size_t eq = a.find('=');
		if (a.compare(0, 2, "--") != 0 || eq == std::string::npos) {
			return usage(("bad argument " + a).c_str());
		}
		std::string key = a.substr(2, eq - 2), value = a.substr(eq + 1);
		if (key == "opt" && cmd == "create") {
			size_t kv = value.find('=');
			if (kv == std::string::npos || kv == 0) {
				return usage(("bad argument " + a).c_str());
			}
			opts.emplace_back(value.substr(0, kv), value.substr(kv + 1));
		} else if (key == "plugin-specs" && cmd == "cleanup") {
			if ( ! specs_given) {
				paths.specs.clear();
				specs_given = true;
			}
			paths.specs.push_back(value);
		} else if (args.count(key)) {
			return usage(("repeated argument " + a).c_str());
		} else {
			args[key] = value;
		}
	}
	auto take = [&args](const char *key, std::string &value) {
		auto it = args.find(key);
		if (it == args.end()) {
			return false;
		}
		value = it->second;
		args.erase(it);
		return true;
	};

	std::string timeout_arg;
	long long timeout = take("timeout", timeout_arg) ? number(timeout_arg) : -1;
	if (timeout <= 0 || timeout > 86400) {
		return usage("--timeout must be from 1 to 86400");
	}

	if (cmd == "cleanup") {
		std::string slot_dir, uid_arg, gid_arg, sockets, err;
		long long uid = take("trusted-uid", uid_arg) ? number(uid_arg) : -1;
		long long gid = take("trusted-gid", gid_arg) ? number(gid_arg) : -1;
		if (take("plugin-sockets", sockets)) {
			paths.sockets = sockets;
		}
		bool have_slot_dir = take("slot-dir", slot_dir);
		while (slot_dir.size() > 1 && slot_dir.back() == '/') {
			slot_dir.pop_back();
		}
		if ( ! have_slot_dir || ! CheckVolumePath(slot_dir, err)) {
			return usage("cleanup needs --slot-dir, an absolute directory");
		}
		if (uid < 0 || gid < 0) {
			return usage("cleanup needs --trusted-uid and --trusted-gid");
		}
		if ( ! args.empty()) {
			return usage(("unknown argument --" + args.begin()->first).c_str());
		}
		if (geteuid() != 0) {
			fprintf(stderr, "%s: cleanup must run as root\n", Me);
			return VOLUME_PLUGIN_USAGE;
		}
		dprintf_config_tool("TOOL", "");
		curl_global_init(CURL_GLOBAL_NOTHING);
		int rc = cleanup(slot_dir, (uid_t)uid, (gid_t)gid, (long)timeout, paths);
		curl_global_cleanup();
		return rc;
	}

	std::string sock, name, id;
	if ( ! take("socket", sock) || ! take("name", name)) {
		return usage("needs --socket and --name");
	}
	bool needs_id = cmd == "mount" || cmd == "unmount";
	if (needs_id != take("id", id)) {
		return usage(needs_id ? "needs --id" : "takes no --id");
	}
	if ( ! args.empty()) {
		return usage(("unknown argument --" + args.begin()->first).c_str());
	}

	curl_global_init(CURL_GLOBAL_NOTHING);
	std::string err, mountpoint;
	int rc = VOLUME_PLUGIN_OK;
	if (cmd == "create") {
		rc = plugin_create(sock, name, opts, (long)timeout, err);
	} else if (cmd == "mount") {
		rc = plugin_mount(sock, name, id, (long)timeout, mountpoint, err);
	} else if (cmd == "unmount") {
		rc = plugin_unmount(sock, name, id, (long)timeout, err);
	} else {
		rc = plugin_remove(sock, name, (long)timeout, err);
	}
	curl_global_cleanup();
	if (rc != VOLUME_PLUGIN_OK) {
		fprintf(stderr, "%s\n", one_line(err).c_str());
		return rc;
	}
	if (cmd == "mount") {
		printf("%s\n", mountpoint.c_str());
	}
	return VOLUME_PLUGIN_OK;
}
