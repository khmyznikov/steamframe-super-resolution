#include "bugreport.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/compositor_lease.h"
#include "core/gaze_filter.h"
#include "json.h"
#include "util.h"

extern char** environ;

namespace sfhud {

namespace {

constexpr uint64_t kSteamId64Base = 76561197960265728ULL;

bool isTechnicalAllowlistWord(const std::string& lower) {
    static const char* const kAllow[] = {
        "steam", "steamos", "valve", "frame", "deck", "deckard", "holo", "vr", "openxr", "openvr",
        "vulkan", "turnip", "adreno", "mesa", "zink", "proton", "wine", "dxvk", "lepton", "android",
        "linux", "default", "player", "user", "users", "admin", "root", "local", "crisp", "calm",
        "sgsr", "sgsr1", "sgsr2", "fgpu", "passthru", "main", "test", "true", "false", "null",
        "none", "auto", "high", "low", "med", "medium", "balanced", "quality", "performance",
        "game", "games", "theater", "flat", "active", "ready", "error", "info", "debug", "release",
        "system", "service", "compositor", "vrcompositor", "vrserver", "gamescope", "eyetracking",
    };
    for (const char* w : kAllow) {
        if (lower == w) return true;
    }
    return false;
}

bool isWordChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_';
}

bool isHexChar(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return std::isxdigit(u) != 0;
}

bool iequalsSlice(const std::string& s, size_t pos, const char* lit, size_t litLen) {
    if (pos + litLen > s.size()) return false;
    for (size_t i = 0; i < litLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[pos + i])) !=
            std::tolower(static_cast<unsigned char>(lit[i]))) {
            return false;
        }
    }
    return true;
}

bool hasAppIdPrefixBefore(const std::string& s, size_t pos) {
    static const char* const kPrefixes[] = {
        "steam.app.", "appid ", "appid=", "appid\":", "appid\"\t\"",
        "live_", "telemetry_", "vrvrs_", "appmanifest_", "steamlaunch-", "steam-app", "/flat/",
    };
    for (const char* p : kPrefixes) {
        size_t len = std::strlen(p);
        if (pos >= len && iequalsSlice(s, pos - len, p, len)) return true;
    }
    return false;
}

bool isSystemdUnitSuffix(const std::string& tldLower) {
    return tldLower == "service" || tldLower == "scope" || tldLower == "socket" ||
           tldLower == "slice" || tldLower == "target" || tldLower == "mount" ||
           tldLower == "timer" || tldLower == "path" || tldLower == "automount" ||
           tldLower == "device" || tldLower == "swap";
}

// Parse VDF quoted tokens for loginusers.vdf / localconfig.vdf without loading full DOMs.
struct SimpleVdfTok {
    std::string val;
    bool brace = false;
};

std::vector<SimpleVdfTok> tokenizeVdfSimple(const std::string& text) {
    std::vector<SimpleVdfTok> out;
    size_t i = 0, n = text.size();
    while (i < n) {
        char c = text[i];
        if (c == '/' && i + 1 < n && text[i + 1] == '/') {
            while (i < n && text[i] != '\n') ++i;
            continue;
        }
        if (c == '"') {
            ++i;
            std::string v;
            while (i < n && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < n) {
                    char e = text[i + 1];
                    v.push_back(e == 'n' ? '\n' : (e == 't' ? '\t' : e));
                    i += 2;
                    continue;
                }
                v.push_back(text[i++]);
            }
            if (i < n && text[i] == '"') ++i;
            out.push_back(SimpleVdfTok{std::move(v), false});
        } else if (c == '{' || c == '}') {
            out.push_back(SimpleVdfTok{std::string(1, c), true});
            ++i;
        } else {
            ++i;
        }
    }
    return out;
}

bool isAllDigits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

// --- CRC-32 & Optional dlopen("libz.so.1") Raw DEFLATE/INFLATE ---

uint32_t crc32Compute(const uint8_t* data, size_t len) {
    static uint32_t table[256] = {};
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

struct SfZStream {
    const uint8_t* next_in;
    unsigned int avail_in;
    unsigned long total_in;
    uint8_t* next_out;
    unsigned int avail_out;
    unsigned long total_out;
    const char* msg;
    void* state;
    void* zalloc;
    void* zfree;
    void* opaque;
    int data_type;
    unsigned long adler;
    unsigned long reserved;
};

struct ZlibDyn {
    void* handle = nullptr;
    const char* (*zlibVersionFn)() = nullptr;
    int (*deflateInit2Fn)(SfZStream*, int, int, int, int, int, const char*, int) = nullptr;
    int (*deflateFn)(SfZStream*, int) = nullptr;
    int (*deflateEndFn)(SfZStream*) = nullptr;
    int (*inflateInit2Fn)(SfZStream*, int, const char*, int) = nullptr;
    int (*inflateFn)(SfZStream*, int) = nullptr;
    int (*inflateEndFn)(SfZStream*) = nullptr;
    bool available = false;

    static const ZlibDyn& instance() {
        static ZlibDyn z = []() {
            ZlibDyn d;
            d.handle = ::dlopen("libz.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (!d.handle) d.handle = ::dlopen("libz.so", RTLD_LAZY | RTLD_LOCAL);
            if (!d.handle) return d;
            d.zlibVersionFn = reinterpret_cast<const char* (*)()>(::dlsym(d.handle, "zlibVersion"));
            d.deflateInit2Fn = reinterpret_cast<int (*)(SfZStream*, int, int, int, int, int, const char*, int)>(
                ::dlsym(d.handle, "deflateInit2_"));
            d.deflateFn = reinterpret_cast<int (*)(SfZStream*, int)>(::dlsym(d.handle, "deflate"));
            d.deflateEndFn = reinterpret_cast<int (*)(SfZStream*)>(::dlsym(d.handle, "deflateEnd"));
            d.inflateInit2Fn = reinterpret_cast<int (*)(SfZStream*, int, const char*, int)>(
                ::dlsym(d.handle, "inflateInit2_"));
            d.inflateFn = reinterpret_cast<int (*)(SfZStream*, int)>(::dlsym(d.handle, "inflate"));
            d.inflateEndFn = reinterpret_cast<int (*)(SfZStream*)>(::dlsym(d.handle, "inflateEnd"));
            d.available = d.zlibVersionFn && d.deflateInit2Fn && d.deflateFn && d.deflateEndFn &&
                          d.inflateInit2Fn && d.inflateFn && d.inflateEndFn;
            return d;
        }();
        return z;
    }
};

bool tryRawDeflate(const std::string& raw, std::string& compressed) {
    compressed.clear();
    if (raw.size() < 64) return false;
    const ZlibDyn& z = ZlibDyn::instance();
    if (!z.available) return false;
    const char* ver = z.zlibVersionFn();
    if (!ver || !ver[0]) return false;

    SfZStream zs{};
    if (z.deflateInit2Fn(&zs, 6 /*Z_DEFAULT_COMPRESSION*/, 8 /*Z_DEFLATED*/, -15 /*raw*/,
                         8 /*memLevel*/, 0 /*Z_DEFAULT_STRATEGY*/, ver,
                         static_cast<int>(sizeof(SfZStream))) != 0) {
        return false;
    }
    compressed.resize(raw.size() + (raw.size() >> 3) + 64);
    zs.next_in = reinterpret_cast<const uint8_t*>(raw.data());
    zs.avail_in = static_cast<unsigned int>(raw.size());
    zs.next_out = reinterpret_cast<uint8_t*>(&compressed[0]);
    zs.avail_out = static_cast<unsigned int>(compressed.size());
    int rc = z.deflateFn(&zs, 4 /*Z_FINISH*/);
    size_t produced = zs.total_out;
    z.deflateEndFn(&zs);
    if (rc != 1 /*Z_STREAM_END*/ || produced >= raw.size()) {
        compressed.clear();
        return false;
    }
    compressed.resize(produced);
    return true;
}

bool tryRawInflate(const uint8_t* src, size_t srcLen, size_t expectedOutLen, std::string& out) {
    out.clear();
    const ZlibDyn& z = ZlibDyn::instance();
    if (!z.available) return false;
    const char* ver = z.zlibVersionFn();
    if (!ver || !ver[0]) return false;

    SfZStream zs{};
    if (z.inflateInit2Fn(&zs, -15 /*raw*/, ver, static_cast<int>(sizeof(SfZStream))) != 0) {
        return false;
    }
    out.resize(expectedOutLen);
    zs.next_in = src;
    zs.avail_in = static_cast<unsigned int>(srcLen);
    zs.next_out = expectedOutLen ? reinterpret_cast<uint8_t*>(&out[0]) : nullptr;
    zs.avail_out = static_cast<unsigned int>(expectedOutLen);
    int rc = z.inflateFn(&zs, 4 /*Z_FINISH*/);
    size_t produced = zs.total_out;
    z.inflateEndFn(&zs);
    return (rc == 1 /*Z_STREAM_END*/ && produced == expectedOutLen);
}

void putLe16(std::string& buf, uint16_t v) {
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
}

void putLe32(std::string& buf, uint32_t v) {
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<char>((v >> 24) & 0xFFu));
}

uint16_t getLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t getLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void epochToDosDateTime(uint64_t epochSec, uint16_t& dosTime, uint16_t& dosDate) {
    std::time_t t = epochSec ? static_cast<std::time_t>(epochSec) : std::time(nullptr);
    struct tm lt{};
    localtime_r(&t, &lt);
    int year = std::max(1980, lt.tm_year + 1900);
    dosTime = static_cast<uint16_t>(((lt.tm_hour & 0x1F) << 11) |
                                    ((lt.tm_min & 0x3F) << 5) |
                                    ((lt.tm_sec / 2) & 0x1F));
    dosDate = static_cast<uint16_t>((((year - 1980) & 0x7F) << 9) |
                                    (((lt.tm_mon + 1) & 0x0F) << 5) |
                                    (lt.tm_mday & 0x1F));
}

std::string formatFileTimestamp(uint64_t epochSec) {
    std::time_t t = epochSec ? static_cast<std::time_t>(epochSec) : std::time(nullptr);
    struct tm lt{};
    localtime_r(&t, &lt);
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &lt);
    return buf;
}

std::string formatIsoUtc(uint64_t epochSec) {
    std::time_t t = static_cast<std::time_t>(epochSec);
    struct tm ut{};
    gmtime_r(&t, &ut);
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &ut);
    return buf;
}

bool readFileTail(const std::string& path, std::string& out, size_t maxBytes) {
    out.clear();
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) {
        ::close(fd);
        return false;
    }
    const size_t total = static_cast<size_t>(st.st_size);
    size_t skip = 0;
    if (total > maxBytes) {
        skip = total - maxBytes;
        (void)::lseek(fd, static_cast<off_t>(skip), SEEK_SET);
    }
    std::string raw;
    raw.reserve(std::min(total, maxBytes) + 128);
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() >= maxBytes) break;
    }
    ::close(fd);
    if (skip > 0) {
        size_t nl = raw.find('\n');
        if (nl != std::string::npos && nl + 1 < raw.size() && nl < 512) {
            skip += (nl + 1);
            raw.erase(0, nl + 1);
        }
        out = strfmt("[... truncated %zu earlier bytes ...]\n", skip) + raw;
    } else {
        out = std::move(raw);
    }
    return true;
}

std::string resolveExecutableInPath(const std::string& bin) {
    if (bin.empty()) return "";
    if (bin.find('/') != std::string::npos) return bin;
    const char* pathEnv = ::getenv("PATH");
    std::string pathStr = (pathEnv && pathEnv[0]) ? pathEnv : "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
    for (const std::string& dir : split(pathStr, ':')) {
        if (dir.empty()) continue;
        std::string cand = joinPath(dir, bin);
        if (::access(cand.c_str(), X_OK) == 0) return cand;
    }
    return "";
}

// Bounded, shell-free, fork-safe subprocess runner with rolling-tail capture and SIGKILL timeout.
bool runSubprocessBounded(const std::vector<std::string>& argv, std::string& out,
                          int timeoutMs = 2500, size_t maxBytes = 512u << 10) {
    out.clear();
    if (argv.empty()) return false;
    const std::string exePath = resolveExecutableInPath(argv[0]);
    if (exePath.empty()) return false;

    // Prepare argv and envp BEFORE fork() so the child performs only async-signal-safe syscalls.
    std::vector<char*> cargs;
    cargs.reserve(argv.size() + 1);
    for (const std::string& a : argv) cargs.push_back(const_cast<char*>(a.c_str()));
    cargs.push_back(nullptr);

    std::vector<std::string> envStrings;
    bool hasXdg = false;
    if (environ) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            if (std::strncmp(*ep, "LC_ALL=", 7) == 0) continue;
            if (std::strncmp(*ep, "XDG_RUNTIME_DIR=", 16) == 0) hasXdg = true;
            envStrings.emplace_back(*ep);
        }
    }
    envStrings.emplace_back("LC_ALL=C");
    if (!hasXdg) {
        std::string runDir = strfmt("/run/user/%u", static_cast<unsigned>(::getuid()));
        struct stat rst{};
        if (::stat(runDir.c_str(), &rst) == 0 && S_ISDIR(rst.st_mode)) {
            envStrings.emplace_back("XDG_RUNTIME_DIR=" + runDir);
        }
    }
    std::vector<char*> cenv;
    cenv.reserve(envStrings.size() + 1);
    for (std::string& es : envStrings) cenv.push_back(&es[0]);
    cenv.push_back(nullptr);

    int pfd[2] = {-1, -1};
    if (::pipe(pfd) != 0) return false;
    (void)::fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pfd[0]);
        (void)::dup2(pfd[1], STDOUT_FILENO);
        (void)::dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] > STDERR_FILENO) ::close(pfd[1]);
        int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            (void)::dup2(devNull, STDIN_FILENO);
            if (devNull > STDERR_FILENO) ::close(devNull);
        }
        ::execve(exePath.c_str(), cargs.data(), cenv.data());
        _exit(127);
    }

    ::close(pfd[1]);
    (void)::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    const double startMs = monoMs();
    const size_t maxStreamBytes = 16u << 20;  // Guard total read volume while keeping newest maxBytes tail
    size_t totalRead = 0;
    size_t droppedHead = 0;
    bool timedOut = false;
    char buf[8192];
    for (;;) {
        double elapsed = monoMs() - startMs;
        int rem = timeoutMs - static_cast<int>(elapsed);
        if (rem <= 0) {
            timedOut = true;
            break;
        }
        struct pollfd p = {pfd[0], POLLIN | POLLHUP | POLLERR, 0};
        int pr = ::poll(&p, 1, std::min(rem, 100));
        if (pr > 0) {
            bool eof = false;
            for (;;) {
                ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    size_t chunk = static_cast<size_t>(n);
                    totalRead += chunk;
                    out.append(buf, chunk);
                    if (out.size() > maxBytes + (64u << 10)) {
                        size_t trimBy = out.size() - maxBytes;
                        droppedHead += trimBy;
                        out.erase(0, trimBy);
                    }
                    if (totalRead >= maxStreamBytes) break;
                } else if (n == 0) {
                    eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
            if (eof || totalRead >= maxStreamBytes) break;
        }
    }
    ::close(pfd[0]);
    if (timedOut || totalRead >= maxStreamBytes) {
        ::kill(pid, SIGKILL);
    }
    int st = 0;
    (void)::waitpid(pid, &st, 0);
    if (out.size() > maxBytes) {
        size_t trimBy = out.size() - maxBytes;
        droppedHead += trimBy;
        out.erase(0, trimBy);
    }
    if (droppedHead > 0) {
        size_t nl = out.find('\n');
        if (nl != std::string::npos && nl + 1 < out.size() && nl < 512) {
            droppedHead += (nl + 1);
            out.erase(0, nl + 1);
        }
        out = strfmt("[... truncated %zu earlier bytes ...]\n", droppedHead) + out;
    }
    if (timedOut) out += "\n[... command timed out ...]\n";
    return !timedOut && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

std::string readElfGnuBuildId(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    uint8_t hdr[4096] = {};
    ssize_t n = ::read(fd, hdr, sizeof(hdr));
    ::close(fd);
    if (n < 64) return "";
    if (hdr[0] != 0x7Fu || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') return "";
    if (hdr[4] != 2u || hdr[5] != 1u) return "";  // 64-bit little-endian ELF

    uint64_t phoff = 0;
    uint16_t phentsize = 0, phnum = 0;
    std::memcpy(&phoff, hdr + 32, 8);
    std::memcpy(&phentsize, hdr + 54, 2);
    std::memcpy(&phnum, hdr + 56, 2);
    if (phentsize < 56 || phoff >= static_cast<uint64_t>(n)) return "";

    for (uint16_t i = 0; i < phnum; ++i) {
        uint64_t off = phoff + static_cast<uint64_t>(i) * phentsize;
        if (off + 56 > static_cast<uint64_t>(n)) break;
        uint32_t ptype = 0;
        uint64_t p_offset = 0, p_filesz = 0;
        std::memcpy(&ptype, hdr + off, 4);
        std::memcpy(&p_offset, hdr + off + 8, 8);
        std::memcpy(&p_filesz, hdr + off + 32, 8);
        if (ptype != 4u /*PT_NOTE*/) continue;
        if (p_offset + p_filesz > static_cast<uint64_t>(n)) continue;
        size_t cur = static_cast<size_t>(p_offset);
        size_t end = static_cast<size_t>(p_offset + p_filesz);
        while (cur + 12 <= end) {
            uint32_t namesz = 0, descsz = 0, ntype = 0;
            std::memcpy(&namesz, hdr + cur, 4);
            std::memcpy(&descsz, hdr + cur + 4, 4);
            std::memcpy(&ntype, hdr + cur + 8, 4);
            cur += 12;
            size_t nameAligned = (static_cast<size_t>(namesz) + 3u) & ~size_t(3u);
            size_t descAligned = (static_cast<size_t>(descsz) + 3u) & ~size_t(3u);
            if (cur + nameAligned + descAligned > end) break;
            if (ntype == 3u /*NT_GNU_BUILD_ID*/ && namesz == 4u &&
                std::memcmp(hdr + cur, "GNU\0", 4) == 0 && descsz > 0 && descsz <= 32u) {
                const uint8_t* desc = hdr + cur + nameAligned;
                std::string hex;
                hex.reserve(descsz * 2);
                static const char kHex[] = "0123456789abcdef";
                for (uint32_t b = 0; b < descsz; ++b) {
                    hex.push_back(kHex[(desc[b] >> 4) & 0xFu]);
                    hex.push_back(kHex[desc[b] & 0xFu]);
                }
                return hex;
            }
            cur += nameAligned + descAligned;
        }
    }
    return "";
}

bool isSafeEnvKeyForReport(const std::string& key) {
    static const char* const kPrefixes[] = {
        "SF_VR_", "LEPTON_", "STEAM_LAUNCH_WRAPPER_", "STEAM_COMPAT_", "PROTON_", "WINE",
        "DXVK_", "VKD3D_", "VK_", "XR_", "OPENVR_", "OVR_", "MESA_", "TU_", "FD_", "GALLIUM_",
        "FEX_", "ENABLE_VULKAN_", "DISABLE_VULKAN_", "FDM_", "FOVE_", "RPO_", "GAMESCOPE_",
        "WAYLAND_", "XDG_SESSION_", "PRESSURE_VESSEL_",
    };
    for (const char* p : kPrefixes) {
        if (startsWith(key, p)) return true;
    }
    return key == "SteamAppId" || key == "SteamGameId" || key == "LD_PRELOAD";
}

std::string buildProcessSnapshotText(const PrivacyScrubber& scrubber, uint32_t appid, uint32_t pid,
                                     const std::string& procRoot) {
    std::string pdir = joinPath(procRoot, strfmt("%u", pid));
    if (!isDir(pdir)) return "";

    std::string out;
    out += strfmt("=== Process Snapshot: AppID=%u PID=%u ===\n", appid, pid);

    std::string comm;
    if (readFile(pdir + "/comm", comm, 256)) {
        out += "comm: " + trim(comm) + "\n";
    }

    std::string cmdRaw;
    if (readFile(pdir + "/cmdline", cmdRaw, 16u << 10)) {
        for (char& c : cmdRaw) {
            if (c == '\0') c = ' ';
        }
        out += "cmdline: " + trim(cmdRaw) + "\n";
    }

    std::string statusRaw;
    if (readFile(pdir + "/status", statusRaw, 32u << 10)) {
        out += "\n--- /proc/status (selected) ---\n";
        for (const std::string& line : split(statusRaw, '\n')) {
            if (startsWith(line, "State:") || startsWith(line, "Threads:") ||
                startsWith(line, "VmPeak:") || startsWith(line, "VmSize:") ||
                startsWith(line, "VmRSS:") || startsWith(line, "Cpus_allowed_list:")) {
                out += line + "\n";
            }
        }
    }

    std::string envRaw;
    if (readFile(pdir + "/environ", envRaw, 256u << 10)) {
        out += "\n--- Graphics / VR / SRL Environment (allowlisted) ---\n";
        size_t i = 0, n = envRaw.size();
        std::vector<std::string> envLines;
        while (i < n) {
            size_t z = envRaw.find('\0', i);
            if (z == std::string::npos) z = n;
            std::string entry = envRaw.substr(i, z - i);
            i = z + 1;
            size_t eq = entry.find('=');
            if (eq == std::string::npos) continue;
            std::string k = entry.substr(0, eq);
            if (isSafeEnvKeyForReport(k)) envLines.push_back(std::move(entry));
        }
        std::sort(envLines.begin(), envLines.end());
        for (const std::string& e : envLines) out += e + "\n";
    }

    std::string mapsRaw;
    if (readFile(pdir + "/maps", mapsRaw, 2u << 20)) {
        out += "\n--- Loaded Shared Libraries & Layers (/proc/maps unique paths) ---\n";
        std::vector<std::string> libs;
        for (const std::string& line : split(mapsRaw, '\n')) {
            size_t slash = line.find('/');
            if (slash == std::string::npos) continue;
            std::string path = trim(line.substr(slash));
            if (path.find(".so") != std::string::npos || path.find(".dll") != std::string::npos ||
                path.find(".exe") != std::string::npos || path.find("(deleted)") != std::string::npos) {
                libs.push_back(std::move(path));
            }
        }
        std::sort(libs.begin(), libs.end());
        libs.erase(std::unique(libs.begin(), libs.end()), libs.end());
        for (const std::string& l : libs) out += "  " + l + "\n";
    }

    std::string taskDir = pdir + "/task";
    if (isDir(taskDir)) {
        out += "\n--- Threads (TID comm CPU Cpus_allowed_list schedstat) ---\n";
        int count = 0;
        for (const std::string& tid : listDir(taskDir)) {
            if (!isAllDigits(tid)) continue;
            if (++count > 96) {
                out += "  [... remaining threads omitted ...]\n";
                break;
            }
            std::string tbase = joinPath(taskDir, tid);
            std::string tcomm, tstat, tstatus, tsched, cpusAllowed = "?";
            readFile(tbase + "/comm", tcomm, 128);
            readFile(tbase + "/stat", tstat, 1024);
            readFile(tbase + "/status", tstatus, 8192);
            readFile(tbase + "/schedstat", tsched, 256);
            for (const std::string& sl : split(tstatus, '\n')) {
                if (startsWith(sl, "Cpus_allowed_list:")) {
                    cpusAllowed = trim(sl.substr(std::strlen("Cpus_allowed_list:")));
                    break;
                }
            }
            std::string psr = "?";
            size_t rp = tstat.rfind(')');
            if (rp != std::string::npos && rp + 2 < tstat.size()) {
                std::vector<std::string> fields = split(trim(tstat.substr(rp + 2)), ' ');
                if (fields.size() > 36) psr = fields[36];
            }
            out += strfmt("  tid=%s comm=\"%s\" psr=%s cpus=%s schedstat=[%s]\n",
                          tid.c_str(), trim(tcomm).c_str(), psr.c_str(),
                          cpusAllowed.c_str(), trim(tsched).c_str());
        }
    }

    return scrubber.scrub(out);
}

void removeStagingTreeSafe(const std::string& dir) {
    const std::string bn = baseName(dir);
    if (dir.empty() || (bn != "bugreport_active" && !startsWith(bn, "bugreport_cli_")) || !isDir(dir)) return;
    for (const std::string& name : listDir(dir)) {
        std::string child = joinPath(dir, name);
        if (isDir(child)) {
            for (const std::string& sub : listDir(child)) {
                (void)::unlink(joinPath(child, sub).c_str());
            }
            (void)::rmdir(child.c_str());
        } else {
            (void)::unlink(child.c_str());
        }
    }
    (void)::rmdir(dir.c_str());
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// PrivacyScrubber

void PrivacyScrubber::addKnownSteamId64(uint64_t steamId64) {
    if (steamId64 < kSteamId64Base) return;
    std::string s = std::to_string(steamId64);
    if (std::find(steamIds64_.begin(), steamIds64_.end(), s) == steamIds64_.end()) {
        steamIds64_.push_back(std::move(s));
    }
    uint64_t acct = steamId64 - kSteamId64Base;
    if (acct > 0 && acct <= 0xFFFFFFFFULL) {
        addKnownAccountId(static_cast<uint32_t>(acct));
    }
}

void PrivacyScrubber::addKnownAccountId(uint32_t accountId) {
    if (accountId < 10000u) return;
    std::string s = std::to_string(accountId);
    if (std::find(accountIds_.begin(), accountIds_.end(), s) == accountIds_.end()) {
        accountIds_.push_back(std::move(s));
    }
    uint64_t id64 = kSteamId64Base + static_cast<uint64_t>(accountId);
    std::string s64 = std::to_string(id64);
    if (std::find(steamIds64_.begin(), steamIds64_.end(), s64) == steamIds64_.end()) {
        steamIds64_.push_back(std::move(s64));
    }
}

void PrivacyScrubber::addKnownSensitiveName(const std::string& name) {
    std::string trimmed = trim(name);
    if (trimmed.size() < 3) return;
    std::string lower = toLower(trimmed);
    if (isTechnicalAllowlistWord(lower) || isAllDigits(trimmed)) return;
    if (std::find(sensitiveNames_.begin(), sensitiveNames_.end(), trimmed) == sensitiveNames_.end()) {
        sensitiveNames_.push_back(std::move(trimmed));
        std::sort(sensitiveNames_.begin(), sensitiveNames_.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    }
}

void PrivacyScrubber::addSensitiveHomePath(const std::string& path) {
    std::string p = trim(path);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (p.empty() || p == "/" || p == "/home" || p == "/home/steamos" || p == "/root") return;
    if (std::find(homePaths_.begin(), homePaths_.end(), p) == homePaths_.end()) {
        homePaths_.push_back(std::move(p));
        std::sort(homePaths_.begin(), homePaths_.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    }
}

void PrivacyScrubber::addKnownHardwareId(const std::string& hwId) {
    std::string v = trim(hwId);
    if (v.size() < 6 || v == "SteamFrameVirtual" || isTechnicalAllowlistWord(toLower(v))) return;
    if (std::find(hardwareIds_.begin(), hardwareIds_.end(), v) == hardwareIds_.end()) {
        hardwareIds_.push_back(std::move(v));
        std::sort(hardwareIds_.begin(), hardwareIds_.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    }
}

PrivacyScrubber PrivacyScrubber::fromSteamEnvironment(const HudPaths& paths) {
    PrivacyScrubber sc;
    sc.addSensitiveHomePath(homeDir());
    if (struct passwd* pw = ::getpwuid(::getuid())) {
        if (pw->pw_dir && pw->pw_dir[0]) sc.addSensitiveHomePath(pw->pw_dir);
        if (pw->pw_name && pw->pw_name[0] && std::strcmp(pw->pw_name, "steamos") != 0 &&
            std::strcmp(pw->pw_name, "root") != 0) {
            sc.addKnownSensitiveName(pw->pw_name);
        }
    }
    char hostBuf[256] = {};
    if (::gethostname(hostBuf, sizeof(hostBuf) - 1) == 0 && hostBuf[0] != '\0') {
        std::string hl = toLower(trim(hostBuf));
        if (hl != "frame" && hl != "steamframe" && hl != "steamos" && hl != "steamdeck" && hl != "localhost") {
            sc.addKnownSensitiveName(trim(hostBuf));
        }
    }

    // 1. Discover AccountIDs from <steamRoot>/userdata/<account_id>
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (isDir(userdataDir)) {
        for (const std::string& entry : listDir(userdataDir)) {
            if (!isAllDigits(entry) || entry.size() > 12) continue;
            unsigned long long v = std::strtoull(entry.c_str(), nullptr, 10);
            if (v > 0 && v <= 0xFFFFFFFFULL) {
                sc.addKnownAccountId(static_cast<uint32_t>(v));
            }
        }
    }

    // 2. Discover SteamID64, AccountName, PersonaName from <steamRoot>/config/loginusers.vdf (in memory only!)
    std::string loginVdf;
    if (readFile(joinPath(paths.steamRoot, "config/loginusers.vdf"), loginVdf, 512u << 10)) {
        std::vector<SimpleVdfTok> toks = tokenizeVdfSimple(loginVdf);
        for (size_t i = 0; i < toks.size(); ++i) {
            if (toks[i].brace) continue;
            const std::string& t = toks[i].val;
            if (t.size() == 17 && startsWith(t, "7656119") && isAllDigits(t)) {
                uint64_t id64 = std::strtoull(t.c_str(), nullptr, 10);
                sc.addKnownSteamId64(id64);
            } else if (i + 1 < toks.size() && !toks[i + 1].brace) {
                std::string kl = toLower(t);
                if (kl == "accountname" || kl == "personaname") {
                    sc.addKnownSensitiveName(toks[i + 1].val);
                    ++i;
                }
            }
        }
    }

    // 3. Discover systemd /etc/machine-id & any *Serial* values in steamvr.vrsettings (in memory only!)
    std::string mid;
    if (readFile("/etc/machine-id", mid, 128)) {
        sc.addKnownHardwareId(trim(mid));
    }
    for (const std::string& cand : paths.steamvrSettingsCandidates()) {
        std::string vrSet;
        if (!readFile(cand, vrSet, 256u << 10)) continue;
        std::vector<SimpleVdfTok> toks = tokenizeVdfSimple(vrSet);
        for (size_t i = 0; i + 1 < toks.size(); ++i) {
            if (toks[i].brace || toks[i + 1].brace) continue;
            if (toLower(toks[i].val).find("serial") != std::string::npos) {
                sc.addKnownHardwareId(toks[i + 1].val);
            }
        }
    }
    return sc;
}

std::string PrivacyScrubber::scrub(const std::string& input, ScrubStats* stats) const {
    ScrubStats local{};
    std::string s = input;

    // Pass 1: Known non-default home paths & generic /home/<custom_user> or /Users/<custom_user>
    for (const std::string& hp : homePaths_) {
        size_t pos = 0;
        while ((pos = s.find(hp, pos)) != std::string::npos) {
            size_t after = pos + hp.size();
            if (after == s.size() || s[after] == '/' || s[after] == '"' || s[after] == '\'' ||
                std::isspace(static_cast<unsigned char>(s[after]))) {
                s.replace(pos, hp.size(), "/home/<USER>");
                pos += std::strlen("/home/<USER>");
                ++local.paths;
            } else {
                pos = after;
            }
        }
    }
    for (const char* rootPrefix : {"/home/", "/Users/"}) {
        const size_t pLen = std::strlen(rootPrefix);
        size_t pos = 0;
        while ((pos = s.find(rootPrefix, pos)) != std::string::npos) {
            if (pos > 0 && (std::isalnum(static_cast<unsigned char>(s[pos - 1])) || s[pos - 1] == '_')) {
                pos += pLen;
                continue;
            }
            size_t uStart = pos + pLen;
            size_t uEnd = uStart;
            while (uEnd < s.size() && (std::isalnum(static_cast<unsigned char>(s[uEnd])) ||
                                       s[uEnd] == '_' || s[uEnd] == '-' || s[uEnd] == '.')) {
                ++uEnd;
            }
            if (uEnd > uStart) {
                std::string uname = s.substr(uStart, uEnd - uStart);
                if (uname != "steamos" && uname != "<USER>") {
                    s.replace(uStart, uEnd - uStart, "<USER>");
                    pos = uStart + std::strlen("<USER>");
                    ++local.paths;
                    continue;
                }
            }
            pos = uEnd;
        }
    }

    // Pass 2: /userdata/<digits> -> /userdata/<STEAM_ACCOUNT_ID>
    {
        const std::string ud = "/userdata/";
        size_t pos = 0;
        while ((pos = s.find(ud, pos)) != std::string::npos) {
            size_t dStart = pos + ud.size();
            size_t dEnd = dStart;
            while (dEnd < s.size() && std::isdigit(static_cast<unsigned char>(s[dEnd]))) ++dEnd;
            if (dEnd > dStart) {
                s.replace(dStart, dEnd - dStart, "<STEAM_ACCOUNT_ID>");
                pos = dStart + std::strlen("<STEAM_ACCOUNT_ID>");
                ++local.steamIds;
            } else {
                pos = dStart;
            }
        }
    }

    // Pass 3A: Bearer / Basic auth headers & NetworkManager Wi-Fi SSID phrases BEFORE generic key-value scrubbing
    for (const char* authScheme : {"Bearer ", "Basic "}) {
        const size_t aLen = std::strlen(authScheme);
        size_t pos = 0;
        while ((pos = s.find(authScheme, pos)) != std::string::npos) {
            bool leftOk = (pos == 0) || !isWordChar(s[pos - 1]);
            size_t tStart = pos + aLen;
            size_t tEnd = tStart;
            while (tEnd < s.size() && !std::isspace(static_cast<unsigned char>(s[tEnd])) &&
                   s[tEnd] != '"' && s[tEnd] != '\'') {
                ++tEnd;
            }
            if (leftOk && tEnd > tStart && s.substr(tStart, tEnd - tStart) != "<REDACTED_SECRET>") {
                s.replace(tStart, tEnd - tStart, "<REDACTED_SECRET>");
                pos = tStart + std::strlen("<REDACTED_SECRET>");
                ++local.secrets;
            } else {
                pos = tEnd > pos ? tEnd : (pos + aLen);
            }
        }
    }
    for (const char* nmPat : {"connection '", "'ssid' value '"}) {
        const size_t pLen = std::strlen(nmPat);
        size_t pos = 0;
        while (pos + pLen < s.size()) {
            size_t found = std::string::npos;
            for (size_t scan = pos; scan + pLen < s.size(); ++scan) {
                if (iequalsSlice(s, scan, nmPat, pLen)) {
                    found = scan;
                    break;
                }
            }
            if (found == std::string::npos) break;
            size_t vStart = found + pLen;
            size_t vEnd = vStart;
            while (vEnd < s.size() && s[vEnd] != '\'' && s[vEnd] != '\n') ++vEnd;
            if (vEnd > vStart && vEnd < s.size() && s[vEnd] == '\'') {
                if (s.substr(vStart, vEnd - vStart) != "<REDACTED_SSID>") {
                    s.replace(vStart, vEnd - vStart, "<REDACTED_SSID>");
                    ++local.secrets;
                }
                pos = vStart + std::strlen("<REDACTED_SSID>") + 1;
            } else {
                pos = found + pLen;
            }
        }
    }

    // Pass 3B: Sensitive key-value pairs in VDF / JSON / INI / log lines
    {
        static const char* const kSensitiveKeys[] = {
            "PersonaName", "AccountName", "FriendName", "strSteamID", "SteamID", "AccountID",
            "HMDSerialNumber", "SerialNumber", "serial_number", "HMDSerial", "DeviceSerial",
            "TrackedDeviceSerial", "Machine ID", "machine_id",
            "Authorization", "access_token", "refresh_token", "steamLoginSecure", "sessionid",
            "webapi_key", "api_key", "apikey", "shared_secret", "identity_secret", "client_secret",
            "auth_ticket", "password", "passwd", "BSSID", "SSID",
        };
        auto isMultiWordLineKey = [](const char* k) {
            return std::strcmp(k, "Authorization") == 0 || std::strcmp(k, "password") == 0 ||
                   std::strcmp(k, "passwd") == 0 || std::strcmp(k, "PersonaName") == 0 ||
                   std::strcmp(k, "AccountName") == 0 || std::strcmp(k, "FriendName") == 0 ||
                   std::strcmp(k, "SSID") == 0;
        };
        for (const char* key : kSensitiveKeys) {
            const size_t kLen = std::strlen(key);
            const bool lineSpanKey = isMultiWordLineKey(key);
            size_t pos = 0;
            while (pos + kLen <= s.size()) {
                size_t found = std::string::npos;
                for (size_t scan = pos; scan + kLen <= s.size(); ++scan) {
                    if (iequalsSlice(s, scan, key, kLen)) {
                        bool leftOk = (scan == 0) || !isWordChar(s[scan - 1]);
                        bool rightOk = (scan + kLen == s.size()) || !isWordChar(s[scan + kLen]);
                        if (leftOk && rightOk) {
                            found = scan;
                            break;
                        }
                    }
                }
                if (found == std::string::npos) break;
                size_t cur = found + kLen;
                bool keyQuoted = (found > 0 && s[found - 1] == '"' && cur < s.size() && s[cur] == '"');
                if (keyQuoted) ++cur;
                while (cur < s.size() && (s[cur] == ' ' || s[cur] == '\t')) ++cur;
                char sepChar = '\0';
                bool hadSep = false;
                if (cur < s.size() && (s[cur] == ':' || s[cur] == '=')) {
                    hadSep = true;
                    sepChar = s[cur];
                    ++cur;
                    while (cur < s.size() && (s[cur] == ' ' || s[cur] == '\t')) ++cur;
                }
                if (!keyQuoted && !hadSep) {
                    pos = found + kLen;
                    continue;
                }
                if (cur < s.size() && (s[cur] == '"' || s[cur] == '\'')) {
                    const char q = s[cur];
                    size_t vStart = cur + 1;
                    size_t vEnd = vStart;
                    while (vEnd < s.size() && s[vEnd] != q && s[vEnd] != '\n') {
                        if (s[vEnd] == '\\' && vEnd + 1 < s.size()) vEnd += 2;
                        else ++vEnd;
                    }
                    if (vEnd < s.size() && s[vEnd] == q) {
                        std::string existing = s.substr(vStart, vEnd - vStart);
                        if (!startsWith(existing, "<") || !endsWith(existing, ">")) {
                            s.replace(vStart, vEnd - vStart, "<REDACTED>");
                            ++local.secrets;
                        }
                        pos = vStart + std::strlen("<REDACTED>") + 1;
                        continue;
                    }
                } else if (hadSep && cur < s.size() && s[cur] != '\n' && s[cur] != '\r' &&
                           s[cur] != '{' && s[cur] != '[') {
                    size_t vStart = cur;
                    size_t vEnd = vStart;
                    const bool spanToEol = lineSpanKey && !keyQuoted && sepChar == ':';
                    while (vEnd < s.size() && s[vEnd] != '\n' && s[vEnd] != '\r' &&
                           s[vEnd] != ',' && s[vEnd] != '}' && s[vEnd] != ']' && s[vEnd] != ';') {
                        if (!spanToEol && (s[vEnd] == ' ' || s[vEnd] == '\t' || s[vEnd] == ')')) break;
                        // On multi-field log lines (`AccountName: john smith PersonaName=...`), stop before the next key=
                        if (spanToEol && (s[vEnd] == ' ' || s[vEnd] == '\t')) {
                            size_t nw = vEnd;
                            while (nw < s.size() && (s[nw] == ' ' || s[nw] == '\t')) ++nw;
                            size_t ke = nw;
                            while (ke < s.size() && isWordChar(s[ke])) ++ke;
                            if (ke > nw && ke < s.size() && (s[ke] == '=' || s[ke] == ':')) break;
                        }
                        ++vEnd;
                    }
                    while (spanToEol && vEnd > vStart &&
                           (s[vEnd - 1] == ' ' || s[vEnd - 1] == '\t')) {
                        --vEnd;
                    }
                    if (vEnd > vStart) {
                        std::string existing = s.substr(vStart, vEnd - vStart);
                        if (existing != "null" && existing != "true" && existing != "false" &&
                            (!startsWith(existing, "<") || !endsWith(existing, ">"))) {
                            const char* rep = keyQuoted ? "\"<REDACTED>\"" : "<REDACTED>";
                            s.replace(vStart, vEnd - vStart, rep);
                            ++local.secrets;
                            pos = vStart + std::strlen(rep);
                            continue;
                        }
                    }
                }
                pos = found + kLen;
            }
        }
    }

    // Pass 4: Known SteamID64s, generic 17-digit 7656119xxxxxxxxxx, Steam3 [U:x:y], STEAM_x:y:z, and known AccountIDs
    for (const std::string& id64 : steamIds64_) {
        size_t pos = 0;
        while ((pos = s.find(id64, pos)) != std::string::npos) {
            bool leftDigit = pos > 0 && std::isdigit(static_cast<unsigned char>(s[pos - 1]));
            bool rightDigit = pos + id64.size() < s.size() &&
                              std::isdigit(static_cast<unsigned char>(s[pos + id64.size()]));
            if (!leftDigit && !rightDigit) {
                s.replace(pos, id64.size(), "<STEAM_ID64>");
                pos += std::strlen("<STEAM_ID64>");
                ++local.steamIds;
            } else {
                pos += id64.size();
            }
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("7656119", pos)) != std::string::npos) {
            bool leftDigit = pos > 0 && std::isdigit(static_cast<unsigned char>(s[pos - 1]));
            if (!leftDigit && pos + 17 <= s.size()) {
                bool allD = true;
                for (size_t k = 0; k < 17; ++k) {
                    if (!std::isdigit(static_cast<unsigned char>(s[pos + k]))) {
                        allD = false;
                        break;
                    }
                }
                bool rightDigit = pos + 17 < s.size() && std::isdigit(static_cast<unsigned char>(s[pos + 17]));
                if (allD && !rightDigit) {
                    s.replace(pos, 17, "<STEAM_ID64>");
                    pos += std::strlen("<STEAM_ID64>");
                    ++local.steamIds;
                    continue;
                }
            }
            pos += 7;
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("[U:", pos)) != std::string::npos) {
            size_t cur = pos + 3;
            size_t d1 = cur;
            while (cur < s.size() && std::isdigit(static_cast<unsigned char>(s[cur]))) ++cur;
            if (cur > d1 && cur < s.size() && s[cur] == ':') {
                ++cur;
                size_t d2 = cur;
                while (cur < s.size() && std::isdigit(static_cast<unsigned char>(s[cur]))) ++cur;
                if (cur > d2 && cur < s.size() && s[cur] == ']') {
                    s.replace(pos, (cur + 1) - pos, "[U:1:<STEAM_ACCOUNT_ID>]");
                    pos += std::strlen("[U:1:<STEAM_ACCOUNT_ID>]");
                    ++local.steamIds;
                    continue;
                }
            }
            pos += 3;
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("STEAM_", pos)) != std::string::npos) {
            size_t cur = pos + 6;
            if (cur + 4 < s.size() && std::isdigit(static_cast<unsigned char>(s[cur])) &&
                s[cur + 1] == ':' && (s[cur + 2] == '0' || s[cur + 2] == '1') && s[cur + 3] == ':') {
                size_t dStart = cur + 4;
                size_t dEnd = dStart;
                while (dEnd < s.size() && std::isdigit(static_cast<unsigned char>(s[dEnd]))) ++dEnd;
                if (dEnd > dStart) {
                    s.replace(pos, dEnd - pos, "STEAM_X:X:<STEAM_ID>");
                    pos += std::strlen("STEAM_X:X:<STEAM_ID>");
                    ++local.steamIds;
                    continue;
                }
            }
            pos += 6;
        }
    }
    for (const std::string& acct : accountIds_) {
        size_t pos = 0;
        while ((pos = s.find(acct, pos)) != std::string::npos) {
            bool leftDigit = pos > 0 && std::isdigit(static_cast<unsigned char>(s[pos - 1]));
            bool rightDigit = pos + acct.size() < s.size() &&
                              std::isdigit(static_cast<unsigned char>(s[pos + acct.size()]));
            bool decimalDot = (pos > 0 && s[pos - 1] == '.' && pos >= 2 &&
                               std::isdigit(static_cast<unsigned char>(s[pos - 2]))) ||
                              (pos + acct.size() < s.size() && s[pos + acct.size()] == '.');
            if (!leftDigit && !rightDigit && !decimalDot && !hasAppIdPrefixBefore(s, pos)) {
                s.replace(pos, acct.size(), "<STEAM_ACCOUNT_ID>");
                pos += std::strlen("<STEAM_ACCOUNT_ID>");
                ++local.steamIds;
            } else {
                pos += acct.size();
            }
        }
    }

    // Pass 5: Known AccountName / PersonaName / custom hostname values (treating '_' as a separator!)
    for (const std::string& nm : sensitiveNames_) {
        const size_t nLen = nm.size();
        size_t pos = 0;
        while (pos + nLen <= s.size()) {
            size_t found = std::string::npos;
            for (size_t scan = pos; scan + nLen <= s.size(); ++scan) {
                if (iequalsSlice(s, scan, nm.c_str(), nLen)) {
                    bool leftOk = (scan == 0) || !std::isalnum(static_cast<unsigned char>(s[scan - 1]));
                    bool rightOk = (scan + nLen == s.size()) || !std::isalnum(static_cast<unsigned char>(s[scan + nLen]));
                    if (leftOk && rightOk) {
                        found = scan;
                        break;
                    }
                }
            }
            if (found == std::string::npos) break;
            s.replace(found, nLen, "<STEAM_USER>");
            pos = found + std::strlen("<STEAM_USER>");
            ++local.userNames;
        }
    }

    // Pass 6: Known hardware IDs (/etc/machine-id, HMDSerialNumber), Valve/Deckard serials (LHR-*, FPR*), Bearer & URL secrets
    for (const std::string& hid : hardwareIds_) {
        size_t pos = 0;
        while ((pos = s.find(hid, pos)) != std::string::npos) {
            bool leftOk = (pos == 0) || !isWordChar(s[pos - 1]);
            bool rightOk = (pos + hid.size() == s.size()) || !isWordChar(s[pos + hid.size()]);
            if (leftOk && rightOk) {
                s.replace(pos, hid.size(), "<REDACTED_SERIAL>");
                pos += std::strlen("<REDACTED_SERIAL>");
                ++local.serials;
            } else {
                pos += hid.size();
            }
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("LHR-", pos)) != std::string::npos) {
            size_t hStart = pos + 4;
            size_t hEnd = hStart;
            while (hEnd < s.size() && isHexChar(s[hEnd])) ++hEnd;
            if (hEnd - hStart >= 6 && hEnd - hStart <= 12) {
                s.replace(pos, hEnd - pos, "LHR-<REDACTED>");
                pos += std::strlen("LHR-<REDACTED>");
                ++local.serials;
            } else {
                pos += 4;
            }
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("FPR", pos)) != std::string::npos) {
            bool leftOk = (pos == 0) || !isWordChar(s[pos - 1]);
            size_t hStart = pos + 3;
            size_t hEnd = hStart;
            bool hasDigit = false;
            while (hEnd < s.size() && std::isalnum(static_cast<unsigned char>(s[hEnd]))) {
                if (std::isdigit(static_cast<unsigned char>(s[hEnd]))) hasDigit = true;
                ++hEnd;
            }
            bool rightOk = (hEnd == s.size()) || !isWordChar(s[hEnd]);
            if (leftOk && rightOk && hasDigit && (hEnd - hStart) >= 7 && (hEnd - hStart) <= 16) {
                s.replace(pos, hEnd - pos, "FPR-<REDACTED>");
                pos += std::strlen("FPR-<REDACTED>");
                ++local.serials;
            } else {
                pos += 3;
            }
        }
    }
    {
        size_t pos = 0;
        while ((pos = s.find("Bearer ", pos)) != std::string::npos) {
            size_t tStart = pos + 7;
            size_t tEnd = tStart;
            while (tEnd < s.size() && !std::isspace(static_cast<unsigned char>(s[tEnd])) &&
                   s[tEnd] != '"' && s[tEnd] != '\'') {
                ++tEnd;
            }
            if (tEnd > tStart && s.substr(tStart, tEnd - tStart) != "<REDACTED_SECRET>") {
                s.replace(tStart, tEnd - tStart, "<REDACTED_SECRET>");
                pos = tStart + std::strlen("<REDACTED_SECRET>");
                ++local.secrets;
            } else {
                pos = tEnd;
            }
        }
    }
    {
        static const char* const kUrlParams[] = {
            "access_token=", "refresh_token=", "sessionid=", "steamLoginSecure=",
            "ticket=", "auth=", "apikey=", "api_key=", "token=", "key=", "sig=",
        };
        for (const char* param : kUrlParams) {
            const size_t pLen = std::strlen(param);
            size_t pos = 0;
            while (pos + pLen < s.size()) {
                size_t found = std::string::npos;
                for (size_t scan = pos; scan + pLen < s.size(); ++scan) {
                    if ((scan > 0 && (s[scan - 1] == '?' || s[scan - 1] == '&')) &&
                        iequalsSlice(s, scan, param, pLen)) {
                        found = scan;
                        break;
                    }
                }
                if (found == std::string::npos) break;
                size_t vStart = found + pLen;
                size_t vEnd = vStart;
                while (vEnd < s.size() && s[vEnd] != '&' && s[vEnd] != '"' && s[vEnd] != '\'' &&
                       !std::isspace(static_cast<unsigned char>(s[vEnd]))) {
                    ++vEnd;
                }
                if (vEnd > vStart && s.substr(vStart, vEnd - vStart) != "<REDACTED_SECRET>") {
                    s.replace(vStart, vEnd - vStart, "<REDACTED_SECRET>");
                    pos = vStart + std::strlen("<REDACTED_SECRET>");
                    ++local.secrets;
                } else {
                    pos = vEnd;
                }
            }
        }
    }

    // Pass 7: Email addresses (preserving systemd @instance.service unit names!)
    {
        size_t at = 0;
        while ((at = s.find('@', at)) != std::string::npos) {
            size_t l = at;
            while (l > 0 && (std::isalnum(static_cast<unsigned char>(s[l - 1])) ||
                             s[l - 1] == '.' || s[l - 1] == '_' || s[l - 1] == '%' ||
                             s[l - 1] == '+' || s[l - 1] == '-')) {
                --l;
            }
            size_t r = at + 1;
            size_t lastDot = std::string::npos;
            while (r < s.size() && (std::isalnum(static_cast<unsigned char>(s[r])) ||
                                    s[r] == '.' || s[r] == '-')) {
                if (s[r] == '.') lastDot = r;
                ++r;
            }
            bool validEmail = (at > l) && (lastDot != std::string::npos) &&
                              (lastDot > at + 1) && (r > lastDot + 2) && (r - lastDot - 1 <= 12);
            if (validEmail) {
                std::string tld;
                for (size_t k = lastDot + 1; k < r; ++k) {
                    if (!std::isalpha(static_cast<unsigned char>(s[k]))) {
                        validEmail = false;
                        break;
                    }
                    tld.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[k]))));
                }
                if (validEmail && isSystemdUnitSuffix(tld)) validEmail = false;
            }
            if (validEmail) {
                s.replace(l, r - l, "<REDACTED_EMAIL>");
                at = l + std::strlen("<REDACTED_EMAIL>");
                ++local.emails;
            } else {
                ++at;
            }
        }
    }

    // Pass 8: MAC addresses (XX:XX:XX:XX:XX:XX, XX-XX-XX-XX-XX-XX, or BlueZ dev_XX_XX_XX_XX_XX_XX)
    {
        size_t i = 0;
        while (i + 17 <= s.size()) {
            char sep = s[i + 2];
            bool ok = (sep == ':' || sep == '-' || sep == '_');
            for (int seg = 0; ok && seg < 6; ++seg) {
                size_t p = i + static_cast<size_t>(seg) * 3;
                if (!isHexChar(s[p]) || !isHexChar(s[p + 1]) || (seg < 5 && s[p + 2] != sep)) {
                    ok = false;
                }
            }
            if (ok) {
                bool devPrefix = (sep == '_' && i >= 4 && iequalsSlice(s, i - 4, "dev_", 4));
                bool leftHex = i > 0 && !devPrefix && (isHexChar(s[i - 1]) || s[i - 1] == sep ||
                                                       (sep != ':' && std::isalnum(static_cast<unsigned char>(s[i - 1]))));
                bool rightHex = i + 17 < s.size() && (isHexChar(s[i + 17]) || s[i + 17] == sep ||
                                                      (sep != ':' && std::isalnum(static_cast<unsigned char>(s[i + 17]))));
                if (!leftHex && !rightHex) {
                    s.replace(i, 17, "<REDACTED_MAC>");
                    i += std::strlen("<REDACTED_MAC>");
                    ++local.macs;
                    continue;
                }
            }
            ++i;
        }
    }

    // Pass 9: Non-loopback IPv4 addresses (preserving 127.0.0.1, 0.0.0.0, and version numbers like 1.2.3.4.5,
    // while still redacting IPv4 followed by sentence-ending punctuation like "address 192.168.1.23.")
    {
        size_t i = 0;
        while (i < s.size()) {
            if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
                ++i;
                continue;
            }
            if (i > 0 && (std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '.')) {
                while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.')) ++i;
                continue;
            }
            size_t cur = i;
            int octets[4] = {};
            bool ok = true;
            for (int o = 0; o < 4; ++o) {
                size_t os = cur;
                while (cur < s.size() && std::isdigit(static_cast<unsigned char>(s[cur]))) ++cur;
                if (cur == os || cur - os > 3 || (cur - os > 1 && s[os] == '0')) {
                    ok = false;
                    break;
                }
                int val = std::atoi(s.substr(os, cur - os).c_str());
                if (val < 0 || val > 255) {
                    ok = false;
                    break;
                }
                octets[o] = val;
                if (o < 3) {
                    if (cur >= s.size() || s[cur] != '.') {
                        ok = false;
                        break;
                    }
                    ++cur;
                }
            }
            bool rightBad = cur < s.size() &&
                            (std::isalnum(static_cast<unsigned char>(s[cur])) ||
                             (s[cur] == '.' && cur + 1 < s.size() &&
                              std::isdigit(static_cast<unsigned char>(s[cur + 1]))));
            if (ok && !rightBad) {
                bool loopbackOrZero = (octets[0] == 127) ||
                                      (octets[0] == 0 && octets[1] == 0 && octets[2] == 0 && octets[3] == 0);
                if (!loopbackOrZero) {
                    s.replace(i, cur - i, "<REDACTED_IPV4>");
                    i += std::strlen("<REDACTED_IPV4>");
                    ++local.ips;
                    continue;
                }
            }
            i = (cur > i) ? cur : (i + 1);
        }
    }

    // Pass 10: Non-loopback IPv6 addresses (e.g. 2602:801:..., fe80::..., [2602:...]:80)
    {
        size_t i = 0;
        while (i < s.size()) {
            if (!isHexChar(s[i])) {
                ++i;
                continue;
            }
            if (i > 0 && (isWordChar(s[i - 1]) || s[i - 1] == ':')) {
                while (i < s.size() && (isHexChar(s[i]) || s[i] == ':')) ++i;
                continue;
            }
            size_t cur = i;
            int colons = 0;
            bool hasDoubleColon = false;
            bool badGroup = false;
            size_t groupLen = 0;
            while (cur < s.size() && (isHexChar(s[cur]) || s[cur] == ':')) {
                if (s[cur] == ':') {
                    ++colons;
                    if (cur > i && s[cur - 1] == ':') hasDoubleColon = true;
                    groupLen = 0;
                } else {
                    ++groupLen;
                    if (groupLen > 4) {
                        badGroup = true;
                        break;
                    }
                }
                ++cur;
            }
            // Strip trailing single ':' if followed by port digits like [2602:...]:80 or 2602:...:
            while (cur > i && s[cur - 1] == ':' && (cur - i < 2 || s[cur - 2] != ':')) {
                --cur;
                --colons;
            }
            bool rightBad = cur < s.size() && isWordChar(s[cur]);
            if (!badGroup && !rightBad && colons >= 2 && (hasDoubleColon || colons >= 5)) {
                std::string candidate = s.substr(i, cur - i);
                if (candidate != "::1" && candidate != "::") {
                    s.replace(i, cur - i, "<REDACTED_IPV6>");
                    i += std::strlen("<REDACTED_IPV6>");
                    ++local.ips;
                    continue;
                }
            }
            i = (cur > i) ? cur : (i + 1);
        }
    }

    if (stats) {
        stats->steamIds += local.steamIds;
        stats->userNames += local.userNames;
        stats->paths += local.paths;
        stats->emails += local.emails;
        stats->ips += local.ips;
        stats->macs += local.macs;
        stats->serials += local.serials;
        stats->secrets += local.secrets;
    }
    return s;
}

// ---------------------------------------------------------------------------------------------
// ZipWriter & Reader

void ZipWriter::addFile(const std::string& archivePath, const std::string& content, uint64_t mtimeEpoch) {
    std::string cleanName = archivePath;
    while (!cleanName.empty() && cleanName.front() == '/') cleanName.erase(cleanName.begin());
    if (cleanName.empty()) return;
    entries_.push_back(Entry{std::move(cleanName), content, mtimeEpoch});
}

bool ZipWriter::writeToFile(const std::string& zipPath, size_t* outBytes, std::string* err) const {
    struct CdRec {
        std::string name;
        uint16_t method = 0;
        uint16_t dosTime = 0;
        uint16_t dosDate = 0;
        uint32_t crc = 0;
        uint32_t compSize = 0;
        uint32_t uncompSize = 0;
        uint32_t localOffset = 0;
    };

    std::string archive;
    archive.reserve(256u << 10);
    std::vector<CdRec> cd;
    cd.reserve(entries_.size());

    for (const Entry& e : entries_) {
        CdRec r;
        r.name = e.name;
        epochToDosDateTime(e.mtimeEpoch, r.dosTime, r.dosDate);
        r.crc = crc32Compute(reinterpret_cast<const uint8_t*>(e.rawData.data()), e.rawData.size());
        r.uncompSize = static_cast<uint32_t>(e.rawData.size());
        r.localOffset = static_cast<uint32_t>(archive.size());

        std::string compressed;
        if (tryRawDeflate(e.rawData, compressed)) {
            r.method = 8;  // DEFLATE
            r.compSize = static_cast<uint32_t>(compressed.size());
        } else {
            r.method = 0;  // STORE
            r.compSize = r.uncompSize;
        }

        // Local file header (PK\x03\x04)
        putLe32(archive, 0x04034B50u);
        putLe16(archive, 20u);        // version needed 2.0
        putLe16(archive, 0x0800u);    // UTF-8 filename flag
        putLe16(archive, r.method);
        putLe16(archive, r.dosTime);
        putLe16(archive, r.dosDate);
        putLe32(archive, r.crc);
        putLe32(archive, r.compSize);
        putLe32(archive, r.uncompSize);
        putLe16(archive, static_cast<uint16_t>(r.name.size()));
        putLe16(archive, 0u);         // extra len
        archive.append(r.name);
        if (r.method == 8) archive.append(compressed);
        else archive.append(e.rawData);

        cd.push_back(std::move(r));
    }

    const uint32_t cdOffset = static_cast<uint32_t>(archive.size());
    for (const CdRec& r : cd) {
        // Central directory header (PK\x01\x02)
        putLe32(archive, 0x02014B50u);
        putLe16(archive, (3u << 8) | 20u);  // UNIX + 2.0
        putLe16(archive, 20u);
        putLe16(archive, 0x0800u);
        putLe16(archive, r.method);
        putLe16(archive, r.dosTime);
        putLe16(archive, r.dosDate);
        putLe32(archive, r.crc);
        putLe32(archive, r.compSize);
        putLe32(archive, r.uncompSize);
        putLe16(archive, static_cast<uint16_t>(r.name.size()));
        putLe16(archive, 0u);               // extra len
        putLe16(archive, 0u);               // comment len
        putLe16(archive, 0u);               // disk number
        putLe16(archive, 0u);               // internal attrs
        putLe32(archive, 0100644u << 16);   // regular file 0644
        putLe32(archive, r.localOffset);
        archive.append(r.name);
    }
    const uint32_t cdSize = static_cast<uint32_t>(archive.size()) - cdOffset;

    // End of central directory (PK\x05\x06)
    putLe32(archive, 0x06054B50u);
    putLe16(archive, 0u);
    putLe16(archive, 0u);
    putLe16(archive, static_cast<uint16_t>(cd.size()));
    putLe16(archive, static_cast<uint16_t>(cd.size()));
    putLe32(archive, cdSize);
    putLe32(archive, cdOffset);
    putLe16(archive, 0u);

    if (!writeFileAtomic(zipPath, archive, 0644, err)) return false;
    if (outBytes) *outBytes = archive.size();
    return true;
}

bool readZipArchiveEntries(const std::string& zipPath, std::map<std::string, std::string>& outEntries,
                           std::string* err) {
    outEntries.clear();
    std::string raw;
    if (!readFile(zipPath, raw, 64u << 20)) {
        if (err) *err = "failed to read zip: " + zipPath;
        return false;
    }
    if (raw.size() < 22) {
        if (err) *err = "zip too small";
        return false;
    }
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(raw.data());
    const size_t n = raw.size();
    size_t eocd = std::string::npos;
    for (size_t i = n - 22;; --i) {
        if (getLe32(bytes + i) == 0x06054B50u) {
            eocd = i;
            break;
        }
        if (i == 0 || (n - i) > 65557) break;
    }
    if (eocd == std::string::npos) {
        if (err) *err = "missing EOCD";
        return false;
    }
    const uint16_t count = getLe16(bytes + eocd + 10);
    size_t cdPos = getLe32(bytes + eocd + 16);
    for (uint16_t idx = 0; idx < count; ++idx) {
        if (cdPos + 46 > n || getLe32(bytes + cdPos) != 0x02014B50u) {
            if (err) *err = "bad central directory header";
            return false;
        }
        uint16_t method = getLe16(bytes + cdPos + 10);
        uint32_t crc = getLe32(bytes + cdPos + 16);
        uint32_t compSz = getLe32(bytes + cdPos + 20);
        uint32_t uncompSz = getLe32(bytes + cdPos + 24);
        uint16_t nameLen = getLe16(bytes + cdPos + 28);
        uint16_t extraLen = getLe16(bytes + cdPos + 30);
        uint16_t commLen = getLe16(bytes + cdPos + 32);
        uint32_t lhoff = getLe32(bytes + cdPos + 42);
        if (cdPos + 46 + nameLen + extraLen + commLen > n || lhoff + 30 > n) {
            if (err) *err = "truncated zip header";
            return false;
        }
        std::string name(reinterpret_cast<const char*>(bytes + cdPos + 46), nameLen);
        cdPos += 46 + nameLen + extraLen + commLen;

        if (getLe32(bytes + lhoff) != 0x04034B50u) {
            if (err) *err = "bad local file header";
            return false;
        }
        uint16_t lNameLen = getLe16(bytes + lhoff + 26);
        uint16_t lExtraLen = getLe16(bytes + lhoff + 28);
        size_t dataPos = static_cast<size_t>(lhoff) + 30 + lNameLen + lExtraLen;
        if (dataPos + compSz > n) {
            if (err) *err = "truncated zip entry payload";
            return false;
        }
        std::string content;
        if (method == 0) {
            content.assign(reinterpret_cast<const char*>(bytes + dataPos), compSz);
        } else if (method == 8) {
            if (!tryRawInflate(bytes + dataPos, compSz, uncompSz, content)) {
                if (err) *err = "deflate decompression failed for " + name;
                return false;
            }
        } else {
            if (err) *err = "unsupported zip compression method";
            return false;
        }
        uint32_t gotCrc = crc32Compute(reinterpret_cast<const uint8_t*>(content.data()), content.size());
        if (gotCrc != crc || content.size() != uncompSz) {
            if (err) *err = "CRC mismatch for " + name;
            return false;
        }
        outEntries[std::move(name)] = std::move(content);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Active Session Staging & Crash-Resilient Incremental Stream

std::string readCurrentBootId(const std::string& procRoot) {
    std::string b;
    if (readFile(joinPath(procRoot, "sys/kernel/random/boot_id"), b, 128)) {
        return trim(b);
    }
    return "unknown-boot";
}

bool startBugReportSession(const HudPaths& paths, uint32_t selectedAppId, uint32_t activeAppId,
                           const std::string& appVersion, BugReportSessionMeta& outMeta,
                           std::string* err, const std::string& procRoot) {
    const std::string stageDir = paths.bugReportStagingDir();
    removeStagingTreeSafe(stageDir);
    if (!mkdirs(stageDir, 0700)) {
        if (err) *err = "failed to create bugreport staging dir";
        return false;
    }
    (void)::chmod(stageDir.c_str(), 0700);

    const uint64_t nowEpoch = static_cast<uint64_t>(std::time(nullptr));
    outMeta = BugReportSessionMeta{};
    outMeta.schema = 1;
    outMeta.startedEpoch = nowEpoch;
    outMeta.deadlineEpoch = nowEpoch + static_cast<uint64_t>(kBugReportMaxDurationSec);
    outMeta.ownerPid = static_cast<int32_t>(::getpid());
    outMeta.bootId = readCurrentBootId(procRoot);
    outMeta.selectedAppId = selectedAppId;
    outMeta.initialActiveAppId = activeAppId;
    outMeta.appVersion = appVersion;

    Json j = Json::object();
    j.set("schema", Json::number(outMeta.schema));
    j.set("started_epoch", Json::number(static_cast<double>(outMeta.startedEpoch)));
    j.set("deadline_epoch", Json::number(static_cast<double>(outMeta.deadlineEpoch)));
    j.set("owner_pid", Json::number(outMeta.ownerPid));
    j.set("boot_id", Json::string(outMeta.bootId));
    j.set("selected_appid", Json::number(outMeta.selectedAppId));
    j.set("initial_active_appid", Json::number(outMeta.initialActiveAppId));
    j.set("app_version", Json::string(outMeta.appVersion));
    return writeFileAtomic(paths.bugReportSessionJson(), j.dump(2) + "\n", 0600, err);
}

bool readBugReportSession(const HudPaths& paths, BugReportSessionMeta& outMeta) {
    std::string raw;
    if (!readFile(paths.bugReportSessionJson(), raw, 64u << 10)) return false;
    Json j;
    if (!Json::parse(raw, j) || !j.isObject()) return false;
    outMeta = BugReportSessionMeta{};
    outMeta.schema = static_cast<uint32_t>(j.get("schema").asNumber(1.0));
    outMeta.startedEpoch = static_cast<uint64_t>(std::max(0.0, j.get("started_epoch").asNumber(0.0)));
    outMeta.deadlineEpoch = static_cast<uint64_t>(std::max(0.0, j.get("deadline_epoch").asNumber(0.0)));
    outMeta.ownerPid = static_cast<int32_t>(j.get("owner_pid").asNumber(0.0));
    outMeta.bootId = j.get("boot_id").asString();
    outMeta.selectedAppId = static_cast<uint32_t>(std::max(0.0, j.get("selected_appid").asNumber(0.0)));
    outMeta.initialActiveAppId = static_cast<uint32_t>(std::max(0.0, j.get("initial_active_appid").asNumber(0.0)));
    outMeta.appVersion = j.get("app_version").asString();
    return outMeta.startedEpoch > 0;
}

bool appendBugReportSample(const HudPaths& paths, const BugReportSamplePoint& pt) {
    const std::string stageDir = paths.bugReportStagingDir();
    if (!isDir(stageDir)) return false;
    const std::string jsonlPath = joinPath(stageDir, "telemetry_timeseries.jsonl");
    struct stat st{};
    if (::stat(jsonlPath.c_str(), &st) == 0 && st.st_size > (2u << 20)) {
        return false;  // Hard cap on staging telemetry stream
    }
    auto numOrZero = [](double v) { return std::isfinite(v) ? v : 0.0; };
    std::string line = strfmt(
        "{\"t\":%.2f,\"epoch\":%llu,\"active_appid\":%u,\"active_pid\":%u,\"flat_appid\":%u,"
        "\"fps\":%.2f,\"reproj_pct\":%.2f,\"drops\":%u,\"app_gpu_ms\":%.3f,\"layer_endframe_ms\":%.3f,"
        "\"mode\":\"%s\",\"vrs_selected\":%llu,\"vph_w\":%.2f,\"gpu_w\":%.2f,\"cpu_w\":%.2f,\"npu_w\":%.2f,"
        "\"gpu_mhz\":%.0f,\"gpu_temp_c\":%.1f,\"fan_rpm\":%.0f,\"eyetrack\":%s,\"calib_epoch\":%u}\n",
        pt.tElapsedSec, static_cast<unsigned long long>(pt.wallEpoch),
        pt.activeAppId, pt.activePid, pt.flatAppId,
        numOrZero(pt.fps), numOrZero(pt.reprojPct), pt.drops,
        numOrZero(pt.appGpuMs), numOrZero(pt.layerEndframeMs),
        pt.layerMode.c_str(), static_cast<unsigned long long>(pt.vrsSelected),
        numOrZero(pt.vphW), numOrZero(pt.gpuW), numOrZero(pt.cpuW), numOrZero(pt.npuW),
        numOrZero(pt.gpuMhz), numOrZero(pt.gpuTempC), numOrZero(pt.fanRpm),
        pt.eyetrackActive ? "true" : "false", pt.calibEpoch);

    int fd = ::open(jsonlPath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    ssize_t w = ::write(fd, line.data(), line.size());
    ::close(fd);
    return w == static_cast<ssize_t>(line.size());
}

bool captureBugReportProcessSnapshot(const HudPaths& paths, const PrivacyScrubber& scrubber,
                                     uint32_t appid, uint32_t pid, const std::string& procRoot) {
    if (!pid) return false;
    const std::string stageDir = paths.bugReportStagingDir();
    if (!isDir(stageDir)) return false;
    std::string snap = buildProcessSnapshotText(scrubber, appid, pid, procRoot);
    if (snap.empty()) return false;
    std::string outPath = joinPath(stageDir, strfmt("proc_%u_%u.txt", appid, pid));
    return writeFileAtomic(outPath, snap, 0600, nullptr);
}

void cleanupBugReportStaging(const HudPaths& paths) {
    removeStagingTreeSafe(paths.bugReportStagingDir());
}

// ---------------------------------------------------------------------------------------------
// Final Bundle Assembly, Scrubbing & Zipping

namespace {

void addScrubbedFileIfPresent(ZipWriter& zip, const PrivacyScrubber& scrubber, ScrubStats& stats,
                              const std::string& srcPath, const std::string& zipEntryName,
                              size_t maxTailBytes = 384u << 10) {
    std::string content;
    if (!readFileTail(srcPath, content, maxTailBytes)) return;
    double mt = fileMtime(srcPath);
    uint64_t mtime = mt > 0 ? static_cast<uint64_t>(mt) : 0ULL;
    zip.addFile(zipEntryName, scrubber.scrub(content, &stats), mtime);
}

std::string buildBinaryLeasesSummaryJson(const HudPaths& paths) {
    Json root = Json::object();
    std::string raw;
    if (readFile(paths.compositorLeaseHost(), raw, 256) && raw.size() == sizeof(SfCompositorLeasePacket)) {
        SfCompositorLeasePacket pkt{};
        std::memcpy(&pkt, raw.data(), sizeof(pkt));
        Json cl = Json::object();
        cl.set("magic_valid", Json::boolean(pkt.magic == kSfCompositorLeaseMagic));
        cl.set("version", Json::number(pkt.version));
        cl.set("active_appid", Json::number(pkt.activeAppId));
        cl.set("scene_pid", Json::number(pkt.scenePid));
        cl.set("comp_fuse", Json::number(pkt.compFuse));
        cl.set("is_passthru", Json::number(pkt.isPassthru));
        cl.set("comp_algo", Json::number(pkt.compAlgo));
        cl.set("fxaa", Json::number(pkt.fxaa));
        cl.set("hud", Json::number(pkt.hud));
        cl.set("sharp_tier", Json::number(pkt.sharpTier));
        root.set("compositor_lease", std::move(cl));
    }
    if (readFile(paths.theaterCompositorLeaseHost(), raw, 256) &&
        raw.size() == sizeof(SfTheaterCompositorLeasePacket)) {
        SfTheaterCompositorLeasePacket tp{};
        std::memcpy(&tp, raw.data(), sizeof(tp));
        Json tl = Json::object();
        tl.set("magic_valid", Json::boolean(tp.magic == kSfTheaterCompLeaseMagic));
        tl.set("active_appid", Json::number(tp.activeAppId));
        tl.set("game_pid", Json::number(tp.gamePid));
        tl.set("expected_w", Json::number(tp.expectedTexW));
        tl.set("expected_h", Json::number(tp.expectedTexH));
        tl.set("upscale_mode", Json::number(tp.upscaleMode));
        tl.set("sharp_tier", Json::number(tp.sharpTier));
        tl.set("overlay_visible", Json::number(tp.overlayVisible));
        root.set("theater_compositor_lease", std::move(tl));
    }
    if (readFile(paths.gazeBrokerHost(), raw, 256) && raw.size() >= sizeof(SfGazeBrokerPacket)) {
        SfGazeBrokerPacket gp{};
        std::memcpy(&gp, raw.data(), sizeof(gp));
        Json gj = Json::object();
        gj.set("magic_valid", Json::boolean(gp.magic == kSfGazeBrokerMagic));
        gj.set("seq", Json::number(static_cast<double>(gp.seq)));
        gj.set("hw_valid", Json::number(gp.hwValid));
        gj.set("broker_flags", Json::number(gp.brokerFlags));
        gj.set("calib_epoch_lo", Json::number(gp.calibEpochLo));
        gj.set("confidence_pct", Json::number(gp.confidencePct));
        gj.set("protection_margin_deg", Json::number(gp.protectionMarginDeg));
        root.set("gaze_broker", std::move(gj));
    }
    return root.dump(2) + "\n";
}

std::string buildTelemetrySummaryJson(const std::string& jsonl, uint64_t durationSec,
                                      std::vector<uint32_t>& outObservedApps) {
    std::vector<double> fpsVals, reprojVals, appGpuVals, vphVals, gpuWVals, tempVals;
    for (const std::string& line : split(jsonl, '\n')) {
        std::string t = trim(line);
        if (t.empty()) continue;
        Json row;
        if (!Json::parse(t, row) || !row.isObject()) continue;
        uint32_t aid = static_cast<uint32_t>(std::max(0.0, row.get("active_appid").asNumber(0.0)));
        uint32_t fid = static_cast<uint32_t>(std::max(0.0, row.get("flat_appid").asNumber(0.0)));
        for (uint32_t id : {aid, fid}) {
            if (id > 0 && std::find(outObservedApps.begin(), outObservedApps.end(), id) == outObservedApps.end()) {
                outObservedApps.push_back(id);
            }
        }
        double fps = row.get("fps").asNumber(0.0);
        if (fps > 0.1) {
            fpsVals.push_back(fps);
            reprojVals.push_back(row.get("reproj_pct").asNumber(0.0));
            appGpuVals.push_back(row.get("app_gpu_ms").asNumber(0.0));
        }
        double vph = row.get("vph_w").asNumber(0.0);
        if (vph > 0.1) vphVals.push_back(vph);
        double gw = row.get("gpu_w").asNumber(0.0);
        if (gw > 0.01) gpuWVals.push_back(gw);
        double tc = row.get("gpu_temp_c").asNumber(0.0);
        if (tc > 1.0) tempVals.push_back(tc);
    }

    auto statObj = [](std::vector<double> v) {
        Json o = Json::object();
        if (v.empty()) {
            o.set("samples", Json::number(0));
            return o;
        }
        std::sort(v.begin(), v.end());
        double sum = 0.0;
        for (double x : v) sum += x;
        o.set("samples", Json::number(static_cast<double>(v.size())));
        o.set("min", Json::number(v.front()));
        o.set("median", Json::number(v[v.size() / 2]));
        o.set("p95", Json::number(v[(v.size() * 95) / 100]));
        o.set("max", Json::number(v.back()));
        o.set("mean", Json::number(sum / static_cast<double>(v.size())));
        return o;
    };

    Json s = Json::object();
    s.set("duration_sec", Json::number(static_cast<double>(durationSec)));
    s.set("fps", statObj(fpsVals));
    s.set("reproj_pct", statObj(reprojVals));
    s.set("app_gpu_ms", statObj(appGpuVals));
    s.set("vph_w", statObj(vphVals));
    s.set("gpu_w", statObj(gpuWVals));
    s.set("gpu_temp_c", statObj(tempVals));
    return s.dump(2) + "\n";
}

std::string buildLayersAndBinariesInventory(const HudPaths& paths, const std::string& procRoot) {
    std::string out = "=== SRL Installed & Staged Binaries ===\n";
    const std::vector<std::string> bins = {
        joinPath(paths.installPrefixHost(), "bin/sf_vr_hud"),
        joinPath(paths.layerBuildDir, "libXrApiLayer_SF_vr_upscale.so"),
        joinPath(paths.layerBuildDir, "android/libXrApiLayer_SF_vr_upscale.so"),
        joinPath(paths.steamRoot, "androidarm64/libXrApiLayer_SF_vr_upscale.so"),
        paths.openvrShimHost(),
        paths.vkCompositorSoHost(),
        paths.vkFlatVrsSoHost(),
        paths.vkMsrtssSoHost(),
        "/usr/lib/libVkLayer_VALVE_rpo.so",
        "/usr/lib/libVkLayer_VALVE_fdm_injection.so",
        "/opt/steamvr/bin/linuxarm64/vrcompositor",
        "/opt/steamvr/bin/linuxarm64/vrclient.so",
    };
    for (const std::string& p : bins) {
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) {
            out += strfmt("  [missing] %s\n", p.c_str());
            continue;
        }
        std::string bid = readElfGnuBuildId(p);
        out += strfmt("  [present] %s  size=%lld  mtime=%llu  build_id=%s\n",
                      p.c_str(), static_cast<long long>(st.st_size),
                      static_cast<unsigned long long>(st.st_mtime),
                      bid.empty() ? "n/a" : bid.c_str());
    }

    out += "\n=== OpenXR & Vulkan Layer Manifests ===\n";
    const std::vector<std::string> manifestDirs = {
        dirName(paths.hostImplicitManifest()),
        dirName(paths.hostVulkanImplicitManifest()),
        "/usr/share/openxr/1/api_layers/implicit.d",
        "/usr/share/openxr/1/api_layers/explicit.d",
        "/usr/share/vulkan/implicit_layer.d",
        "/usr/share/vulkan/explicit_layer.d",
    };
    for (const std::string& md : manifestDirs) {
        if (!isDir(md)) continue;
        for (const std::string& fn : listDir(md)) {
            if (!endsWith(fn, ".json")) continue;
            std::string full = joinPath(md, fn), body;
            if (readFile(full, body, 16u << 10)) {
                out += "--- " + full + " ---\n" + body + "\n";
            }
        }
    }

    // Check active vrcompositor /proc/<pid>/maps for compositor layer & deleted inode status
    if (isDir(procRoot)) {
        for (const std::string& entry : listDir(procRoot)) {
            if (!isAllDigits(entry)) continue;
            std::string comm;
            if (readFile(joinPath(procRoot, entry + "/comm"), comm, 64) && trim(comm) == "vrcompositor") {
                out += "\n=== vrcompositor (PID " + entry + ") Mapped SRL / Vulkan Layers ===\n";
                std::string maps;
                if (readFile(joinPath(procRoot, entry + "/maps"), maps, 1u << 20)) {
                    std::vector<std::string> matched;
                    for (const std::string& line : split(maps, '\n')) {
                        if (line.find("VkLayer") != std::string::npos ||
                            line.find("sf_vr") != std::string::npos ||
                            line.find("vulkan") != std::string::npos) {
                            size_t sl = line.find('/');
                            if (sl != std::string::npos) matched.push_back(trim(line.substr(sl)));
                        }
                    }
                    std::sort(matched.begin(), matched.end());
                    matched.erase(std::unique(matched.begin(), matched.end()), matched.end());
                    for (const std::string& m : matched) out += "  " + m + "\n";
                }
                break;
            }
        }
    }
    return out;
}

std::string buildOsAndHardwareSummary(const HudPaths& paths, const std::string& procRoot) {
    std::string out = "=== OS Release & Kernel ===\n";
    std::string osRel, ver, mem, up, load;
    if (readFile("/etc/os-release", osRel, 16u << 10)) out += osRel + "\n";
    if (readFile(joinPath(procRoot, "version"), ver, 4096)) out += "kernel: " + trim(ver) + "\n";
    if (readFile(joinPath(procRoot, "uptime"), up, 256)) out += "uptime_s: " + trim(up) + "\n";
    if (readFile(joinPath(procRoot, "loadavg"), load, 256)) out += "loadavg: " + trim(load) + "\n";
    if (readFile(joinPath(procRoot, "meminfo"), mem, 16u << 10)) {
        out += "\n=== Memory (/proc/meminfo top) ===\n";
        int lines = 0;
        for (const std::string& l : split(mem, '\n')) {
            if (++lines > 16) break;
            out += l + "\n";
        }
    }
    HwTelemetry hw = readHwTelemetry(paths.sysfsRoot);
    out += strfmt("\n=== Instantaneous SoC Telemetry ===\n"
                  "total_vph_w=%.2f  gpu_w=%.2f  cpu_w=%.2f  npu_w=%.2f  mem_w=%.2f\n"
                  "gpu_mhz=%.0f  gpu_temp_c=%.1f  fan_rpm=%.0f\n",
                  std::isfinite(hw.totalW) ? hw.totalW : 0.0,
                  std::isfinite(hw.gpuW) ? hw.gpuW : 0.0,
                  std::isfinite(hw.cpuW) ? hw.cpuW : 0.0,
                  std::isfinite(hw.npuW) ? hw.npuW : 0.0,
                  std::isfinite(hw.memW) ? hw.memW : 0.0,
                  std::isfinite(hw.gpuMhz) ? hw.gpuMhz : 0.0,
                  std::isfinite(hw.gpuTempC) ? hw.gpuTempC : 0.0,
                  std::isfinite(hw.fanRpm) ? hw.fanRpm : 0.0);
    return out;
}

std::string extractTrackedVdfAppOptions(const HudPaths& paths, const std::vector<uint32_t>& appIds) {
    Json out = Json::object();
    std::string userdataDir = joinPath(paths.steamRoot, "userdata");
    if (!isDir(userdataDir) || appIds.empty()) return out.dump(2) + "\n";

    for (const std::string& u : listDir(userdataDir)) {
        std::string lcfgPath = joinPath(userdataDir, u + "/config/localconfig.vdf");
        std::string lcfg;
        if (!readFile(lcfgPath, lcfg, 16u << 20)) continue;
        std::vector<SimpleVdfTok> toks = tokenizeVdfSimple(lcfg);
        for (uint32_t appid : appIds) {
            std::string appStr = strfmt("%u", appid);
            for (size_t i = 0; i + 2 < toks.size(); ++i) {
                if (!toks[i].brace && toks[i].val == appStr && toks[i + 1].brace && toks[i + 1].val == "{") {
                    int depth = 1;
                    Json appObj = out.get(appStr).isObject() ? out.get(appStr) : Json::object();
                    for (size_t j = i + 2; j < toks.size() && depth > 0; ++j) {
                        if (toks[j].brace && toks[j].val == "{") ++depth;
                        else if (toks[j].brace && toks[j].val == "}") --depth;
                        else if (depth == 1 && !toks[j].brace && j + 1 < toks.size() && !toks[j + 1].brace) {
                            std::string kl = toLower(toks[j].val);
                            if (kl == "launchoptions" || kl == "resolutionoverride2") {
                                appObj.set(kl, Json::string(toks[j + 1].val));
                                ++j;
                            }
                        }
                    }
                    if (appObj.size() > 0) out.set(appStr, std::move(appObj));
                }
            }
        }
    }
    return out.dump(2) + "\n";
}

std::string collectCoredumpMetadataAndStacks(uint64_t sinceEpoch) {
    std::string listOut;
    uint64_t querySince = sinceEpoch > 180 ? (sinceEpoch - 180) : 0;
    std::vector<std::string> listCmd = {"coredumpctl", "list", "--no-pager"};
    if (querySince > 0) {
        listCmd.push_back("--since");
        listCmd.push_back("@" + std::to_string(querySince));
    }
    (void)runSubprocessBounded(listCmd, listOut, 2500, 128u << 10);
    if (trim(listOut).empty() || listOut.find("No coredumps found") != std::string::npos) {
        // Also include a compact tail of the last 5 historical coredumps for context
        std::string recentOut;
        (void)runSubprocessBounded({"coredumpctl", "list", "--no-pager", "-r", "-n", "5"}, recentOut, 2500, 64u << 10);
        listOut = "=== Window Coredumps ===\n(none in window)\n\n=== Last 5 Historical Coredumps (newest first) ===\n" + recentOut;
    }

    // Extract up to 5 PIDs from coredumpctl list lines to dump stack-trace metadata (never raw core memory!)
    std::vector<std::string> pids;
    for (const std::string& line : split(listOut, '\n')) {
        std::vector<std::string> cols;
        for (const std::string& tok : split(line, ' ')) {
            if (!tok.empty()) cols.push_back(tok);
        }
        // Standard `coredumpctl list` columns: DAY DATE TIME TZ PID UID GID SIG COREFILE EXE [SIZE]
        if (cols.size() >= 9 && isAllDigits(cols[4])) {
            if (std::find(pids.begin(), pids.end(), cols[4]) == pids.end()) {
                pids.push_back(cols[4]);
            }
        }
    }
    if (pids.size() > 5) pids.erase(pids.begin(), pids.end() - 5);

    std::string combined = listOut + "\n";
    for (const std::string& pid : pids) {
        std::string infoOut;
        (void)runSubprocessBounded({"coredumpctl", "info", pid, "--no-pager"}, infoOut, 2500, 192u << 10);
        if (!infoOut.empty()) {
            combined += "\n=== coredumpctl info PID " + pid + " ===\n";
            // Keep stack traces & process metadata; omit raw COREDUMP_ENVIRON wall if huge
            for (const std::string& il : split(infoOut, '\n')) {
                if (startsWith(trim(il), "COREDUMP_ENVIRON=")) continue;
                combined += il + "\n";
            }
        }
    }
    return combined;
}

}  // namespace

BugReportResult finalizeBugReportZip(const BugReportBuildOptions& opts) {
    BugReportResult res{};
    const uint64_t nowEpoch = opts.stoppedEpoch ? opts.stoppedEpoch : static_cast<uint64_t>(std::time(nullptr));
    BugReportSessionMeta stagedMeta{};
    const bool hadStagedMeta = readBugReportSession(opts.paths, stagedMeta);

    const uint64_t startEpoch = opts.startedEpoch ? opts.startedEpoch
                              : (hadStagedMeta ? stagedMeta.startedEpoch : nowEpoch);
    const uint64_t durSec = (nowEpoch >= startEpoch) ? (nowEpoch - startEpoch) : 0ULL;
    const std::string curBootId = readCurrentBootId(opts.procRoot);
    const std::string origBootId = !opts.origBootId.empty() ? opts.origBootId : stagedMeta.bootId;

    res.recovered = (opts.reason == "crash_recovered");
    res.bootIdChanged = !origBootId.empty() && origBootId != "unknown-boot" &&
                        curBootId != "unknown-boot" && (origBootId != curBootId);
    res.durationSec = durSec;

    PrivacyScrubber scrubber = PrivacyScrubber::fromSteamEnvironment(opts.paths);
    ScrubStats& stats = res.scrubStats;
    ZipWriter zip;

    // 1. Incremental staging artifacts (telemetry_timeseries.jsonl + pre-crash proc_<appid>_<pid>.txt)
    const std::string stageDir = opts.paths.bugReportStagingDir();
    std::string jsonlRaw;
    if (readFile(joinPath(stageDir, "telemetry_timeseries.jsonl"), jsonlRaw, 4u << 20) && !jsonlRaw.empty()) {
        zip.addFile("telemetry/telemetry_timeseries.jsonl", scrubber.scrub(jsonlRaw, &stats), nowEpoch);
    }
    std::vector<uint32_t> observedApps;
    if (opts.selectedAppId > 0) observedApps.push_back(opts.selectedAppId);
    if (opts.activeAppId > 0 && std::find(observedApps.begin(), observedApps.end(), opts.activeAppId) == observedApps.end()) {
        observedApps.push_back(opts.activeAppId);
    }
    if (opts.flatAppId > 0 && std::find(observedApps.begin(), observedApps.end(), opts.flatAppId) == observedApps.end()) {
        observedApps.push_back(opts.flatAppId);
    }
    if (hadStagedMeta) {
        for (uint32_t id : {stagedMeta.selectedAppId, stagedMeta.initialActiveAppId}) {
            if (id > 0 && std::find(observedApps.begin(), observedApps.end(), id) == observedApps.end()) {
                observedApps.push_back(id);
            }
        }
    }
    zip.addFile("telemetry/telemetry_summary.json",
                scrubber.scrub(buildTelemetrySummaryJson(jsonlRaw, durSec, observedApps), &stats), nowEpoch);

    if (isDir(stageDir)) {
        for (const std::string& fn : listDir(stageDir)) {
            if (startsWith(fn, "proc_") && endsWith(fn, ".txt")) {
                addScrubbedFileIfPresent(zip, scrubber, stats, joinPath(stageDir, fn),
                                         "game_diagnostics/" + fn, 256u << 10);
            }
        }
    }
    // Capture live /proc snapshot for any currently running scene PID at stop time as well
    if (opts.activePid > 0) {
        std::string liveSnap = buildProcessSnapshotText(scrubber, opts.activeAppId, opts.activePid, opts.procRoot);
        if (!liveSnap.empty()) {
            zip.addFile(strfmt("game_diagnostics/proc_final_%u_%u.txt", opts.activeAppId, opts.activePid),
                        liveSnap, nowEpoch);
        }
    }

    // 2. SRL configuration, profiles, live INIs, telemetry, VRS & Flat Theater state
    ProfilesDb db(opts.paths.profilesJson());
    db.load();
    for (uint32_t recId : db.recordedAppIds()) {
        if (recId > 0 && std::find(observedApps.begin(), observedApps.end(), recId) == observedApps.end()) {
            observedApps.push_back(recId);
        }
    }
    addScrubbedFileIfPresent(zip, scrubber, stats, opts.paths.profilesJson(),
                             "srl_config_and_state/toolkit_profiles.json", 256u << 10);
    const std::string sharedDir = opts.paths.sharedHost();
    if (isDir(sharedDir)) {
        for (const std::string& fn : listDir(sharedDir)) {
            if ((startsWith(fn, "live") && endsWith(fn, ".ini")) ||
                (startsWith(fn, "telemetry") && endsWith(fn, ".json")) ||
                (startsWith(fn, "vrvrs_") && endsWith(fn, ".json")) ||
                fn == "compositor_status.json" || fn == "launch_options.txt" ||
                fn == "XrApiLayer_SF_vr_upscale.json") {
                addScrubbedFileIfPresent(zip, scrubber, stats, joinPath(sharedDir, fn),
                                         "srl_config_and_state/" + fn, 128u << 10);
            }
        }
        const std::string flatRoot = joinPath(sharedDir, "flat");
        if (isDir(flatRoot)) {
            for (const std::string& appSub : listDir(flatRoot)) {
                std::string appDir = joinPath(flatRoot, appSub);
                if (!isDir(appDir)) continue;
                for (const std::string& ffn : listDir(appDir)) {
                    if (endsWith(ffn, ".ini") || endsWith(ffn, ".json")) {
                        addScrubbedFileIfPresent(zip, scrubber, stats, joinPath(appDir, ffn),
                                                 "srl_config_and_state/flat/" + appSub + "/" + ffn, 64u << 10);
                    }
                }
            }
        }
    }
    zip.addFile("srl_config_and_state/leases_and_gaze_broker.json",
                scrubber.scrub(buildBinaryLeasesSummaryJson(opts.paths), &stats), nowEpoch);
    zip.addFile("srl_config_and_state/steam_app_launch_options.json",
                scrubber.scrub(extractTrackedVdfAppOptions(opts.paths, observedApps), &stats), nowEpoch);

    // Non-destructive stock-state verification audit for disabled profiles
    {
        std::string stockAudit = "=== SRL Stock Verification Audit (Disabled Profiles) ===\n";
        for (uint32_t aid : db.recordedAppIds()) {
            if (!launchOptionsEnabled(db.lastKnownLaunchOptions(aid))) {
                std::string rep;
                bool clean = verifyAppStockState(opts.paths, aid, rep);
                stockAudit += strfmt("AppID %u: clean_stock=%s\n%s\n", aid, clean ? "true" : "false", rep.c_str());
            }
        }
        zip.addFile("srl_config_and_state/stock_verification.txt",
                    scrubber.scrub(stockAudit, &stats), nowEpoch);
    }

    // 3. SteamVR settings & Steam / SteamVR / EyeTracking / Game logs (strictly allowlisted — never login/cloud/remote logs!)
    for (const std::string& cand : opts.paths.steamvrSettingsCandidates()) {
        if (isFile(cand)) {
            addScrubbedFileIfPresent(zip, scrubber, stats, cand,
                                     "steamvr_and_steam_logs/steamvr.vrsettings", 128u << 10);
            break;
        }
    }
    const std::string logsDir = joinPath(opts.paths.steamRoot, "logs");
    if (isDir(logsDir)) {
        static const char* const kCoreLogs[] = {
            "vrcompositor.txt", "vrcompositor.previous.txt",
            "vrserver.txt", "vrserver.previous.txt",
            "eyetracking.txt", "eyetracking.previous.txt",
            "vrclient_sf_vr_hud.txt", "vrclient_sf_vr_hud.previous.txt",
            "vrclient_gamescope.txt", "vrclient_gamescope.previous.txt",
            "vrclient_vrcompositor.txt", "vrclient_vrcompositor.previous.txt",
            "vrclient_eyetracking.txt",
            "vrdashboard.txt", "vrstartup.txt", "vrstartup.previous.txt",
            "xrservice.txt", "console_log.txt", "console_log.previous.txt",
            "compat_log.txt", "shader_log.txt", "steamsysinfo.txt",
            "systemperfmanager.txt", "systemdisplaymanager.txt",
        };
        for (const char* ln : kCoreLogs) {
            addScrubbedFileIfPresent(zip, scrubber, stats, joinPath(logsDir, ln),
                                     std::string("steamvr_and_steam_logs/") + ln, 384u << 10);
        }

        // Game-specific xrclient_*, vrclient_*, and lepton-steamlaunch-* logs modified recently or matching observed apps
        const double cutoffEpoch = static_cast<double>(startEpoch > 3600 ? (startEpoch - 3600) : 0);
        int gameLogCount = 0;
        for (const std::string& fn : listDir(logsDir)) {
            if (gameLogCount >= 24) break;
            bool isLepton = startsWith(fn, "lepton-steamlaunch-") && endsWith(fn, ".log");
            bool isXrGame = startsWith(fn, "xrclient_") && endsWith(fn, ".txt") &&
                            fn != "xrclient_steam.txt" && fn != "xrclient_steam.previous.txt";
            bool isVrGame = startsWith(fn, "vrclient_") && endsWith(fn, ".txt") &&
                            !startsWith(fn, "vrclient_vr") && !startsWith(fn, "vrclient_steam") &&
                            !startsWith(fn, "vrclient_sf_") && !startsWith(fn, "vrclient_gamescope") &&
                            !startsWith(fn, "vrclient_eyetracking") && !startsWith(fn, "vrclient_XRService") &&
                            !startsWith(fn, "vrclient_wireplumber") && !startsWith(fn, "vrclient_proxmicmute") &&
                            !startsWith(fn, "vrclient_v4l2cam") && !startsWith(fn, "vrclient_python");
            if (!isLepton && !isXrGame && !isVrGame) continue;
            std::string full = joinPath(logsDir, fn);
            double mt = fileMtime(full);
            bool matchesApp = false;
            for (uint32_t aid : observedApps) {
                if (aid > 0 && fn.find(std::to_string(aid)) != std::string::npos) {
                    matchesApp = true;
                    break;
                }
            }
            if (matchesApp || mt >= cutoffEpoch) {
                addScrubbedFileIfPresent(zip, scrubber, stats, full,
                                         "game_diagnostics/" + fn, 256u << 10);
                ++gameLogCount;
            }
        }
    }

    // 4. OS, Layers/Binaries Inventory, systemd Journals & Coredump Stack Summaries
    zip.addFile("system/os_and_hardware.txt",
                scrubber.scrub(buildOsAndHardwareSummary(opts.paths, opts.procRoot), &stats), nowEpoch);
    zip.addFile("system/layers_and_binaries.txt",
                scrubber.scrub(buildLayersAndBinariesInventory(opts.paths, opts.procRoot), &stats), nowEpoch);

    if (!opts.skipSystemCommands) {
        const uint64_t jSince = startEpoch > 120 ? (startEpoch - 120) : startEpoch;
        const std::string sinceArg = "@" + std::to_string(jSince);

        std::string userJournal;
        (void)runSubprocessBounded({"journalctl", "--user", "--no-pager", "--since", sinceArg, "-n", "2500"},
                                   userJournal, 3000, 640u << 10);
        if (!userJournal.empty()) {
            zip.addFile("system/systemd_journal_user.txt", scrubber.scrub(userJournal, &stats), nowEpoch);
        }

        auto filterNetworkDaemonLines = [](const std::string& raw) {
            std::string filtered;
            filtered.reserve(raw.size());
            for (const std::string& line : split(raw, '\n')) {
                if (line.find("NetworkManager[") != std::string::npos ||
                    line.find("wpa_supplicant[") != std::string::npos ||
                    line.find("iwd[") != std::string::npos ||
                    line.find("bluetoothd[") != std::string::npos ||
                    line.find("avahi-daemon[") != std::string::npos ||
                    line.find("systemd-networkd[") != std::string::npos ||
                    line.find("systemd-resolved[") != std::string::npos) {
                    continue;
                }
                filtered += line + "\n";
            }
            return filtered;
        };

        std::string sysJournal;
        (void)runSubprocessBounded({"journalctl", "--no-pager", "--since", sinceArg, "-n", "2500"},
                                   sysJournal, 3000, 640u << 10);
        sysJournal = filterNetworkDaemonLines(sysJournal);
        if (!sysJournal.empty()) {
            zip.addFile("system/systemd_journal_system.txt", scrubber.scrub(sysJournal, &stats), nowEpoch);
        }

        if (res.bootIdChanged) {
            std::string prevBootJournal;
            (void)runSubprocessBounded({"journalctl", "-b", "-1", "--no-pager", "-n", "1500"},
                                       prevBootJournal, 3000, 512u << 10);
            prevBootJournal = filterNetworkDaemonLines(prevBootJournal);
            if (!prevBootJournal.empty()) {
                zip.addFile("system/systemd_journal_prev_boot.txt",
                            scrubber.scrub(prevBootJournal, &stats), nowEpoch);
            }
        }

        std::string dmesgOut;
        (void)runSubprocessBounded({"dmesg", "--ctime", "--nopager"}, dmesgOut, 2000, 192u << 10);
        if (dmesgOut.empty()) {
            (void)runSubprocessBounded({"journalctl", "-k", "--no-pager", "-n", "500"},
                                       dmesgOut, 2000, 192u << 10);
        }
        if (!dmesgOut.empty()) {
            zip.addFile("system/dmesg_tail.txt", scrubber.scrub(dmesgOut, &stats), nowEpoch);
        }

        std::string coreSummary = collectCoredumpMetadataAndStacks(startEpoch);
        if (!coreSummary.empty()) {
            zip.addFile("system/coredumps_summary.txt", scrubber.scrub(coreSummary, &stats), nowEpoch);
        }
    }

    // 5. Structured manifest.json & human-readable README_REPORT.txt
    Json manifest = Json::object();
    manifest.set("schema", Json::number(1));
    manifest.set("srl_version", Json::string(opts.appVersion.empty() ? buildVersion() : opts.appVersion));
    manifest.set("reason", Json::string(opts.reason));
    manifest.set("recovered_after_crash", Json::boolean(res.recovered));
    manifest.set("os_boot_id_changed", Json::boolean(res.bootIdChanged));
    manifest.set("started_epoch", Json::number(static_cast<double>(startEpoch)));
    manifest.set("stopped_epoch", Json::number(static_cast<double>(nowEpoch)));
    manifest.set("started_utc", Json::string(formatIsoUtc(startEpoch)));
    manifest.set("stopped_utc", Json::string(formatIsoUtc(nowEpoch)));
    manifest.set("duration_sec", Json::number(static_cast<double>(durSec)));
    manifest.set("selected_appid", Json::number(opts.selectedAppId));
    manifest.set("final_active_appid", Json::number(opts.activeAppId));
    Json obsArr = Json::array();
    for (uint32_t aid : observedApps) obsArr.push(Json::number(aid));
    manifest.set("observed_appids", std::move(obsArr));

    Json redObj = Json::object();
    redObj.set("total_redactions", Json::number(stats.total()));
    redObj.set("steam_ids", Json::number(stats.steamIds));
    redObj.set("user_names", Json::number(stats.userNames));
    redObj.set("paths", Json::number(stats.paths));
    redObj.set("emails", Json::number(stats.emails));
    redObj.set("ips", Json::number(stats.ips));
    redObj.set("macs", Json::number(stats.macs));
    redObj.set("serials", Json::number(stats.serials));
    redObj.set("secrets", Json::number(stats.secrets));
    manifest.set("privacy_redactions", std::move(redObj));
    zip.addFile("manifest.json", manifest.dump(2) + "\n", nowEpoch);

    std::string readme = strfmt(
        "SteamFrame Super Resolution Layer (SRL) — Diagnostic Bug Report Bundle\n"
        "======================================================================\n"
        "SRL Version     : %s\n"
        "Capture Trigger : %s%s\n"
        "Window (UTC)    : %s -> %s (%llus)\n"
        "Selected AppID  : %u\n"
        "Active AppID    : %u\n"
        "Privacy Scrub   : %u item(s) redacted (SteamID64, Steam3, AccountID, Persona/Account names,\n"
        "                  custom home paths, emails, MACs, non-loopback IPs, serials, auth tokens).\n"
        "                  No raw coredump memory, loginusers.vdf, or cloud/network auth logs included.\n\n"
        "Contents:\n"
        "  - manifest.json                     Structured metadata & privacy redaction summary\n"
        "  - telemetry/                        1 Hz gameplay/SoC power/FPS/GPU-ms timeseries & summary\n"
        "  - srl_config_and_state/             SRL profiles, live_*.ini, leases, VRS & stock-state audit\n"
        "  - game_diagnostics/                 Per-PID /proc maps, env, CPU threads & game OpenXR/OpenVR/Lepton logs\n"
        "  - steamvr_and_steam_logs/           steamvr.vrsettings, vrcompositor, vrserver, eyetracking & console logs\n"
        "  - system/                           SteamOS release, layer BuildIDs, systemd journals, dmesg & crash stacks\n\n"
        "Tip for maintainers / AI assistants:\n"
        "  Run `python3 scripts/sf_vr_bugreport.py inspect <path-to-this.zip>` for an instant triage summary.\n",
        (opts.appVersion.empty() ? buildVersion() : opts.appVersion).c_str(),
        opts.reason.c_str(),
        res.bootIdChanged ? " (OS reboot detected during session)" : "",
        formatIsoUtc(startEpoch).c_str(), formatIsoUtc(nowEpoch).c_str(),
        static_cast<unsigned long long>(durSec),
        opts.selectedAppId, opts.activeAppId, stats.total());
    zip.addFile("README_REPORT.txt", readme, nowEpoch);

    // 6. Write .zip atomically into Frame's Downloads folder & clean staging
    std::string outZip = opts.outputZipOverride;
    if (outZip.empty()) {
        std::string dlDir = opts.paths.downloadsDirHost();
        if (!mkdirs(dlDir, 0755)) {
            res.error = "failed to create Downloads directory: " + dlDir;
            return res;
        }
        std::string ts = formatFileTimestamp(nowEpoch);
        std::string suffix = res.recovered ? "-recovered.zip" : ".zip";
        outZip = joinPath(dlDir, "srl-bugreport-" + ts + suffix);
        if (fileExists(outZip)) {
            outZip = joinPath(dlDir, strfmt("srl-bugreport-%s-%d%s", ts.c_str(),
                                            static_cast<int>(::getpid()), suffix.c_str()));
        }
    } else {
        std::string parent = dirName(outZip);
        if (!parent.empty()) (void)mkdirs(parent, 0755);
    }

    res.fileCount = zip.fileCount();
    if (!zip.writeToFile(outZip, &res.zipBytes, &res.error)) {
        return res;
    }
    cleanupBugReportStaging(opts.paths);
    res.ok = true;
    res.zipPath = outZip;
    return res;
}

}  // namespace sfhud
