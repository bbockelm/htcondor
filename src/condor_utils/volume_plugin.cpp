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
#include "condor_uid.h"
#include "stl_string_utils.h"
#include "safe_open.h"
#include "volume_plugin.h"

#include "picojson/picojson.h"

#include <chrono>
#include <string>
#include <vector>

#if !defined(WIN32)
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/un.h>
#endif

namespace htcondor {

const char * const VM_PLUGIN_VOLUMES_RECORD = "htcondor/vm-volumes/plugin-volumes";
const char * const VM_PLUGIN_VOLUME_LOCK_PREFIX = "lock@";

std::string
PluginVolumeLockName(const std::string &tag)
{
	return VM_PLUGIN_VOLUME_LOCK_PREFIX + tag;
}

// Most bytes read from a plugin or a spec file.
static const size_t MAX_REPLY = 1 << 20;

bool
ValidVolumePluginName(std::string_view name)
{
	if (name.empty() || name.size() > 255 || ! isalnum((unsigned char)name[0])) {
		return false;
	}
	for (char c: name) {
		if ( ! isalnum((unsigned char)c) && c != '_' && c != '.' && c != '-') {
			return false;
		}
	}
	return true;
}

std::string
JsonQuote(std::string_view s)
{
	std::string out = "\"";
	for (char c: s) {
		unsigned char u = (unsigned char)c;
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (u < 0x20 || u == 0x7f) {
				formatstr_cat(out, "\\u%04x", u);
			} else {
				out += c;
			}
		}
	}
	return out + "\"";
}

#if !defined(WIN32)

// Reads a small file that root or the condor user wrote.
static bool
read_small_file(const std::string &path, std::string &contents)
{
	int fd = safe_open_no_create(path.c_str(), O_RDONLY);
	if (fd < 0) {
		return false;
	}
	contents.clear();
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0 && contents.size() < MAX_REPLY) {
		contents.append(buf, (size_t)n);
	}
	close(fd);
	return n == 0;
}

static bool
unix_address(const std::string &addr, std::string &socket_path, std::string &err)
{
	const std::string scheme = "unix://";
	if (addr.compare(0, scheme.size(), scheme) != 0 || addr.size() <= scheme.size() ||
		addr[scheme.size()] != '/') {
		formatstr(err, "address '%s' is not a unix:// address", addr.c_str());
		return false;
	}
	socket_path = addr.substr(scheme.size());
	return true;
}

bool
FindVolumePlugin(const std::string &name, std::string &socket_path, std::string &err,
	const VolumePluginPaths &paths)
{
	if ( ! ValidVolumePluginName(name)) {
		formatstr(err, "'%s' is not a valid plugin name", name.c_str());
		return false;
	}
	auto candidates = [&name](const std::string &dir, const char *ext) {
		return std::vector<std::string>{ dir + "/" + name + ext, dir + "/" + name + "/" + name + ext };
	};

	struct stat st;
	for (const auto &p: candidates(paths.sockets, ".sock")) {
		if (stat(p.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
			socket_path = p;
			return true;
		}
	}

	std::vector<std::string> specs;
	for (const auto &dir: paths.specs) {
		for (const char *ext: { ".spec", ".json" }) {
			auto c = candidates(dir, ext);
			specs.insert(specs.end(), c.begin(), c.end());
		}
	}
	for (const auto &p: specs) {
		if (stat(p.c_str(), &st) != 0) {
			continue;
		}
		std::string text;
		if ( ! read_small_file(p, text)) {
			formatstr(err, "cannot read %s: %s", p.c_str(), strerror(errno));
			return false;
		}
		std::string addr;
		if (p.size() > 5 && p.compare(p.size() - 5, 5, ".json") == 0) {
			picojson::value v;
			std::string perr = picojson::parse(v, text);
			if ( ! perr.empty() || ! v.is<picojson::object>()) {
				formatstr(err, "%s is not a JSON object", p.c_str());
				return false;
			}
			const auto &obj = v.get<picojson::object>();
			auto it = obj.find("Addr");
			if (it == obj.end() || ! it->second.is<std::string>()) {
				formatstr(err, "%s has no Addr", p.c_str());
				return false;
			}
			addr = it->second.get<std::string>();
		} else {
			addr = text;
		}
		trim(addr);
		std::string why;
		if ( ! unix_address(addr, socket_path, why)) {
			formatstr(err, "%s: %s", p.c_str(), why.c_str());
			return false;
		}
		return true;
	}
	formatstr(err, "no volume plugin %s in %s", name.c_str(), paths.sockets.c_str());
	for (const auto &dir: paths.specs) {
		err += " or " + dir;
	}
	return false;
}

namespace {

using Clock = std::chrono::steady_clock;

// Milliseconds left until deadline, at least 0.
int
ms_left(Clock::time_point deadline)
{
	auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
	return left > 0 ? (int)std::min<long long>(left, 1000LL * 3600) : 0;
}

bool
wait_fd(int fd, short events, Clock::time_point deadline, std::string &err)
{
	while (true) {
		struct pollfd pfd = { fd, events, 0 };
		int rc = poll(&pfd, 1, ms_left(deadline));
		if (rc > 0) {
			return true;
		}
		if (rc == 0) {
			err = "timed out";
			return false;
		}
		if (errno != EINTR) {
			formatstr(err, "poll: %s", strerror(errno));
			return false;
		}
	}
}

// Splits an HTTP/1.x response into its status and its body, decoding a
// chunked body.
bool
parse_http_response(const std::string &raw, int &status, std::string &body, std::string &err)
{
	size_t end = raw.find("\r\n\r\n");
	if (end == std::string::npos) {
		err = "the reply has no complete HTTP header";
		return false;
	}
	std::string head = raw.substr(0, end);
	std::string rest = raw.substr(end + 4);
	size_t eol = head.find("\r\n");
	std::string status_line = head.substr(0, eol);
	if (status_line.compare(0, 7, "HTTP/1.") != 0 || status_line.size() < 12 ||
		! isdigit((unsigned char)status_line[9])) {
		err = "the reply is not HTTP/1.x";
		return false;
	}
	status = atoi(status_line.c_str() + 9);

	long long content_length = -1;
	bool chunked = false;
	size_t at = eol == std::string::npos ? head.size() : eol + 2;
	while (at < head.size()) {
		size_t next = head.find("\r\n", at);
		if (next == std::string::npos) {
			next = head.size();
		}
		std::string line = head.substr(at, next - at);
		at = next + 2;
		size_t colon = line.find(':');
		if (colon == std::string::npos) {
			continue;
		}
		std::string name = line.substr(0, colon);
		std::string value = line.substr(colon + 1);
		trim(value);
		if (strcasecmp(name.c_str(), "Content-Length") == 0) {
			char *e = nullptr;
			content_length = strtoll(value.c_str(), &e, 10);
			if (value.empty() || *e != '\0' || content_length < 0) {
				err = "the reply has a bad Content-Length";
				return false;
			}
		} else if (strcasecmp(name.c_str(), "Transfer-Encoding") == 0) {
			lower_case(value);
			chunked = value.find("chunked") != std::string::npos;
		}
	}

	if (chunked) {
		body.clear();
		size_t pos = 0;
		while (true) {
			size_t line_end = rest.find("\r\n", pos);
			if (line_end == std::string::npos) {
				err = "the reply's chunked body is cut short";
				return false;
			}
			char *e = nullptr;
			std::string size_text = rest.substr(pos, line_end - pos);
			unsigned long long n = strtoull(size_text.c_str(), &e, 16);
			if (size_text.empty() || (*e != '\0' && *e != ';') || n > MAX_REPLY) {
				err = "the reply's chunked body is malformed";
				return false;
			}
			pos = line_end + 2;
			if (n == 0) {
				return true;
			}
			if (rest.size() < pos + n + 2) {
				err = "the reply's chunked body is cut short";
				return false;
			}
			body.append(rest, pos, n);
			pos += n + 2;
		}
	}
	if (content_length >= 0) {
		if ((long long)rest.size() < content_length) {
			err = "the reply's body is cut short";
			return false;
		}
		body = rest.substr(0, (size_t)content_length);
		return true;
	}
	body = rest;
	return true;
}

// The reply as a JSON object, or false with err set, also if its Err is
// not empty.
bool
parse_reply(const std::string &method, const std::string &text, picojson::object &obj,
	std::string &err)
{
	picojson::value v;
	std::string perr = picojson::parse(v, text);
	if ( ! perr.empty() || ! v.is<picojson::object>()) {
		formatstr(err, "%s: the reply is not a JSON object", method.c_str());
		return false;
	}
	obj = v.get<picojson::object>();
	auto it = obj.find("Err");
	if (it != obj.end() && it->second.is<std::string>() && ! it->second.get<std::string>().empty()) {
		formatstr(err, "%s: %s", method.c_str(), it->second.get<std::string>().c_str());
		return false;
	}
	return true;
}

} // namespace

bool
VolumePluginClient::Call(const std::string &method, const std::string &body,
	std::string &reply, std::string &err)
{
	auto deadline = Clock::now() + std::chrono::seconds(m_timeout);
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (m_socket.empty() || m_socket.size() >= sizeof(sa.sun_path)) {
		formatstr(err, "%s: socket path '%s' is empty or too long", method.c_str(), m_socket.c_str());
		return false;
	}
	memcpy(sa.sun_path, m_socket.c_str(), m_socket.size());

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		formatstr(err, "%s: socket: %s", method.c_str(), strerror(errno));
		return false;
	}
	std::string why;
	bool ok = true;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		if (errno == EINPROGRESS || errno == EAGAIN) {
			int so_err = 0;
			socklen_t len = sizeof(so_err);
			ok = wait_fd(fd, POLLOUT, deadline, why) &&
				getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0;
			if (ok == false && why.empty()) {
				why = strerror(so_err ? so_err : errno);
			}
		} else {
			ok = false;
			why = strerror(errno);
		}
		if ( ! ok) {
			formatstr(err, "%s: cannot connect to %s: %s", method.c_str(), m_socket.c_str(), why.c_str());
			close(fd);
			return false;
		}
	}

	// As dockerd sends it.
	std::string request;
	formatstr(request, "POST /%s HTTP/1.1\r\nHost: plugin.moby.localhost\r\n"
		"Accept: application/vnd.docker.plugins.v1.2+json\r\n"
		"Content-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
		method.c_str(), body.size());
	request += body;
	size_t sent = 0;
	while (sent < request.size()) {
		ssize_t n = send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
		if (n > 0) {
			sent += (size_t)n;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			if ( ! wait_fd(fd, POLLOUT, deadline, why)) {
				formatstr(err, "%s: sending to %s: %s", method.c_str(), m_socket.c_str(), why.c_str());
				close(fd);
				return false;
			}
		} else {
			formatstr(err, "%s: sending to %s: %s", method.c_str(), m_socket.c_str(), strerror(errno));
			close(fd);
			return false;
		}
	}

	// Read to EOF; the plugin closes the connection after its reply.
	std::string raw;
	char buf[8192];
	while (true) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n > 0) {
			raw.append(buf, (size_t)n);
			if (raw.size() > MAX_REPLY) {
				formatstr(err, "%s: the reply is longer than %zu bytes", method.c_str(), MAX_REPLY);
				close(fd);
				return false;
			}
		} else if (n == 0) {
			break;
		} else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
			if ( ! wait_fd(fd, POLLIN, deadline, why)) {
				formatstr(err, "%s: waiting for %s: %s", method.c_str(), m_socket.c_str(), why.c_str());
				close(fd);
				return false;
			}
		} else {
			formatstr(err, "%s: reading from %s: %s", method.c_str(), m_socket.c_str(), strerror(errno));
			close(fd);
			return false;
		}
	}
	close(fd);

	int status = 0;
	if ( ! parse_http_response(raw, status, reply, why)) {
		formatstr(err, "%s: %s", method.c_str(), why.c_str());
		return false;
	}
	if (status != 200) {
		picojson::object obj;
		if ( ! parse_reply(method, reply, obj, err)) {
			// err has the plugin's Err, or says the body is not JSON.
			formatstr_cat(err, " (HTTP status %d)", status);
		} else {
			formatstr(err, "%s: HTTP status %d", method.c_str(), status);
		}
		return false;
	}
	return true;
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

bool
VolumePluginClient::Create(const std::string &name,
	const std::vector<std::pair<std::string, std::string>> &opts, std::string &err)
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
	std::string reply;
	picojson::object obj;
	const std::string method = "VolumeDriver.Create";
	return Call(method, body, reply, err) && parse_reply(method, reply, obj, err);
}

bool
VolumePluginClient::Mount(const std::string &name, const std::string &id,
	std::string &mountpoint, std::string &err)
{
	std::string reply;
	picojson::object obj;
	const std::string method = "VolumeDriver.Mount";
	if ( ! Call(method, name_body(name, &id), reply, err) || ! parse_reply(method, reply, obj, err)) {
		return false;
	}
	auto it = obj.find("Mountpoint");
	if (it == obj.end() || ! it->second.is<std::string>() || it->second.get<std::string>().empty()) {
		formatstr(err, "%s: the reply has no Mountpoint", method.c_str());
		return false;
	}
	mountpoint = it->second.get<std::string>();
	return true;
}

bool
VolumePluginClient::Unmount(const std::string &name, const std::string &id, std::string &err)
{
	std::string reply;
	picojson::object obj;
	const std::string method = "VolumeDriver.Unmount";
	return Call(method, name_body(name, &id), reply, err) && parse_reply(method, reply, obj, err);
}

bool
VolumePluginClient::Remove(const std::string &name, std::string &err)
{
	std::string reply;
	picojson::object obj;
	const std::string method = "VolumeDriver.Remove";
	return Call(method, name_body(name, nullptr), reply, err) && parse_reply(method, reply, obj, err);
}

// Kills every process other than this one that has the file st open.
static void
kill_file_holders(const struct stat &st)
{
	DIR *proc = opendir("/proc");
	if ( ! proc) {
		dprintf(D_ERROR, "Cannot read /proc: %s\n", strerror(errno));
		return;
	}
	pid_t me = getpid();
	struct dirent *de;
	while ((de = readdir(proc))) {
		char *end = nullptr;
		long pid = strtol(de->d_name, &end, 10);
		if (pid <= 0 || *end != '\0' || pid == (long)me) {
			continue;
		}
		std::string fds;
		formatstr(fds, "/proc/%ld/fd", pid);
		DIR *fd_dir = opendir(fds.c_str());
		if ( ! fd_dir) {
			continue;
		}
		struct dirent *fe;
		while ((fe = readdir(fd_dir))) {
			struct stat fst;
			if (fe->d_name[0] == '.' || fstatat(dirfd(fd_dir), fe->d_name, &fst, 0) != 0) {
				continue;
			}
			if (fst.st_dev == st.st_dev && fst.st_ino == st.st_ino) {
				dprintf(D_ALWAYS, "Killing process %ld, which still serves a VM volume\n", pid);
				kill((pid_t)pid, SIGKILL);
				break;
			}
		}
		closedir(fd_dir);
	}
	closedir(proc);
}

bool
LockOutVolumeUsers(int lock_fd, int wait_secs, std::string &err)
{
	if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
		return true;
	}
	if (errno != EWOULDBLOCK) {
		formatstr(err, "cannot lock the volume's lock file: %s", strerror(errno));
		return false;
	}
	struct stat st;
	if (fstat(lock_fd, &st) != 0) {
		formatstr(err, "cannot stat the volume's lock file: %s", strerror(errno));
		return false;
	}
	kill_file_holders(st);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait_secs);
	do {
		if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
			return true;
		}
		usleep(100 * 1000);
	} while (std::chrono::steady_clock::now() < deadline);
	err = "a process serving the volume did not exit";
	return false;
}

bool
WritePluginVolumeRecord(int dir_fd, const std::vector<PluginVolumeRecord> &vols, std::string &err)
{
	const char *leaf = strrchr(VM_PLUGIN_VOLUMES_RECORD, '/') + 1;
	std::string text;
	for (const auto &v: vols) {
		text += v.driver + " " + v.name + " " + v.id + "\n";
	}
	std::string tmp = std::string(leaf) + ".new";
	unlinkat(dir_fd, tmp.c_str(), 0);
	int fd = openat(dir_fd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		formatstr(err, "cannot create %s: %s", tmp.c_str(), strerror(errno));
		return false;
	}
	bool ok = full_write(fd, text.data(), text.size()) == (ssize_t)text.size();
	if (close(fd) != 0) {
		ok = false;
	}
	if ( ! ok || renameat(dir_fd, tmp.c_str(), dir_fd, leaf) != 0) {
		formatstr(err, "cannot write %s: %s", leaf, strerror(errno));
		unlinkat(dir_fd, tmp.c_str(), 0);
		return false;
	}
	return true;
}

void
CleanupPluginVolumeRecord(const std::string &slot_dir, int timeout,
	const VolumePluginPaths &paths)
{
	std::string path = slot_dir;
	while ( ! path.empty() && path.back() == '/') {
		path.pop_back();
	}
	path += "/";
	path += VM_PLUGIN_VOLUMES_RECORD;

	TemporaryPrivSentry sentry(PRIV_ROOT);
	int fd = safe_open_no_create(path.c_str(), O_RDONLY);
	if (fd < 0) {
		return;
	}
	struct stat st;
	std::string text;
	bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 &&
		(st.st_mode & 022) == 0 && st.st_size < (off_t)MAX_REPLY;
	if (ok) {
		char buf[4096];
		ssize_t n;
		while ((n = read(fd, buf, sizeof(buf))) > 0) {
			text.append(buf, (size_t)n);
		}
	}
	close(fd);
	if ( ! ok) {
		dprintf(D_ALWAYS, "Ignoring %s: it is not a file that only root can write\n", path.c_str());
		return;
	}

	// Stop what still serves the volumes, if anything does.
	std::string dir = path.substr(0, path.rfind('/'));
	std::vector<int> lock_fds;
	DIR *d = opendir(dir.c_str());
	if (d) {
		struct dirent *de;
		while ((de = readdir(d))) {
			if (strncmp(de->d_name, VM_PLUGIN_VOLUME_LOCK_PREFIX,
					strlen(VM_PLUGIN_VOLUME_LOCK_PREFIX)) != 0) {
				continue;
			}
			int lock_fd = openat(dirfd(d), de->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
			struct stat lst;
			if (lock_fd < 0) {
				continue;
			}
			std::string err;
			if (fstat(lock_fd, &lst) != 0 || ! S_ISREG(lst.st_mode) || lst.st_uid != 0) {
				dprintf(D_ALWAYS, "Ignoring %s/%s: not root's file\n", dir.c_str(), de->d_name);
				close(lock_fd);
			} else if ( ! LockOutVolumeUsers(lock_fd, 10, err)) {
				dprintf(D_ALWAYS, "VM volume lock %s/%s: %s\n", dir.c_str(), de->d_name, err.c_str());
				lock_fds.push_back(lock_fd);
			} else {
				lock_fds.push_back(lock_fd);
			}
		}
		closedir(d);
	}

	bool all_removed = true;
	for (const auto &line: StringTokenIterator(text, "\n")) {
		std::vector<std::string> f;
		for (const auto &w: StringTokenIterator(line, " ")) {
			f.push_back(w);
		}
		if (f.size() != 3 || ! ValidVolumePluginName(f[0])) {
			dprintf(D_ALWAYS, "Ignoring a bad line in %s\n", path.c_str());
			continue;
		}
		std::string sock, err;
		if ( ! FindVolumePlugin(f[0], sock, err, paths)) {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a VM job: %s\n", f[1].c_str(), err.c_str());
			all_removed = false;
			continue;
		}
		VolumePluginClient client(sock, timeout);
		if ( ! client.Unmount(f[1], f[2], err)) {
			dprintf(D_ALWAYS, "Volume %s left by a VM job: %s\n", f[1].c_str(), err.c_str());
		}
		if (client.Remove(f[1], err)) {
			dprintf(D_ALWAYS, "Removed volume %s (plugin %s) left by a VM job\n", f[1].c_str(), f[0].c_str());
		} else {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a VM job: %s\n", f[1].c_str(), err.c_str());
			all_removed = false;
		}
	}
	for (int lock_fd: lock_fds) {
		close(lock_fd);
	}
	if (all_removed) {
		unlink(path.c_str());
	}
}

#endif // !WIN32

} // namespace htcondor
