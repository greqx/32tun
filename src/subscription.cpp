// Copyright (c) 2026 Greg

#include "subscription.h"

#include <windows.h>
#include <winhttp.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace {

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Accepts both alphabets: panels emit standard base64, some share links use
// the url-safe one.
int Base64Value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

// Padding is optional and whitespace is ignored, so wrapped subscription bodies
// decode fine. Any foreign character fails the whole string; callers also use
// that failure as a "this is not base64" test.
bool Base64Decode(const std::string& in, std::string& out) {
    out.clear();
    unsigned buf = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (c == '=') break;
        if (std::isspace(c)) continue;
        int v = Base64Value(c);
        if (v < 0) return false;
        buf = (buf << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// plusAsSpace is for query strings only; literal '+' in a name fragment must
// survive.
std::string UrlDecode(const std::string& s, bool plusAsSpace) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '%' && i + 2 < s.size()) {
            int hi = HexValue(s[i + 1]), lo = HexValue(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                o.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (c == '+' && plusAsSpace) c = ' ';
        o.push_back(c);
    }
    return o;
}

// Handles "[::1]:443" as well as "host:443".
bool SplitHostPort(const std::string& s, std::string& host, int& port) {
    if (s.empty()) return false;
    std::string p;
    if (s[0] == '[') {
        auto close = s.find(']');
        if (close == std::string::npos || close + 2 > s.size() || s[close + 1] != ':') return false;
        host = s.substr(1, close - 1);
        p = s.substr(close + 2);
    } else {
        auto colon = s.rfind(':');
        if (colon == std::string::npos) return false;
        host = s.substr(0, colon);
        p = s.substr(colon + 1);
    }
    if (host.empty() || p.empty()) return false;
    int value = std::atoi(p.c_str());
    if (value <= 0 || value > 65535) return false;
    port = value;
    return true;
}

// "key" and "key=" both count as present with an empty value.
void ParseQuery(const std::string& q, std::map<std::string, std::string>& params) {
    size_t pos = 0;
    while (pos <= q.size()) {
        auto amp = q.find('&', pos);
        if (amp == std::string::npos) amp = q.size();
        std::string item = q.substr(pos, amp - pos);
        if (!item.empty()) {
            auto eq = item.find('=');
            if (eq == std::string::npos)
                params[UrlDecode(item, true)];
            else
                params[UrlDecode(item.substr(0, eq), true)] = UrlDecode(item.substr(eq + 1), true);
        }
        if (amp == q.size()) break;
        pos = amp + 1;
    }
}

std::string Param(const std::map<std::string, std::string>& params, const char* key) {
    auto it = params.find(key);
    return it == params.end() ? std::string() : it->second;
}

// Bytes above 0x1F pass through as UTF-8; control characters are escaped so
// a password or path taken from a link cannot break the config file.
std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    o += buf;
                } else {
                    o.push_back(static_cast<char>(c));
                }
        }
    }
    return o;
}

// vmess links carry a flat json object as the payload. Looking for the quoted
// key avoids matching "id" inside "aid". \uXXXX escapes are skipped; in
// practice they only appear in server names, which then fall back to host.
std::string JsonField(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    auto p = json.find(pat);
    if (p == std::string::npos) return {};
    p += pat.size();
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
    if (p >= json.size() || json[p] != ':') return {};
    ++p;
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
    if (p >= json.size()) return {};
    if (json[p] == '"') {
        ++p;
        std::string v;
        while (p < json.size() && json[p] != '"') {
            if (json[p] == '\\' && p + 1 < json.size()) {
                char n = json[p + 1];
                if (n == 'n' || n == 't' || n == 'r') {
                    v.push_back(n == 'n' ? '\n' : n == 't' ? '\t' : '\r');
                    p += 2;
                    continue;
                }
                if (n == 'u') {
                    p += 6;
                    continue;
                }
                v.push_back(n);
                p += 2;
                continue;
            }
            v.push_back(json[p++]);
        }
        return v;
    }
    size_t e = p;
    while (e < json.size() && (std::isdigit(static_cast<unsigned char>(json[e])) || json[e] == '-')) ++e;
    return json.substr(p, e - p);
}

std::wstring NetworkError() {
    return L"Network error " + std::to_wstring(GetLastError());
}

std::wstring TrimWide(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring QueryHeader(HINTERNET request, const wchar_t* name) {
    DWORD len = 0;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, WINHTTP_NO_OUTPUT_BUFFER, &len, WINHTTP_NO_HEADER_INDEX);
    if (len == 0) return {};
    std::wstring value(len / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, value.data(), &len, WINHTTP_NO_HEADER_INDEX)) return {};
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    return value;
}

// Panels usually send profile-title as "base64:<utf-8>", but plain text and
// profile-description (often plain UTF-8) are common too.
std::string DecodeProfileHeader(const std::wstring& raw) {
    std::wstring value = TrimWide(raw);
    if (value.empty()) return {};
    if (value.rfind(L"base64:", 0) == 0) {
        std::string decoded;
        std::string encoded = Utf8FromWide(TrimWide(value.substr(7)));
        if (Base64Decode(encoded, decoded)) return Trim(decoded);
    }
    return Utf8FromWide(value);
}

std::string DispositionFilename(const std::wstring& raw) {
    const std::wstring key = L"filename=";
    size_t pos = raw.find(key);
    if (pos == std::wstring::npos) return {};
    std::wstring name = TrimWide(raw.substr(pos + key.size()));
    if (!name.empty() && name[0] == L'"') {
        auto end = name.find(L'"', 1);
        name = end == std::wstring::npos ? name.substr(1) : name.substr(1, end - 1);
    } else {
        auto semi = name.find(L';');
        if (semi != std::wstring::npos) name = TrimWide(name.substr(0, semi));
    }
    return Utf8FromWide(TrimWide(name));
}

} // namespace

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string Utf8FromWide(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// Supported share-link formats: vless://, trojan://, ss:// (SIP002 and the
// legacy all-base64 form) and vmess:// (base64 json).
bool ParseLink(const std::string& link, Server& out) {
    out = Server{};
    out.link = Trim(link);
    const std::string& l = out.link;
    auto sep = l.find("://");
    if (sep == std::string::npos) return false;

    std::string scheme = l.substr(0, sep);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string rest = l.substr(sep + 3);
    std::string name;

    auto hash = rest.find('#');
    if (hash != std::string::npos) {
        name = Trim(UrlDecode(rest.substr(hash + 1), false));
        rest = rest.substr(0, hash);
    }
    out.type = scheme;

    if (scheme == "vless" || scheme == "trojan") {
        std::string q;
        auto qm = rest.find('?');
        if (qm != std::string::npos) {
            q = rest.substr(qm + 1);
            rest = rest.substr(0, qm);
        }
        // rfind: a trojan password may itself contain '@'
        auto at = rest.rfind('@');
        if (at == std::string::npos) return false;
        out.id = UrlDecode(rest.substr(0, at), false);
        if (out.id.empty() || !SplitHostPort(rest.substr(at + 1), out.host, out.port)) return false;

        std::map<std::string, std::string> params;
        ParseQuery(q, params);
        std::string transport = Param(params, "type");
        std::string security = Param(params, "security");
        out.flow = Param(params, "flow");
        out.sni = Param(params, "sni");
        if (out.sni.empty()) out.sni = Param(params, "peer");
        out.fp = Param(params, "fp");
        out.pbk = Param(params, "pbk");
        out.sid = Param(params, "sid");
        out.path = Param(params, "path");
        out.wsHost = Param(params, "host");
        out.serviceName = Param(params, "serviceName");

        if (scheme == "trojan")
            out.security = "tls";
        else
            out.security = (security == "tls" || security == "reality") ? security : "";
        // reality requires a uTLS fingerprint; panels that omit it still mean chrome
        if (out.security == "reality" && out.fp.empty()) out.fp = "chrome";

        if (transport == "ws") out.net = "ws";
        else if (transport == "grpc") out.net = "grpc";
        else if (transport == "http" || transport == "h2") out.net = "http";
        if ((out.net == "ws" || out.net == "http") && out.path.empty()) out.path = "/";
    } else if (scheme == "ss") {
        // SIP002 keeps "method:password" base64-encoded before '@'; the legacy
        // form encodes the whole "method:password@host:port". A plugin query
        // parameter is ignored.

        auto qm = rest.find('?');
        if (qm != std::string::npos) rest = rest.substr(0, qm);

        std::string cred, hostport;
        auto at = rest.rfind('@');
        if (at != std::string::npos) {
            cred = rest.substr(0, at);
            hostport = rest.substr(at + 1);
            std::string dec;
            if (Base64Decode(cred, dec) && dec.find(':') != std::string::npos)
                cred = dec;
            else
                cred = UrlDecode(cred, false);
        } else {
            std::string dec;
            if (!Base64Decode(rest, dec)) return false;
            auto a2 = dec.rfind('@');
            if (a2 == std::string::npos) return false;
            cred = dec.substr(0, a2);
            hostport = dec.substr(a2 + 1);
        }
        auto colon = cred.find(':');
        if (colon == std::string::npos || !SplitHostPort(hostport, out.host, out.port)) return false;
        out.method = cred.substr(0, colon);
        out.id = cred.substr(colon + 1);
        if (out.method.empty() || out.id.empty()) return false;
    } else if (scheme == "vmess") {
        auto qm = rest.find('?');
        if (qm != std::string::npos) rest = rest.substr(0, qm);
        std::string json;
        if (!Base64Decode(rest, json)) return false;

        out.host = JsonField(json, "add");
        int port = std::atoi(JsonField(json, "port").c_str());
        if (out.host.empty() || port <= 0 || port > 65535) return false;
        out.port = port;
        out.id = JsonField(json, "id");
        if (out.id.empty()) return false;
        out.alterId = std::atoi(JsonField(json, "aid").c_str());
        std::string scy = JsonField(json, "scy");
        if (!scy.empty()) out.scy = scy;

        std::string net = JsonField(json, "net");
        if (net == "ws") out.net = "ws";
        else if (net == "grpc") out.net = "grpc";
        else if (net == "h2") out.net = "http"; // sing-box names h2 transport "http"
        out.path = JsonField(json, "path");
        out.wsHost = JsonField(json, "host");
        out.serviceName = out.path; // vmess stores the grpc service in "path"

        std::string tls = JsonField(json, "tls");
        if (tls == "tls" || tls == "reality") out.security = tls;
        out.sni = JsonField(json, "sni");
        out.fp = JsonField(json, "fp");
        if (out.security == "reality" && out.fp.empty()) out.fp = "chrome";
        if ((out.net == "ws" || out.net == "http") && out.path.empty()) out.path = "/";

        name = Trim(JsonField(json, "ps"));
    } else {
        return false;
    }

    out.name = name.empty() ? out.host + ":" + std::to_string(out.port) : name;
    return true;
}

// Emits one sing-box outbound object. The json is assembled by hand: the
// config is small and has no user-controlled structure, only escaped strings.
std::string BuildOutbound(const Server& s, const std::string& tag) {
    // the share-link scheme "ss" is called "shadowsocks" in sing-box
    std::string outboundType = s.type == "ss" ? "shadowsocks" : s.type;
    std::string o = "{\"type\": \"" + outboundType + "\", \"tag\": \"" + JsonEscape(tag) +
                    "\", \"server\": \"" + JsonEscape(s.host) + "\", \"server_port\": " + std::to_string(s.port);
    if (s.type == "vless") {
        o += ", \"uuid\": \"" + JsonEscape(s.id) + "\"";
        if (!s.flow.empty()) o += ", \"flow\": \"" + JsonEscape(s.flow) + "\"";
    } else if (s.type == "vmess") {
        o += ", \"uuid\": \"" + JsonEscape(s.id) + "\", \"security\": \"" + JsonEscape(s.scy) +
             "\", \"alter_id\": " + std::to_string(s.alterId);
    } else if (s.type == "trojan") {
        o += ", \"password\": \"" + JsonEscape(s.id) + "\"";
    } else if (s.type == "ss") {
        o += ", \"method\": \"" + JsonEscape(s.method) + "\", \"password\": \"" + JsonEscape(s.id) + "\"";
    }
    if (!s.security.empty()) {
        // sing-box rejects tls without server_name; fall back to the host header
        // or the server address itself
        std::string sni = !s.sni.empty() ? s.sni : (!s.wsHost.empty() ? s.wsHost : s.host);
        o += ", \"tls\": {\"enabled\": true, \"server_name\": \"" + JsonEscape(sni) + "\"";
        if (!s.fp.empty()) o += ", \"utls\": {\"enabled\": true, \"fingerprint\": \"" + JsonEscape(s.fp) + "\"}";
        if (s.security == "reality")
            o += ", \"reality\": {\"enabled\": true, \"public_key\": \"" + JsonEscape(s.pbk) +
                 "\", \"short_id\": \"" + JsonEscape(s.sid) + "\"}";
        o += "}";
    }
    if (s.net == "ws") {
        o += ", \"transport\": {\"type\": \"ws\", \"path\": \"" + JsonEscape(s.path.empty() ? "/" : s.path) + "\"";
        if (!s.wsHost.empty()) o += ", \"headers\": {\"Host\": \"" + JsonEscape(s.wsHost) + "\"}";
        o += "}";
    } else if (s.net == "grpc") {
        std::string sn = s.serviceName.empty() ? s.path : s.serviceName;
        o += ", \"transport\": {\"type\": \"grpc\", \"service_name\": \"" + JsonEscape(sn) + "\"}";
    } else if (s.net == "http") {
        o += ", \"transport\": {\"type\": \"http\", \"path\": \"" + JsonEscape(s.path.empty() ? "/" : s.path) + "\"";
        if (!s.wsHost.empty()) o += ", \"host\": [\"" + JsonEscape(s.wsHost) + "\"]";
        o += "}";
    }
    o += "}";
    return o;
}

// Panels return either plain lines or the whole list base64-encoded. ':' is
// not in the base64 alphabet, so "://" reliably means "already plain".
std::vector<Server> ParseSubscription(const std::string& body) {
    std::string text;
    if (body.find("://") == std::string::npos) {
        std::string dec;
        if (Base64Decode(body, dec)) text = dec;
    }
    if (text.empty()) text = body;

    std::vector<Server> servers;
    size_t pos = 0;
    while (pos < text.size()) {
        auto nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        Server s;
        if (ParseLink(line, s)) servers.push_back(std::move(s));
        pos = nl + 1;
    }
    return servers;
}

// Blocking GET; the caller runs it on a worker thread. Returns an empty string
// on success, otherwise a user-facing error.
std::wstring FetchUrl(const std::wstring& url, std::string& body, std::string& title, std::string& description) {
    body.clear();
    title.clear();
    description.clear();
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[4096] = {};
    wchar_t extra[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4096;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc))
        return L"Invalid URL";
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS)
        return L"Only http and https are supported";

    // Extra info (the query) is not part of lpszUrlPath, but servers need it.
    std::wstring full = std::wstring(path) + extra;
    // Many panels answer 403 or an html page to unknown clients, so we present
    // ourselves as v2rayN. Default proxy mode picks up the Windows proxy config.
    HINTERNET session = WinHttpOpen(L"v2rayN/6.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return NetworkError();

    std::wstring error;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    // resolve, connect, send, receive; keeps the UI from waiting forever on a dead panel
    WinHttpSetTimeouts(session, 5000, 5000, 10000, 15000);
    connect = WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) {
        error = NetworkError();
    } else {
        DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        request = WinHttpOpenRequest(connect, L"GET", full.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!request) {
            error = NetworkError();
        } else if (!WinHttpSendRequest(request, L"Accept: */*\r\n", static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA,
                                       0, 0, 0) ||
                   !WinHttpReceiveResponse(request, nullptr)) {
            error = NetworkError();
        } else {
            DWORD status = 0;
            DWORD statusLen = sizeof(status);
            if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, WINHTTP_NO_HEADER_INDEX)) {
                error = NetworkError();
            } else if (status != 200) {
                error = L"Server returned HTTP " + std::to_wstring(status);
            } else {
                title = DecodeProfileHeader(QueryHeader(request, L"profile-title"));
                description = DecodeProfileHeader(QueryHeader(request, L"profile-description"));
                if (title.empty()) title = DispositionFilename(QueryHeader(request, L"Content-Disposition"));
                if (title.empty()) title = Utf8FromWide(host);
                for (;;) {
                    DWORD available = 0;
                    if (!WinHttpQueryDataAvailable(request, &available)) {
                        error = NetworkError();
                        break;
                    }
                    if (available == 0) break;
                    char chunk[8192];
                    DWORD read = 0;
                    DWORD want = available < sizeof(chunk) ? available : static_cast<DWORD>(sizeof(chunk));
                    if (!WinHttpReadData(request, chunk, want, &read)) {
                        error = NetworkError();
                        break;
                    }
                    body.append(chunk, read);
                    // a sane subscription is a few kilobytes; anything huge is not one
                    if (body.size() > 16u * 1024 * 1024) {
                        error = L"Response is too large";
                        break;
                    }
                }
            }
        }
    }

    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return error;
}
