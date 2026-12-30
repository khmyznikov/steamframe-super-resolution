#include "steam_cdp.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "util.h"

namespace sfhud {

bool parseHttpUrl(const std::string& url, std::string& host, int& port, std::string& path) {
    std::string rest;
    if (startsWith(url, "http://")) rest = url.substr(7);
    else if (startsWith(url, "ws://")) rest = url.substr(5);
    else return false;
    size_t slash = rest.find('/');
    std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
    path = slash == std::string::npos ? "/" : rest.substr(slash);
    size_t colon = hostport.rfind(':');
    port = 80;
    if (colon != std::string::npos) {
        long p = 0;
        if (!parseInt(hostport.substr(colon + 1), p) || p <= 0 || p > 65535) return false;
        port = static_cast<int>(p);
        host = hostport.substr(0, colon);
    } else {
        host = hostport;
    }
    return !host.empty();
}

bool splitHttpResponse(const std::string& raw, int& status, std::string& body) {
    size_t hdrEnd = raw.find("\r\n\r\n");
    if (hdrEnd == std::string::npos || !startsWith(raw, "HTTP/1.")) return false;
    size_t sp = raw.find(' ');
    long st = 0;
    if (sp == std::string::npos || !parseInt(raw.substr(sp + 1, 3), st)) return false;
    status = static_cast<int>(st);
    std::string headers = toLower(raw.substr(0, hdrEnd));
    std::string data = raw.substr(hdrEnd + 4);
    if (headers.find("transfer-encoding: chunked") == std::string::npos) {
        body = data;
        return true;
    }
    body.clear();
    size_t pos = 0;
    while (pos < data.size()) {
        size_t lineEnd = data.find("\r\n", pos);
        if (lineEnd == std::string::npos) return false;
        size_t len = std::strtoul(data.substr(pos, lineEnd - pos).c_str(), nullptr, 16);
        if (len == 0) break;
        body += data.substr(lineEnd + 2, len);
        pos = lineEnd + 2 + len + 2;
    }
    return true;
}

std::string base64Encode(const uint8_t* d, size_t n) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = static_cast<uint32_t>(d[i]) << 16;
        if (i + 1 < n) v |= static_cast<uint32_t>(d[i + 1]) << 8;
        if (i + 2 < n) v |= d[i + 2];
        out += k[(v >> 18) & 63];
        out += k[(v >> 12) & 63];
        out += i + 1 < n ? k[(v >> 6) & 63] : '=';
        out += i + 2 < n ? k[v & 63] : '=';
    }
    return out;
}

std::string wsEncodeClientFrame(const std::string& payload, const uint8_t mask[4], int opcode) {
    std::string f;
    f += static_cast<char>(0x80 | (opcode & 0x0F));
    size_t n = payload.size();
    if (n < 126) {
        f += static_cast<char>(0x80 | n);
    } else if (n < 65536) {
        f += static_cast<char>(0x80 | 126);
        f += static_cast<char>((n >> 8) & 0xFF);
        f += static_cast<char>(n & 0xFF);
    } else {
        f += static_cast<char>(0x80 | 127);
        for (int s = 56; s >= 0; s -= 8) f += static_cast<char>((static_cast<uint64_t>(n) >> s) & 0xFF);
    }
    f.append(reinterpret_cast<const char*>(mask), 4);
    for (size_t i = 0; i < n; ++i) f += static_cast<char>(payload[i] ^ static_cast<char>(mask[i & 3]));
    return f;
}

int wsDecodeFrame(const std::string& buf, size_t& consumed, int& opcode, bool& fin, std::string& payload) {
    if (buf.size() < 2) return 0;
    const auto* b = reinterpret_cast<const uint8_t*>(buf.data());
    fin = (b[0] & 0x80) != 0;
    opcode = b[0] & 0x0F;
    bool masked = (b[1] & 0x80) != 0;
    uint64_t len = b[1] & 0x7F;
    size_t pos = 2;
    if (len == 126) {
        if (buf.size() < 4) return 0;
        len = (static_cast<uint64_t>(b[2]) << 8) | b[3];
        pos = 4;
    } else if (len == 127) {
        if (buf.size() < 10) return 0;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | b[2 + i];
        pos = 10;
    }
    if (len > (64u << 20)) return -1;
    uint8_t mask[4] = {0, 0, 0, 0};
    if (masked) {
        if (buf.size() < pos + 4) return 0;
        std::memcpy(mask, b + pos, 4);
        pos += 4;
    }
    if (buf.size() < pos + len) return 0;
    payload.assign(buf.data() + pos, static_cast<size_t>(len));
    if (masked)
        for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ static_cast<char>(mask[i & 3]));
    consumed = pos + static_cast<size_t>(len);
    return 1;
}

namespace {

class Socket {
public:
    ~Socket() {
        if (fd_ >= 0) close(fd_);
    }
    bool connectTo(const std::string& host, int port, int timeoutMs, std::string& err) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
            err = "cannot resolve " + host;
            return false;
        }
        for (addrinfo* a = res; a; a = a->ai_next) {
            fd_ = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
            if (fd_ < 0) continue;
            timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
            setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            int one = 1;
            setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            if (::connect(fd_, a->ai_addr, a->ai_addrlen) == 0) break;
            close(fd_);
            fd_ = -1;
        }
        freeaddrinfo(res);
        if (fd_ < 0) err = strfmt("Steam CEF debugger not reachable on %s:%d (is Steam CEF remote debugging enabled?)", host.c_str(), port);
        return fd_ >= 0;
    }
    bool sendAll(const std::string& data) {
        size_t off = 0;
        while (off < data.size()) {
            ssize_t w = ::send(fd_, data.data() + off, data.size() - off, MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            off += static_cast<size_t>(w);
        }
        return true;
    }
    // Appends to buf; returns bytes read (0 on EOF, -1 on error/timeout).
    ssize_t recvSome(std::string& buf) {
        char tmp[16384];
        for (;;) {
            ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n > 0) buf.append(tmp, static_cast<size_t>(n));
            return n;
        }
    }

private:
    int fd_ = -1;
};

void randomBytes(uint8_t* out, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    size_t got = 0;
    if (fd >= 0) {
        ssize_t r = read(fd, out, n);
        got = r > 0 ? static_cast<size_t>(r) : 0;
        close(fd);
    }
    uint32_t seed = static_cast<uint32_t>(monoMs() * 1000.0);
    for (size_t i = got; i < n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        out[i] = static_cast<uint8_t>(seed >> 24);
    }
}

bool httpGet(const std::string& url, std::string& body, std::string& err) {
    std::string host, path;
    int port = 0;
    if (!parseHttpUrl(url, host, port, path)) {
        err = "bad URL " + url;
        return false;
    }
    Socket s;
    if (!s.connectTo(host, port, 3000, err)) return false;
    std::string req = strfmt("GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path.c_str(), host.c_str(), port);
    if (!s.sendAll(req)) {
        err = "HTTP send failed";
        return false;
    }
    std::string raw;
    for (;;) {
        ssize_t n = s.recvSome(raw);
        if (n == 0) break;
        if (n < 0) {
            if (raw.find("\r\n\r\n") != std::string::npos) break;
            err = "HTTP read timeout";
            return false;
        }
        size_t hdrEnd = raw.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            std::string hdr = toLower(raw.substr(0, hdrEnd));
            size_t cl = hdr.find("content-length:");
            if (cl != std::string::npos) {
                size_t len = std::strtoul(hdr.c_str() + cl + 15, nullptr, 10);
                if (raw.size() >= hdrEnd + 4 + len) break;
            }
        }
    }
    int status = 0;
    if (!splitHttpResponse(raw, status, body) || status != 200) {
        err = strfmt("HTTP %d from %s", status, url.c_str());
        return false;
    }
    return true;
}

}  // namespace

bool SteamCdpClient::evaluate(const std::string& expression, Json& value, std::string& err) {
    std::string listing;
    if (!httpGet(url_, listing, err)) return false;
    Json targets;
    if (!Json::parse(listing, targets) || !targets.isArray()) {
        err = "invalid DevTools target list";
        return false;
    }
    std::string wsUrl;
    for (size_t i = 0; i < targets.size(); ++i) {
        if (targets.at(i).get("title").asString() == "SharedJSContext") {
            wsUrl = targets.at(i).get("webSocketDebuggerUrl").asString();
            break;
        }
    }
    if (wsUrl.empty()) {
        err = "Steam SharedJSContext target not found on local CEF debugger";
        return false;
    }
    std::string host, path;
    int port = 0;
    if (!parseHttpUrl(wsUrl, host, port, path)) {
        err = "bad websocket URL " + wsUrl;
        return false;
    }
    Socket s;
    if (!s.connectTo(host, port, 6000, err)) return false;
    uint8_t key[16];
    randomBytes(key, sizeof(key));
    std::string hs = strfmt(
        "GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        path.c_str(), host.c_str(), port, base64Encode(key, sizeof(key)).c_str());
    if (!s.sendAll(hs)) {
        err = "websocket handshake send failed";
        return false;
    }
    std::string buf;
    while (buf.find("\r\n\r\n") == std::string::npos) {
        if (s.recvSome(buf) <= 0) {
            err = "EOF during Steam CEF WebSocket handshake";
            return false;
        }
    }
    size_t hdrEnd = buf.find("\r\n\r\n");
    if (buf.compare(0, 12, "HTTP/1.1 101") != 0) {
        err = "websocket upgrade rejected";
        return false;
    }
    buf.erase(0, hdrEnd + 4);

    Json params = Json::object();
    params.set("expression", Json::string(expression));
    params.set("awaitPromise", Json::boolean(true));
    params.set("returnByValue", Json::boolean(true));
    Json msg = Json::object();
    msg.set("id", Json::number(1));
    msg.set("method", Json::string("Runtime.evaluate"));
    msg.set("params", params);
    uint8_t mask[4];
    randomBytes(mask, 4);
    if (!s.sendAll(wsEncodeClientFrame(msg.dump(), mask))) {
        err = "websocket send failed";
        return false;
    }

    std::string message;
    for (;;) {
        size_t consumed = 0;
        int opcode = 0;
        bool fin = false;
        std::string payload;
        int r = wsDecodeFrame(buf, consumed, opcode, fin, payload);
        if (r < 0) {
            err = "websocket protocol error";
            return false;
        }
        if (r == 0) {
            if (s.recvSome(buf) <= 0) {
                err = "timeout waiting for Steam CEF response";
                return false;
            }
            continue;
        }
        buf.erase(0, consumed);
        if (opcode == 8) {
            err = "Steam CEF closed the websocket";
            return false;
        }
        if (opcode == 9) {
            randomBytes(mask, 4);
            s.sendAll(wsEncodeClientFrame(payload, mask, 10));
            continue;
        }
        if (opcode == 1 || opcode == 0) message += payload;
        if (!fin || (opcode != 1 && opcode != 0)) continue;
        Json reply;
        std::string text;
        text.swap(message);
        if (!Json::parse(text, reply) || reply.get("id").asNumber(-1) != 1) continue;
        if (reply.has("error")) {
            err = "Steam CEF error: " + reply.get("error").dump();
            return false;
        }
        const Json& result = reply.get("result");
        if (result.has("exceptionDetails")) {
            err = "Steam JS exception: " + result.get("exceptionDetails").get("text").asString("?");
            return false;
        }
        value = result.get("result").get("value");
        return true;
    }
}

std::string jsGetLaunchOptionsBatch(const std::vector<uint32_t>& appids) {
    std::string ids;
    for (uint32_t id : appids) ids += (ids.empty() ? "" : ",") + std::to_string(id);
    return "(async () => { const ids = [" + ids +
           "]; const out = {};"
           " await Promise.all(ids.map((id) => new Promise((resolve) => {"
           " let done = false; const finish = (v) => { if (!done) { done = true; out[id] = v; resolve(); } };"
           " const timer = setTimeout(() => finish(null), 3000);"
           " try { const reg = SteamClient.Apps.RegisterForAppDetails(id, (d) => { clearTimeout(timer);"
           " setTimeout(() => { try { reg.unregister(); } catch (e) {} }, 0);"
           " finish((d && d.strLaunchOptions) || \"\"); }); } catch (e) { finish(null); } })));"
           " return out; })()";
}

std::string jsSetLaunchOptions(uint32_t appid, const std::string& options) {
    std::string id = std::to_string(appid);
    return "(async () => { SteamClient.Apps.SetAppLaunchOptions(" + id + ", " + jsonEscape(options) +
           "); await new Promise((r) => setTimeout(r, 150));"
           " return await new Promise((resolve) => { const reg = SteamClient.Apps.RegisterForAppDetails(" + id +
           ", (d) => { setTimeout(() => { try { reg.unregister(); } catch (e) {} }, 0);"
           " resolve({appid: " + id + ", name: d.strDisplayName, launchOptions: d.strLaunchOptions || \"\"}); }); }); })()";
}

bool SteamCdpClient::getBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, std::string>& out, std::string& err) {
    Json v;
    if (!evaluate(jsGetLaunchOptionsBatch(appids), v, err)) return false;
    for (const auto& kv : v.items()) {
        long id = 0;
        if (parseInt(kv.first, id) && kv.second.isString()) out[static_cast<uint32_t>(id)] = kv.second.asString();
    }
    return true;
}

bool SteamCdpClient::get(uint32_t appid, std::string& out, std::string& err) {
    std::map<uint32_t, std::string> m;
    if (!getBatch({appid}, m, err)) return false;
    auto it = m.find(appid);
    if (it == m.end()) {
        err = strfmt("Steam returned no details for app %u", appid);
        return false;
    }
    out = it->second;
    return true;
}

bool SteamCdpClient::set(uint32_t appid, const std::string& options, std::string& verified, std::string& err) {
    Json v;
    if (!evaluate(jsSetLaunchOptions(appid, options), v, err)) return false;
    verified = v.get("launchOptions").asString();
    return true;
}

bool SteamCdpClient::getResolutionOverride(uint32_t appid, std::string& out, std::string& err) {
    Json v;
    std::string expr = strfmt("(async () => await SteamClient.Apps.GetResolutionOverrideForApp(%u))()", appid);
    if (!evaluate(expr, v, err)) return false;
    out = v.isString() && !v.asString().empty() ? v.asString() : std::string("Default");
    return true;
}

bool SteamCdpClient::setResolutionOverride(uint32_t appid, const std::string& res, std::string& verified, std::string& err) {
    Json v;
    std::string target = res.empty() ? "Default" : res;
    std::string expr = "(async () => { const id = " + std::to_string(appid) + "; SteamClient.Apps.SetAppResolutionOverride(id, " +
                       jsonEscape(target) + "); await new Promise((r) => setTimeout(r, 120));"
                       " return await SteamClient.Apps.GetResolutionOverrideForApp(id); })()";
    if (!evaluate(expr, v, err)) return false;
    verified = v.isString() && !v.asString().empty() ? v.asString() : target;
    return true;
}

bool SteamCdpClient::getLastPlayedBatch(const std::vector<uint32_t>& appids, std::map<uint32_t, uint64_t>& out, std::string& err) {
    if (appids.empty()) return true;
    std::string ids;
    for (uint32_t id : appids) ids += (ids.empty() ? "" : ",") + std::to_string(id);
    std::string expr =
        "(async () => { const ids = [" + ids +
        "]; const out = {};"
        " await Promise.all(ids.map((id) => new Promise((resolve) => {"
        " let done = false; const finish = (v) => { if (!done) { done = true; out[id] = v; resolve(); } };"
        " const timer = setTimeout(() => finish(0), 3000);"
        " try { const reg = SteamClient.Apps.RegisterForAppDetails(id, (d) => { clearTimeout(timer);"
        " setTimeout(() => { try { reg.unregister(); } catch (e) {} }, 0);"
        " finish((d && Number(d.rtLastTimePlayed || 0)) || 0); }); } catch (e) { finish(0); } })));"
        " return out; })()";
    Json v;
    if (!evaluate(expr, v, err)) return false;
    for (const auto& kv : v.items()) {
        long id = 0;
        if (parseInt(kv.first, id) && id > 0 && kv.second.isNumber()) {
            double ts = kv.second.asNumber(0.0);
            if (ts > 0.0) out[static_cast<uint32_t>(id)] = static_cast<uint64_t>(ts);
        }
    }
    return true;
}

bool SteamCdpClient::launchGame(uint32_t appid, std::string& err) {
    Json v;
    std::string expr = strfmt(
        "(async () => { let idx = -1; try { const opts = await SteamClient.Apps.GetLaunchOptionsForApp(%u);"
        " if (Array.isArray(opts) && opts.length > 1) {"
        " const vrOpt = opts.find((o) => o && o.bIsVRLaunchOption);"
        " if (vrOpt && typeof vrOpt.nIndex === 'number') idx = vrOpt.nIndex; } } catch (e) {}"
        " SteamClient.Apps.RunGame(\"%u\", \"\", idx, 100); return true; })()",
        appid, appid);
    return evaluate(expr, v, err);
}

bool SteamCdpClient::launchFlatGame(uint32_t appid, std::string& err) {
    Json v;
    // Prefer DX11 / Vulkan / Classic flat launch options over D3D12 (vkd3d-proton app-owned VRS) and skip legacy OSVR/FoveVR.
    std::string expr = strfmt(
        "(async () => { let idx = -1; try { const opts = await SteamClient.Apps.GetLaunchOptionsForApp(%u);"
        " if (Array.isArray(opts) && opts.length > 0) {"
        " const labelOf = (o) => String((o && o.strDescription) || '') + ' ' + String((o && o.strGameName) || '');"
        " const flats = opts.filter((o) => o && !o.bIsVRLaunchOption && !/(osvr|fovevr)/i.test(labelOf(o)));"
        " const pref = flats.find((o) => /(dx11|d3d11|directx\\s*11|vulkan|classic)/i.test(labelOf(o))) || flats[0] || opts[0];"
        " if (pref && typeof pref.nIndex === 'number') idx = pref.nIndex; } } catch (e) {}"
        " SteamClient.Apps.RunGame(\"%u\", \"\", idx, 100); return true; })()",
        appid, appid);
    return evaluate(expr, v, err);
}

bool SteamCdpClient::minimizeDashboard(uint32_t appid, bool isFlatTheater, std::string& err) {
    Json v;
    std::string expr = isFlatTheater
        ? strfmt(
              "(async () => { const ov = SteamClient?.OpenVR?.VROverlay;"
              " if (!ov) return false;"
              " if (typeof ov.SwitchToDashboardOverlay === 'function') {"
              "   await ov.SwitchToDashboardOverlay('valve.steam.desktopgame.0');"
              "   return true;"
              " }"
              " return false; })()")
        : std::string(
              "(async () => { const ov = SteamClient?.OpenVR?.VROverlay;"
              " if (!ov || typeof ov.HideDashboard !== 'function') return false;"
              " const vis = (typeof ov.IsDashboardVisible === 'function') ? await ov.IsDashboardVisible() : true;"
              " if (vis) await ov.HideDashboard();"
              " return true; })()");
    (void)appid;
    return evaluate(expr, v, err);
}

bool SteamCdpClient::getPrimaryVrLaunchTypes(const std::vector<uint32_t>& appids, std::map<uint32_t, int>& outEType,
                                             std::string& err) {
    if (appids.empty()) return true;
    std::string ids;
    for (uint32_t id : appids) ids += (ids.empty() ? "" : ",") + std::to_string(id);
    // Low byte: vrOpt.eType (16=OpenXR, 5=OpenVR, 1=generic VR) or 0 when Steam defines zero VR launch options.
    // Bit 0x100 (kLaunchFlagHasFlat): set when Steam ALSO defines >=1 true flat desktop launch option (hybrid VR+Flat title).
    std::string expr =
        "(async () => { const ids = [" + ids +
        "]; const out = {};"
        " const labelOf = (o) => String((o && o.strDescription) || '') + ' ' + String((o && o.strGameName) || '');"
        " for (const id of ids) { try { const opts = await SteamClient.Apps.GetLaunchOptionsForApp(id);"
        " if (Array.isArray(opts) && opts.length > 0) {"
        " const vrOpt = opts.find((o) => o && o.bIsVRLaunchOption);"
        " const hasFlat = opts.some((o) => o && !o.bIsVRLaunchOption && !/(osvr|fovevr)/i.test(labelOf(o)));"
        " if (vrOpt && typeof vrOpt.eType === 'number') out[id] = (vrOpt.eType & 0xff) | (hasFlat ? 0x100 : 0);"
        " else if (!vrOpt) out[id] = 0; } } catch (e) {} }"
        " return out; })()";
    Json v;
    if (!evaluate(expr, v, err)) return false;
    for (const auto& kv : v.items()) {
        long id = 0;
        if (parseInt(kv.first, id) && kv.second.isNumber()) {
            outEType[static_cast<uint32_t>(id)] = static_cast<int>(kv.second.asNumber(0));
        }
    }
    return true;
}

}  // namespace sfhud
