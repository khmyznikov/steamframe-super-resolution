#include "updater.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "json.h"
#include "util.h"

namespace sfhud {

namespace {

std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

bool runCommandCapture(const std::string& cmd, std::string& out, int* exitCode = nullptr) {
    out.clear();
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) {
        if (exitCode) *exitCode = -1;
        return false;
    }
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe)) {
        out.append(buf, n);
        if (out.size() > (4u << 20)) break;
    }
    int st = ::pclose(pipe);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (exitCode) *exitCode = code;
    return code == 0;
}

std::string hostSystemctlPrefix() {
    std::string busDir = strfmt("/run/user/%u", static_cast<unsigned>(::getuid()));
    std::string busSock = busDir + "/bus";
    struct stat st = {};
    if (::stat(busSock.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
        return "XDG_RUNTIME_DIR=" + shellQuote(busDir) +
               " DBUS_SESSION_BUS_ADDRESS=" + shellQuote("unix:path=" + busSock) +
               " systemctl --user";
    }
    return "systemctl --user";
}

bool isTrustedGithubHttpsUrl(const std::string& url) {
    return startsWith(url, "https://github.com/") ||
           startsWith(url, "https://objects.githubusercontent.com/") ||
           startsWith(url, "https://release-assets.githubusercontent.com/");
}

}  // namespace

Semver parseSemverTag(const std::string& raw) {
    Semver sv{};
    std::string s = trim(raw);
    if (s.empty()) return sv;
    // Strip trailing "(commit)" metadata if present, e.g. "v0.0.3 (bf162df8a123)"
    size_t sp = s.find(' ');
    if (sp != std::string::npos) s = trim(s.substr(0, sp));
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
    if (s.empty() || !std::isdigit(static_cast<unsigned char>(s[0]))) return sv;

    size_t plus = s.find('+');
    if (plus != std::string::npos) s = s.substr(0, plus);
    size_t dash = s.find('-');
    if (dash != std::string::npos) {
        sv.prerelease = s.substr(dash + 1);
        s = s.substr(0, dash);
    }

    std::vector<std::string> parts = split(s, '.');
    if (parts.size() < 2 || parts.size() > 4) return Semver{};
    long nums[3] = {0, 0, 0};
    for (size_t i = 0; i < std::min<size_t>(parts.size(), 3); ++i) {
        if (parts[i].empty()) return Semver{};
        for (char c : parts[i]) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return Semver{};
        }
        if (!parseInt(parts[i], nums[i]) || nums[i] < 0 || nums[i] > 999999) return Semver{};
    }
    sv.major = static_cast<int>(nums[0]);
    sv.minor = static_cast<int>(nums[1]);
    sv.patch = static_cast<int>(nums[2]);
    sv.valid = true;
    return sv;
}

int compareSemver(const Semver& a, const Semver& b) {
    if (!a.valid && !b.valid) return 0;
    if (!a.valid) return -1;
    if (!b.valid) return 1;
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.prerelease.empty() && b.prerelease.empty()) return 0;
    if (a.prerelease.empty()) return 1;   // 0.1.0 > 0.1.0-rc.1
    if (b.prerelease.empty()) return -1;
    return a.prerelease < b.prerelease ? -1 : (a.prerelease > b.prerelease ? 1 : 0);
}

bool isNewerReleaseTag(const std::string& currentVer, const std::string& candidateTag) {
    Semver cur = parseSemverTag(currentVer);
    Semver cand = parseSemverTag(candidateTag);
    if (!cur.valid || !cand.valid) return false;
    return compareSemver(cand, cur) > 0;
}

GithubReleaseInfo parseGithubReleaseJson(const std::string& jsonText) {
    GithubReleaseInfo info{};
    Json root;
    if (!Json::parse(jsonText, root) || !root.isObject()) {
        info.error = "Invalid GitHub release JSON response";
        return info;
    }
    if (root.has("message") && !root.has("tag_name")) {
        info.error = root.get("message").asString("GitHub API error");
        return info;
    }
    info.tagName = trim(root.get("tag_name").asString());
    info.title = trim(root.get("name").asString(info.tagName));
    info.publishedAt = trim(root.get("published_at").asString());
    info.htmlUrl = trim(root.get("html_url").asString());
    info.draft = root.get("draft").asBool(false);
    info.prerelease = root.get("prerelease").asBool(false);

    if (info.tagName.empty() || !parseSemverTag(info.tagName).valid) {
        info.error = "Release tag is missing or not valid semver";
        return info;
    }

    const Json& assets = root.get("assets");
    if (assets.isArray()) {
        for (size_t i = 0; i < assets.size(); ++i) {
            const Json& a = assets.at(i);
            std::string name = a.get("name").asString();
            std::string url = a.get("browser_download_url").asString();
            if (!isTrustedGithubHttpsUrl(url)) continue;
            if (endsWith(name, "-linux-arm64.tar.gz") && startsWith(name, "steamframe-super-resolution-")) {
                info.tarballName = name;
                info.tarballUrl = url;
                info.tarballBytes = static_cast<uint64_t>(std::max(0.0, a.get("size").asNumber(0.0)));
            } else if (name == "SHA256SUMS") {
                info.sha256Url = url;
            }
        }
    }

    if (info.tarballUrl.empty()) {
        info.error = "Release has no linux-arm64 bundle asset";
        return info;
    }
    info.ok = true;
    return info;
}

std::string findExpectedSha256(const std::string& sha256SumsText, const std::string& fileName) {
    if (fileName.empty()) return "";
    for (const std::string& rawLine : split(sha256SumsText, '\n')) {
        std::string line = trim(rawLine);
        if (line.size() < 66) continue;
        std::string hash = line.substr(0, 64);
        bool hexOk = true;
        for (char c : hash) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) {
                hexOk = false;
                break;
            }
        }
        if (!hexOk) continue;
        std::string rest = trim(line.substr(64));
        if (!rest.empty() && rest[0] == '*') rest.erase(rest.begin());
        rest = trim(rest);
        if (rest == fileName || baseName(rest) == fileName) {
            return toLower(hash);
        }
    }
    return "";
}

bool verifyAarch64ElfFile(const std::string& path) {
    std::string hdr;
    if (!readFile(path, hdr, 64) || hdr.size() < 20) return false;
    const auto* b = reinterpret_cast<const uint8_t*>(hdr.data());
    if (b[0] != 0x7Fu || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') return false;
    if (b[4] != 2u || b[5] != 1u) return false;  // 64-bit little-endian ELF
    uint16_t machine = static_cast<uint16_t>(b[18]) | (static_cast<uint16_t>(b[19]) << 8);
    return machine == 183u;  // EM_AARCH64
}

GithubReleaseInfo CurlReleaseUpdateClient::fetchLatestRelease(const std::string& repoSlug) {
    std::string slug = repoSlug.empty() ? std::string(kDefaultGithubRepo) : repoSlug;
    std::string apiUrl = "https://api.github.com/repos/" + slug + "/releases/latest";
    if (const char* overrideUrl = std::getenv("SF_VR_GITHUB_API_URL"); overrideUrl && overrideUrl[0]) {
        apiUrl = overrideUrl;
    }
    std::string cmd = "curl -fsSL --connect-timeout 6 --max-time 12 "
                      "-H 'Accept: application/vnd.github+json' "
                      "-H 'User-Agent: steamframe-super-resolution-hud' " +
                      shellQuote(apiUrl) + " 2>&1";
    std::string body;
    int code = 0;
    if (!runCommandCapture(cmd, body, &code)) {
        GithubReleaseInfo errInfo{};
        errInfo.error = "Could not reach GitHub Releases (curl exit " + std::to_string(code) + ")";
        return errInfo;
    }
    return parseGithubReleaseJson(body);
}

bool CurlReleaseUpdateClient::downloadAndInstallRelease(const GithubReleaseInfo& rel,
                                                        const std::string& installPrefix,
                                                        const std::string& steamRoot,
                                                        std::string& err) {
    if (!rel.ok || rel.tarballUrl.empty() || rel.tarballName.empty()) {
        err = "Invalid release descriptor";
        return false;
    }
    if (!isTrustedGithubHttpsUrl(rel.tarballUrl)) {
        err = "Refusing untrusted download URL";
        return false;
    }

    std::string cacheBase = joinPath(homeDir(), ".cache");
    mkdirs(cacheBase, 0755);
    std::string tmpl = joinPath(cacheBase, "srl-self-update.XXXXXX");
    std::vector<char> mutableTmpl(tmpl.begin(), tmpl.end());
    mutableTmpl.push_back('\0');
    char* made = ::mkdtemp(mutableTmpl.data());
    if (!made) {
        err = "Failed to create temporary update staging directory";
        return false;
    }
    std::string stageDir(made);
    auto cleanup = [&]() {
        std::error_code ec;
        std::filesystem::remove_all(stageDir, ec);
    };

    std::string tarPath = joinPath(stageDir, rel.tarballName);
    std::string dlCmd = "curl -fSL --retry 2 --connect-timeout 10 --max-time 120 -o " +
                        shellQuote(tarPath) + " " + shellQuote(rel.tarballUrl) + " 2>&1";
    std::string cmdOut;
    if (!runCommandCapture(dlCmd, cmdOut)) {
        cleanup();
        err = "Bundle download failed: " + trim(cmdOut);
        return false;
    }

    // Require SHA-256 verification whenever SHA256SUMS asset is published on the release!
    if (!rel.sha256Url.empty() && isTrustedGithubHttpsUrl(rel.sha256Url)) {
        std::string sumsPath = joinPath(stageDir, "SHA256SUMS");
        std::string sumsCmd = "curl -fsSL --connect-timeout 8 --max-time 20 -o " +
                              shellQuote(sumsPath) + " " + shellQuote(rel.sha256Url) + " 2>&1";
        std::string sumsOut;
        if (!runCommandCapture(sumsCmd, sumsOut)) {
            cleanup();
            err = "Failed to download SHA256SUMS for verification";
            return false;
        }
        std::string sumsText;
        readFile(sumsPath, sumsText);
        std::string expected = findExpectedSha256(sumsText, rel.tarballName);
        if (expected.empty()) {
            cleanup();
            err = "SHA256SUMS did not contain digest for " + rel.tarballName;
            return false;
        }
        std::string actualOut;
        if (!runCommandCapture("sha256sum " + shellQuote(tarPath), actualOut) || actualOut.size() < 64) {
            cleanup();
            err = "Failed to compute SHA-256 of downloaded bundle";
            return false;
        }
        std::string actual = toLower(actualOut.substr(0, 64));
        if (actual != expected) {
            cleanup();
            err = "SHA-256 mismatch on downloaded release bundle";
            return false;
        }
    }

    std::string extractDir = joinPath(stageDir, "extract");
    mkdirs(extractDir, 0755);
    if (!runCommandCapture("tar -xzf " + shellQuote(tarPath) + " -C " + shellQuote(extractDir) + " 2>&1", cmdOut)) {
        cleanup();
        err = "Failed to extract release archive: " + trim(cmdOut);
        return false;
    }

    std::string pkgRoot;
    for (const std::string& entry : listDir(extractDir)) {
        std::string cand = joinPath(extractDir, entry);
        if (isDir(cand) && startsWith(entry, "steamframe-super-resolution-")) {
            pkgRoot = cand;
            break;
        }
    }
    if (pkgRoot.empty() || !verifyAarch64ElfFile(joinPath(pkgRoot, "bin/sf_vr_hud")) ||
        !isFile(joinPath(pkgRoot, "install.sh"))) {
        cleanup();
        err = "Extracted archive lacks valid aarch64 sf_vr_hud or install.sh";
        return false;
    }

    // Run `install.sh` with `SF_VR_HUD_NO_SYSTEMD=1` so all binaries, layers, icons, and manifests are
    // staged atomically onto disk WITHOUT killing our own cgroup mid-install!
    std::string instCmd = "SF_VR_HUD_NO_SYSTEMD=1 SF_VR_HUD_PREFIX=" + shellQuote(installPrefix) +
                          " SF_VR_STEAM_ROOT=" + shellQuote(steamRoot) +
                          " bash " + shellQuote(joinPath(pkgRoot, "install.sh")) + " 2>&1";
    if (!runCommandCapture(instCmd, cmdOut)) {
        cleanup();
        err = "Atomic staging failed: " + trim(cmdOut);
        return false;
    }

    cleanup();
    return true;
}

HostServiceControlClient::HostServiceControlClient(std::string unitDir)
    : unitDir_(unitDir.empty() ? joinPath(homeDir(), ".config/systemd/user") : std::move(unitDir)) {}

void HostServiceControlClient::ensureOnFailureRestartPolicy() const {
    std::string unitPath = joinPath(unitDir_, "sf-vr-hud.service");
    std::string content;
    if (!readFile(unitPath, content)) return;
    const std::string needle = "Restart=always";
    size_t pos = content.find(needle);
    if (pos != std::string::npos) {
        content.replace(pos, needle.size(), "Restart=on-failure");
        writeFileAtomic(unitPath, content, 0644);
        std::string ignored;
        runCommandCapture(hostSystemctlPrefix() + " daemon-reload 2>&1", ignored);
    }
}

bool HostServiceControlClient::queryServiceEnabled(bool defaultVal) const {
    std::string wantsLink = joinPath(unitDir_, "default.target.wants/sf-vr-hud.service");
    struct stat st = {};
    if (::lstat(wantsLink.c_str(), &st) == 0) return true;
    std::string unitPath = joinPath(unitDir_, "sf-vr-hud.service");
    if (!isFile(unitPath)) return defaultVal;
    std::string out;
    int code = 0;
    runCommandCapture(hostSystemctlPrefix() + " is-enabled sf-vr-hud.service 2>/dev/null", out, &code);
    std::string s = trim(out);
    if (s == "enabled" || s == "enabled-runtime") return true;
    if (s == "disabled" || s == "masked") return false;
    return false;
}

bool HostServiceControlClient::setServiceAutoStart(bool enable, std::string& err) {
    ensureOnFailureRestartPolicy();
    std::string unitPath = joinPath(unitDir_, "sf-vr-hud.service");
    if (!isFile(unitPath)) {
        err = "sf-vr-hud.service unit file not found";
        return false;
    }
    std::string out;
    std::string subcmd = enable ? " enable sf-vr-hud.service" : " disable sf-vr-hud.service";
    if (!runCommandCapture(hostSystemctlPrefix() + subcmd + " 2>&1", out)) {
        err = trim(out.empty() ? std::string("systemctl failed") : out);
        return false;
    }
    return true;
}

bool HostServiceControlClient::requestStopService(std::string& err) {
    // Ensure unit uses `Restart=on-failure` + `daemon-reload` synchronously so exiting `sf_vr_hud`
    // with status 0 leaves `sf-vr-hud.service` cleanly stopped (`inactive (dead)`).
    ensureOnFailureRestartPolicy();
    err.clear();
    return true;
}

bool HostServiceControlClient::requestRestartAfterUpdate(bool keepAutoStart, std::string& err) {
    ensureOnFailureRestartPolicy();
    std::string unitPath = joinPath(unitDir_, "sf-vr-hud.service");
    if (isFile(unitPath)) {
        std::string out;
        runCommandCapture(hostSystemctlPrefix() + " daemon-reload 2>&1", out);
        if (keepAutoStart) {
            runCommandCapture(hostSystemctlPrefix() + " enable sf-vr-hud.service 2>&1", out);
        } else {
            runCommandCapture(hostSystemctlPrefix() + " disable sf-vr-hud.service 2>&1", out);
        }
    }
    err.clear();
    return true;
}

}  // namespace sfhud
