// GitHub Release version checker, SHA-256 verified atomic self-updater, and systemd user-service lifecycle controller.
#pragma once

#include <cstdint>
#include <string>

namespace sfhud {

inline constexpr const char* kDefaultGithubRepo = "khmyznikov/steamframe-super-resolution";

struct Semver {
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string prerelease;  // empty = final release (sorts higher than non-empty prerelease)
    bool valid = false;
};

// Parses tags such as "v0.1.2", "0.1.2", "v0.1.2-rc.1", or "v0.1.2 (bf162df8a123)".
// Returns valid=false for local dev strings such as "local · Dec 27, 2026 21:05".
Semver parseSemverTag(const std::string& raw);
// Returns <0 if a < b, 0 if a == b, >0 if a > b. Invalid versions sort below valid ones.
int compareSemver(const Semver& a, const Semver& b);
bool isNewerReleaseTag(const std::string& currentVer, const std::string& candidateTag);

struct GithubReleaseInfo {
    bool ok = false;
    bool draft = false;
    bool prerelease = false;
    std::string tagName;       // e.g. "v0.0.4"
    std::string title;         // e.g. "SteamFrame Super Resolution Layer v0.0.4"
    std::string publishedAt;   // ISO-8601 UTC date
    std::string htmlUrl;
    std::string tarballName;   // e.g. "steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz"
    std::string tarballUrl;
    std::string sha256Url;
    uint64_t tarballBytes = 0;
    std::string error;
};

GithubReleaseInfo parseGithubReleaseJson(const std::string& jsonText);
// Extracts expected hex SHA-256 digest for `fileName` from a standard `SHA256SUMS` text file.
std::string findExpectedSha256(const std::string& sha256SumsText, const std::string& fileName);
bool verifyAarch64ElfFile(const std::string& path);

class ReleaseUpdateClient {
public:
    virtual ~ReleaseUpdateClient() = default;
    virtual GithubReleaseInfo fetchLatestRelease(const std::string& repoSlug) = 0;
    virtual bool downloadAndInstallRelease(const GithubReleaseInfo& rel, const std::string& installPrefix,
                                           const std::string& steamRoot, std::string& err) = 0;
};

class CurlReleaseUpdateClient : public ReleaseUpdateClient {
public:
    GithubReleaseInfo fetchLatestRelease(const std::string& repoSlug) override;
    bool downloadAndInstallRelease(const GithubReleaseInfo& rel, const std::string& installPrefix,
                                   const std::string& steamRoot, std::string& err) override;
};

class ServiceControlClient {
public:
    virtual ~ServiceControlClient() = default;
    virtual bool queryServiceEnabled(bool defaultVal = true) const = 0;
    virtual bool setServiceAutoStart(bool enable, std::string& err) = 0;
    virtual bool requestStopService(std::string& err) = 0;
    virtual bool requestRestartAfterUpdate(bool keepAutoStart, std::string& err) = 0;
};

class HostServiceControlClient : public ServiceControlClient {
public:
    explicit HostServiceControlClient(std::string unitDir = "");
    bool queryServiceEnabled(bool defaultVal = true) const override;
    bool setServiceAutoStart(bool enable, std::string& err) override;
    bool requestStopService(std::string& err) override;
    bool requestRestartAfterUpdate(bool keepAutoStart, std::string& err) override;

private:
    std::string unitDir_;
    void ensureOnFailureRestartPolicy() const;
};

}  // namespace sfhud
