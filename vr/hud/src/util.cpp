#include "util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sfhud {

bool readFile(const std::string& path, std::string& out, size_t maxBytes) {
    out.clear();
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > maxBytes) break;
    }
    close(fd);
    return true;
}

static bool writeAll(int fd, const char* p, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool writeFileAtomic(const std::string& path, const std::string& data, unsigned mode, std::string* err) {
    static std::atomic<uint64_t> sTmpSeq{0};
    std::string dir = dirName(path);
    if (!dir.empty() && !isDir(dir)) mkdirs(dir);
    std::string tmp = strfmt("%s.tmp.%d.%llu", path.c_str(), static_cast<int>(getpid()),
                             static_cast<unsigned long long>(sTmpSeq.fetch_add(1, std::memory_order_relaxed)));
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        if (err) *err = strfmt("open %s: %s", tmp.c_str(), std::strerror(errno));
        return false;
    }
    bool ok = writeAll(fd, data.data(), data.size());
    ok = (fchmod(fd, mode) == 0) && ok;
    close(fd);
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        if (err) *err = strfmt("write %s: %s", path.c_str(), std::strerror(errno));
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool copyFileAtomic(const std::string& src, const std::string& dst, unsigned mode, std::string* err) {
    std::string data;
    if (!readFile(src, data, 512u << 20)) {
        if (err) *err = strfmt("read %s: %s", src.c_str(), std::strerror(errno));
        return false;
    }
    std::string existing;
    if (readFile(dst, existing, 512u << 20) && existing == data) {
        chmod(dst.c_str(), mode);
        return true;
    }
    return writeFileAtomic(dst, data, mode, err);
}

bool mkdirs(const std::string& path, unsigned mode) {
    if (path.empty()) return false;
    if (isDir(path)) return true;
    std::string cur;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty() && !isDir(cur)) {
                if (mkdir(cur.c_str(), mode) != 0 && errno != EEXIST) return false;
            }
        }
        if (i < path.size()) cur += path[i];
    }
    return isDir(path);
}

bool fileExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool isDir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isFile(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

double fileMtime(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return -1.0;
    return static_cast<double>(st.st_mtim.tv_sec) + static_cast<double>(st.st_mtim.tv_nsec) * 1e-9;
}

std::vector<std::string> listDir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = opendir(path.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        out.emplace_back(e->d_name);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string realPath(const std::string& path) {
    char buf[PATH_MAX];
    if (realpath(path.c_str(), buf)) return buf;
    return path;
}

std::string dirName(const std::string& path) {
    size_t p = path.find_last_of('/');
    if (p == std::string::npos) return std::string();
    if (p == 0) return "/";
    return path.substr(0, p);
}

std::string baseName(const std::string& path) {
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/') return a + (b.front() == '/' ? b.substr(1) : b);
    return a + (b.front() == '/' ? b : "/" + b);
}

std::string homeDir() {
    const char* h = getenv("HOME");
    if (h && h[0]) return h;
    if (passwd* pw = getpwuid(getuid())) return pw->pw_dir;
    return "/home/steamos";
}

double monoMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

double wallSec() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::strchr(" \t\r\n", s[a])) ++a;
    while (b > a && std::strchr(" \t\r\n", s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string toLower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string strfmt(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return std::string();
    if (static_cast<size_t>(n) < sizeof(buf)) return std::string(buf, static_cast<size_t>(n));
    std::string out(static_cast<size_t>(n) + 1, '\0');
    va_start(ap, fmt);
    std::vsnprintf(&out[0], out.size(), fmt, ap);
    va_end(ap);
    out.resize(static_cast<size_t>(n));
    return out;
}

bool parseInt(const std::string& s, long& out) {
    std::string t = trim(s);
    if (t.empty()) return false;
    char* stop = nullptr;
    errno = 0;
    long v = std::strtol(t.c_str(), &stop, 10);
    if (errno != 0 || !stop || *stop) return false;
    out = v;
    return true;
}

bool parseDouble(const std::string& s, double& out) {
    std::string t = trim(s);
    if (t.empty()) return false;
    char* stop = nullptr;
    double v = std::strtod(t.c_str(), &stop);
    if (!stop || *stop) return false;
    out = v;
    return true;
}

}  // namespace sfhud
