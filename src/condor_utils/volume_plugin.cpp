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
#include "directory.h"
#include "mount_volumes.h"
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
#include <sys/syscall.h>
#include <sys/un.h>
#endif

namespace htcondor {

const char * const VM_PLUGIN_VOLUMES_RECORD = "htcondor/vm-volumes/plugin-volumes";
// Its parts.
static const char * const RECORD_TOP = "htcondor";
static const char * const RECORD_DIR = "vm-volumes";
static const char * const RECORD_LEAF = "plugin-volumes";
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

// Reads at most max bytes of name in directory dir_fd.
static bool
read_small_at(int dir_fd, const char *name, size_t max, std::string &text)
{
	int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	text.clear();
	char buf[4096];
	ssize_t n;
	while (text.size() < max && (n = read(fd, buf, sizeof(buf))) > 0) {
		text.append(buf, (size_t)n);
	}
	close(fd);
	return true;
}

// Whether the real, effective, saved and file system user ids of the
// process whose /proc directory is pid_fd are all uid.
static bool
process_uids_are(int pid_fd, unsigned long uid)
{
	std::string status;
	if ( ! read_small_at(pid_fd, "status", 65536, status)) {
		return false;
	}
	size_t at = status.find("\nUid:");
	if (at == std::string::npos) {
		return false;
	}
	const char *p = status.c_str() + at + 5;
	for (int i = 0; i < 4; ++i) {
		char *end = nullptr;
		errno = 0;
		unsigned long id = strtoul(p, &end, 10);
		if (errno != 0 || end == p || id != uid) {
			return false;
		}
		p = end;
	}
	return true;
}

// Whether descriptor fd_name of the process whose /proc directory is
// pid_fd is a file named lock_name (with inode ino, where the system
// says), from the descriptor's link and fdinfo, without following it.
static bool
fd_is_lock(int pid_fd, int fd_dir_fd, const char *fd_name, const std::string &lock_name, ino_t ino)
{
	char target[PATH_MAX + 1];
	ssize_t n = readlinkat(fd_dir_fd, fd_name, target, sizeof(target) - 1);
	if (n <= 0) {
		return false;
	}
	std::string link(target, (size_t)n);
	const std::string deleted = " (deleted)";
	if (link.size() > deleted.size() && link.compare(link.size() - deleted.size(), deleted.size(), deleted) == 0) {
		link.resize(link.size() - deleted.size());
	}
	size_t slash = link.rfind('/');
	if (slash == std::string::npos || link.compare(slash + 1, std::string::npos, lock_name) != 0) {
		return false;
	}
	std::string info;
	std::string info_name = std::string("fdinfo/") + fd_name;
	if ( ! read_small_at(pid_fd, info_name.c_str(), 65536, info)) {
		return false;
	}
	size_t at = info.find("\nino:");
	if (at == std::string::npos) {
		// Older kernels do not say.
		return true;
	}
	return strtoull(info.c_str() + at + 5, nullptr, 10) == (unsigned long long)ino;
}

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
static int
open_pidfd(pid_t pid)
{
	return (int)syscall(SYS_pidfd_open, pid, 0);
}

static int
pidfd_kill(int pidfd)
{
	return (int)syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0);
}
#else
static int
open_pidfd(pid_t)
{
	errno = ENOSYS;
	return -1;
}

static int
pidfd_kill(int)
{
	errno = ENOSYS;
	return -1;
}
#endif

// Kills every process other than this one whose user ids are all uid and
// that has the lock file lock_name (inode ino) open.
static void
kill_lock_holders(const std::string &lock_name, ino_t ino, unsigned long uid)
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
		// Opened first: if the pid is reused after this, the signal
		// goes nowhere.
		int pidfd = open_pidfd((pid_t)pid);
		if (pidfd < 0 && errno != ENOSYS) {
			continue;
		}
		int pid_fd = openat(dirfd(proc), de->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		int fd_dir_fd = pid_fd < 0 ? -1 :
			openat(pid_fd, "fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		DIR *fd_dir = fd_dir_fd < 0 ? nullptr : fdopendir(fd_dir_fd);
		if ( ! fd_dir && fd_dir_fd >= 0) {
			close(fd_dir_fd);
		}
		if (fd_dir && process_uids_are(pid_fd, uid)) {
			struct dirent *fe;
			while ((fe = readdir(fd_dir))) {
				if (fe->d_name[0] == '.' || ! fd_is_lock(pid_fd, dirfd(fd_dir), fe->d_name, lock_name, ino)) {
					continue;
				}
				dprintf(D_ALWAYS, "Killing process %ld, which still serves a VM volume\n", pid);
				if (pidfd >= 0) {
					pidfd_kill(pidfd);
				} else {
					kill((pid_t)pid, SIGKILL);
				}
				break;
			}
		}
		if (fd_dir) {
			closedir(fd_dir);
		}
		if (pid_fd >= 0) {
			close(pid_fd);
		}
		if (pidfd >= 0) {
			close(pidfd);
		}
	}
	closedir(proc);
}

bool
LockOutVolumeUsers(int lock_fd, const std::string &tag, unsigned long job_uid, int wait_secs,
	std::string &err)
{
	if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
		return true;
	}
	if (errno != EWOULDBLOCK) {
		formatstr(err, "cannot lock the volume's lock file: %s", strerror(errno));
		return false;
	}
	if (job_uid == 0) {
		err = "the volume's lock is held, and the job's uid is 0";
		return false;
	}
	struct stat st;
	if (fstat(lock_fd, &st) != 0) {
		formatstr(err, "cannot stat the volume's lock file: %s", strerror(errno));
		return false;
	}
	kill_lock_holders(PluginVolumeLockName(tag), st.st_ino, job_uid);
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
	const char *leaf = RECORD_LEAF;
	if (vols.empty()) {
		if (unlinkat(dir_fd, leaf, 0) != 0 && errno != ENOENT) {
			formatstr(err, "cannot remove %s: %s", leaf, strerror(errno));
			return false;
		}
		return true;
	}
	std::string text = FormatPluginVolumeRecord(vols);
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

int
OpenPluginVolumeDir(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid,
	std::string &err)
{
	err.clear();
	std::string dir = slot_dir;
	while (dir.size() > 1 && dir.back() == '/') {
		dir.pop_back();
	}
	std::string htcondor_dir = dir + "/" + RECORD_TOP;
	struct stat st;
	if (lstat(htcondor_dir.c_str(), &st) != 0 && (errno == ENOENT || errno == ENOTDIR)) {
		return -1;
	}
	int htcondor_fd = OpenVolumeBaseTrusted(htcondor_dir, trusted_uid, trusted_gid, err);
	if (htcondor_fd < 0) {
		return -1;
	}
	const char *leaf = RECORD_DIR;
	int fd = openat(htcondor_fd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	int open_errno = errno;
	close(htcondor_fd);
	if (fd < 0) {
		if (open_errno != ENOENT) {
			formatstr(err, "cannot open %s/%s: %s", htcondor_dir.c_str(), leaf,
				strerror(open_errno));
		}
		return -1;
	}
	if (fstat(fd, &st) != 0 || st.st_uid != 0 || (st.st_mode & 022) != 0) {
		formatstr(err, "%s/%s is not a directory that only root can write", htcondor_dir.c_str(),
			leaf);
		close(fd);
		return -1;
	}
	return fd;
}

bool
HasPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid)
{
	std::string err;
	int dir_fd = OpenPluginVolumeDir(slot_dir, trusted_uid, trusted_gid, err);
	if (dir_fd < 0) {
		if ( ! err.empty()) {
			dprintf(D_FULLDEBUG, "No record of VM volumes in %s: %s\n", slot_dir.c_str(), err.c_str());
		}
		return false;
	}
	const char *leaf = RECORD_LEAF;
	struct stat st;
	bool has = fstatat(dir_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0;
	close(dir_fd);
	return has;
}

bool
CleanupPluginVolumeRecord(const std::string &slot_dir, uid_t trusted_uid, gid_t trusted_gid,
	int timeout, const VolumePluginPaths &paths)
{
	std::string err;
	int dir_fd = OpenPluginVolumeDir(slot_dir, trusted_uid, trusted_gid, err);
	if (dir_fd < 0) {
		if ( ! err.empty()) {
			dprintf(D_ALWAYS, "Ignoring the VM volumes below %s: %s\n", slot_dir.c_str(), err.c_str());
		}
		return true;
	}
	const char *leaf = RECORD_LEAF;
	std::string path = slot_dir + "/" + VM_PLUGIN_VOLUMES_RECORD;
	int fd = openat(dir_fd, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		close(dir_fd);
		return true;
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
		close(dir_fd);
		return true;
	}

	std::vector<PluginVolumeRecord> left;
	for (const auto &line: StringTokenIterator(text, "\n")) {
		PluginVolumeRecord rec;
		if ( ! ParsePluginVolumeRecordLine(line, rec)) {
			dprintf(D_ALWAYS, "Ignoring a bad line in %s\n", path.c_str());
			continue;
		}
		std::string sock;
		if ( ! FindVolumePlugin(rec.driver, sock, err, paths)) {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a VM job: %s\n", rec.name.c_str(), err.c_str());
			left.push_back(rec);
			continue;
		}

		// Stop what still serves the volume, if anything does.  Without
		// a lock file, no launcher could have served it.
		std::string lock = PluginVolumeLockName(rec.tag);
		int lock_fd = openat(dir_fd, lock.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
		if (lock_fd < 0 && errno != ENOENT) {
			dprintf(D_ALWAYS, "Leaving volume %s left by a VM job: cannot open %s: %s\n",
				rec.name.c_str(), lock.c_str(), strerror(errno));
			left.push_back(rec);
			continue;
		}
		if (lock_fd >= 0) {
			struct stat lst;
			if (fstat(lock_fd, &lst) != 0 || ! S_ISREG(lst.st_mode) || lst.st_uid != 0) {
				err = lock + " is not root's file";
				ok = false;
			} else {
				ok = LockOutVolumeUsers(lock_fd, rec.tag, rec.uid, 10, err);
			}
			if ( ! ok) {
				dprintf(D_ALWAYS, "Leaving volume %s left by a VM job: %s\n", rec.name.c_str(), err.c_str());
				close(lock_fd);
				left.push_back(rec);
				continue;
			}
		}

		VolumePluginClient client(sock, timeout);
		if ( ! rec.unmounted) {
			if ( ! client.Unmount(rec.name, rec.id, err)) {
				dprintf(D_ALWAYS, "Leaving volume %s left by a VM job: %s\n", rec.name.c_str(), err.c_str());
				left.push_back(rec);
				if (lock_fd >= 0) {
					close(lock_fd);
				}
				continue;
			}
			rec.unmounted = true;
		}
		if (client.Remove(rec.name, err)) {
			dprintf(D_ALWAYS, "Removed volume %s (plugin %s) left by a VM job\n", rec.name.c_str(), rec.driver.c_str());
			unlinkat(dir_fd, (rec.tag + "/" + rec.tag).c_str(), AT_REMOVEDIR);
			unlinkat(dir_fd, rec.tag.c_str(), AT_REMOVEDIR);
			if (lock_fd >= 0) {
				unlinkat(dir_fd, lock.c_str(), 0);
			}
		} else {
			dprintf(D_ALWAYS, "Cannot remove volume %s left by a VM job: %s\n", rec.name.c_str(), err.c_str());
			left.push_back(rec);
		}
		if (lock_fd >= 0) {
			close(lock_fd);
		}
	}
	if ( ! WritePluginVolumeRecord(dir_fd, left, err)) {
		dprintf(D_ALWAYS, "Cannot update %s: %s\n", path.c_str(), err.c_str());
	}
	close(dir_fd);
	return left.empty();
}

int
CleanupPluginVolumesCommand(int argc, char *argv[], const char *me)
{
	std::string slot_dir;
	long long trusted_uid = -1, trusted_gid = -1, timeout = -1;
	for (int i = 1; i < argc; ++i) {
		const char *a = argv[i];
		const char *eq = strchr(a, '=');
		std::string name = eq ? std::string(a, eq - a) : a;
		const char *value = eq ? eq + 1 : "";
		char *end = nullptr;
		errno = 0;
		long long n = strtoll(value, &end, 10);
		bool number = isdigit((unsigned char)*value) && *end == '\0' && errno == 0 && n < 4294967295LL;
		if (name == "--cleanup-plugin-volumes" && eq && slot_dir.empty()) {
			slot_dir = value;
		} else if (name == "--trusted-uid" && number) {
			trusted_uid = n;
		} else if (name == "--trusted-gid" && number) {
			trusted_gid = n;
		} else if (name == "--timeout" && number && n > 0 && n < 86400) {
			timeout = n;
		} else {
			fprintf(stderr, "%s: bad argument %s\n", me, a);
			return 2;
		}
	}
	std::string err;
	if ( ! CheckVolumePath(slot_dir, err) || trusted_uid < 0 || trusted_gid < 0 || timeout < 0) {
		fprintf(stderr, "%s: --cleanup-plugin-volumes needs an absolute directory, "
			"--trusted-uid, --trusted-gid and --timeout\n", me);
		return 2;
	}
	if (geteuid() != 0) {
		fprintf(stderr, "%s: --cleanup-plugin-volumes must run as root\n", me);
		return 2;
	}
	return CleanupPluginVolumeRecord(slot_dir, (uid_t)trusted_uid, (gid_t)trusted_gid, (int)timeout) ? 0 : 3;
}

#endif // !WIN32

// Removes every entry of dir except keep.
static bool
remove_all_but(const std::string &dir, const char *keep)
{
	Directory d(dir.c_str(), PRIV_ROOT);
	bool ok = true;
	const char *name;
	while ((name = d.Next())) {
		if (strcmp(name, keep) != 0 && ! d.Remove_Current_File()) {
			ok = false;
		}
	}
	return ok;
}

bool
RemoveSlotDirExceptPluginVolumes(const std::string &slot_dir)
{
	bool ok = remove_all_but(slot_dir, RECORD_TOP);
	return remove_all_but(slot_dir + "/" + RECORD_TOP, RECORD_DIR) && ok;
}

std::string
FormatPluginVolumeRecord(const std::vector<PluginVolumeRecord> &vols)
{
	std::string text;
	for (const auto &v: vols) {
		formatstr_cat(text, "%s %s %s %s %lu %s\n", v.driver.c_str(), v.name.c_str(), v.id.c_str(),
			v.tag.c_str(), v.uid, v.unmounted ? "unmounted" : "mounted");
	}
	return text;
}

bool
ParsePluginVolumeRecordLine(const std::string &line, PluginVolumeRecord &rec)
{
	std::vector<std::string> f;
	for (const auto &w: StringTokenIterator(line, " ")) {
		f.push_back(w);
	}
	if (f.size() != 6 || ! ValidVolumePluginName(f[0]) || ! ValidPluginVolumeName(f[1]) ||
		f[3] == "." || f[3] == ".." || f[3].find_first_of("/@") != std::string::npos ||
		(f[5] != "mounted" && f[5] != "unmounted")) {
		return false;
	}
	char *end = nullptr;
	errno = 0;
	unsigned long uid = strtoul(f[4].c_str(), &end, 10);
	if (errno != 0 || *end != '\0' || ! isdigit((unsigned char)f[4][0]) || uid == 0) {
		return false;
	}
	rec.driver = f[0];
	rec.name = f[1];
	rec.id = f[2];
	rec.tag = f[3];
	rec.uid = uid;
	rec.unmounted = f[5] == "unmounted";
	return true;
}

} // namespace htcondor
