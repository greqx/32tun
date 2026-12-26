// Copyright (c) 2026 Greg

#pragma once

#include <string>
#include <vector>

// One entry from a subscription, already split into the fields sing-box needs.
// All strings are UTF-8; "link" is kept untouched so the same server can be
// deduplicated after re-import and rebuilt on the next launch.
struct Server {
    std::string name;      // display name, taken from the #fragment or json "ps"
    std::string type;      // share-link scheme: vless, vmess, trojan, ss
    std::string host;
    int port = 0;
    std::string link;

    std::string id;        // uuid (vless/vmess), password (trojan/ss)
    std::string method;    // shadowsocks cipher
    std::string flow;      // vless flow, e.g. xtls-rprx-vision
    std::string security;  // "", "tls" or "reality"
    std::string sni;
    std::string fp;        // uTLS fingerprint
    std::string pbk;       // reality public key
    std::string sid;       // reality short id
    std::string net;       // "", "ws", "grpc", "http"
    std::string path;
    std::string wsHost;    // Host header / http transport host
    std::string serviceName; // grpc service; vmess links reuse "path" for it
    std::string scy = "auto"; // vmess cipher
    int alterId = 0;

    int ping = 0; // ms from the last Ping click, -1 timeout, 0 not measured; not persisted
};

// Metadata only; BuildOutbound needs the parsed fields to emit json.
bool ParseLink(const std::string& link, Server& out);
std::string BuildOutbound(const Server& s, const std::string& tag);
std::vector<Server> ParseSubscription(const std::string& body);
std::wstring FetchUrl(const std::wstring& url, std::string& body);
std::wstring Utf8ToWide(const std::string& s);
