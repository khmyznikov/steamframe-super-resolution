// Pure C++ client for Steam's local CEF DevTools endpoint (http://127.0.0.1:8080/json -> SharedJSContext)
// used to read/write per-game Launch Options via SteamClient.Apps (same calls as scripts/sf_vr_lepton.py).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "json.h"

namespace sfhud {

// Bit flag OR'd into getPrimaryVrLaunchTypes result when an app has both VR and non-VR flat launch options.
inline constexpr int kLaunchFlagHasFlat = 0x100;

class LaunchOptionsClient {
public:
    virtual ~LaunchOptionsClient() = default;
    virtual bool getBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, std::string>& out, std::string& err) = 0;
    virtual bool get(uint32_t appid, std::string& out, std::string& err) = 0;
    // Sets options and returns the value Steam reports back afterwards in `verified`.
    virtual bool set(uint32_t appid, const std::string& options, std::string& verified, std::string& err) = 0;
    virtual bool launchGame(uint32_t appid, std::string& err) {
        (void)appid;
        err = "Steam CEF launch not supported";
        return false;
    }
    virtual bool launchFlatGame(uint32_t appid, std::string& err) {
        return launchGame(appid, err);
    }
    // Queries SteamClient.Apps.GetLaunchOptionsForApp(id) for dual-DLL apps (returns eType: 16=OpenXR, 5=OpenVR).
    virtual bool getPrimaryVrLaunchTypes(const std::vector<uint32_t>& appids, std::map<uint32_t, int>& outEType,
                                         std::string& err) {
        (void)appids;
        (void)outEType;
        err = "Steam CEF launch option type query not supported";
        return false;
    }
    virtual bool getResolutionOverride(uint32_t appid, std::string& out, std::string& err) {
        (void)appid;
        out = "Default";
        err.clear();
        return true;
    }
    virtual bool setResolutionOverride(uint32_t appid, const std::string& res, std::string& verified, std::string& err) {
        (void)appid;
        verified = res;
        err.clear();
        return true;
    }
    virtual bool getLastPlayedBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, uint64_t>& out, std::string& err) {
        (void)appids;
        (void)out;
        err = "Steam CEF lastPlayed query not supported";
        return false;
    }
    virtual bool minimizeDashboard(uint32_t appid, bool isFlatTheater, std::string& err) {
        (void)appid;
        (void)isFlatTheater;
        err.clear();
        return true;
    }
};

class SteamCdpClient : public LaunchOptionsClient {
public:
    explicit SteamCdpClient(std::string jsonUrl = "http://127.0.0.1:8080/json") : url_(std::move(jsonUrl)) {}
    bool evaluate(const std::string& expression, Json& value, std::string& err);
    bool getBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, std::string>& out, std::string& err) override;
    bool get(uint32_t appid, std::string& out, std::string& err) override;
    bool set(uint32_t appid, const std::string& options, std::string& verified, std::string& err) override;
    bool launchGame(uint32_t appid, std::string& err) override;
    bool launchFlatGame(uint32_t appid, std::string& err) override;
    bool getPrimaryVrLaunchTypes(const std::vector<uint32_t>& appids, std::map<uint32_t, int>& outEType,
                                 std::string& err) override;
    bool getResolutionOverride(uint32_t appid, std::string& out, std::string& err) override;
    bool setResolutionOverride(uint32_t appid, const std::string& res, std::string& verified, std::string& err) override;
    bool getLastPlayedBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, uint64_t>& out, std::string& err) override;
    bool minimizeDashboard(uint32_t appid, bool isFlatTheater, std::string& err) override;

private:
    std::string url_;
};

// Exposed for unit tests.
bool parseHttpUrl(const std::string& url, std::string& host, int& port, std::string& path);
bool splitHttpResponse(const std::string& raw, int& status, std::string& body);
std::string base64Encode(const uint8_t* data, size_t n);
std::string wsEncodeClientFrame(const std::string& payload, const uint8_t mask[4], int opcode = 1);
// Returns 1 when a full frame was decoded, 0 when more bytes are needed, -1 on protocol error.
int wsDecodeFrame(const std::string& buf, size_t& consumed, int& opcode, bool& fin, std::string& payload);
std::string jsGetLaunchOptionsBatch(const std::vector<uint32_t>& appids);
std::string jsSetLaunchOptions(uint32_t appid, const std::string& options);

}  // namespace sfhud
