// Copyright (c) 2026 Greg

#include "store.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

// Config is a flat key=value file. Share links are stored hex-encoded because
// they contain '=', '#' and arbitrary UTF-8; hex keeps the line format dumb and
// safe to split on the first '='.
std::string HexEncode(const std::string& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string o;
    o.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) {
        o.push_back(digits[c >> 4]);
        o.push_back(digits[c & 0xF]);
    }
    return o;
}

// Odd length or a stray character returns an empty string; ParseLink then
// rejects the line.
std::string HexDecode(const std::string& text) {
    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string o;
    if (text.size() % 2 != 0) return o;
    o.reserve(text.size() / 2);
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        int hi = value(text[i]), lo = value(text[i + 1]);
        if (hi < 0 || lo < 0) return {};
        o.push_back(static_cast<char>((hi << 4) | lo));
    }
    return o;
}

// %APPDATA%\32tun. Created on every call (CreateDirectory is a cheap no-op when
// the directory already exists), so callers can write files right away.
std::wstring StateDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(buf) + L"\\32tun" : L"32tun";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring StatePath(const wchar_t* file) {
    return StateDir() + L"\\" + file;
}

// Missing config is normal on first run. Unparseable server lines are skipped;
// settings are still read even when the list ends up empty. A saved active
// index outside the list falls back to the first server. Old configs only have
// "server=<hex>" lines; those get a synthetic "Saved servers" subscription.
bool LoadState(std::vector<Subscription>& subs, std::vector<Server>& servers, int& active, Settings& settings) {
    subs.clear();
    servers.clear();
    active = -1;
    settings = Settings{};
    std::ifstream in(std::filesystem::path(StatePath(L"config")), std::ios::binary);
    if (!in) return false;

    bool legacy = false;
    std::string line;
    int savedActive = -1;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (key == "active") {
            savedActive = std::atoi(val.c_str());
        } else if (key == "tun") {
            settings.tun = val == "1";
        } else if (key == "sysproxy") {
            settings.sysProxy = val == "1";
        } else if (key == "port") {
            settings.port = std::atoi(val.c_str());
        } else if (key == "ping_timeout") {
            settings.pingTimeout = std::atoi(val.c_str());
        } else if (key == "tun_stack") {
            settings.tunStack = val;
        } else if (key == "lan_direct") {
            settings.lanDirect = val == "1";
        } else if (key == "autoconnect") {
            settings.autoConnect = val == "1";
        } else if (key == "sub") {
            std::vector<std::string> parts;
            size_t pos = 0;
            while (true) {
                auto bar = val.find('|', pos);
                if (bar == std::string::npos) {
                    parts.push_back(val.substr(pos));
                    break;
                }
                parts.push_back(val.substr(pos, bar - pos));
                pos = bar + 1;
            }
            if (parts.size() < 4) continue;
            Subscription sub;
            sub.id = std::atoi(parts[0].c_str());
            if (sub.id <= 0) continue;
            sub.url = HexDecode(parts[1]);
            sub.title = HexDecode(parts[2]);
            sub.description = HexDecode(parts[3]);
            if (sub.title.empty()) sub.title = sub.url;
            subs.push_back(std::move(sub));
        } else if (key == "server") {
            Server s;
            auto bar = val.find('|');
            int subId = 1;
            std::string linkHex = val;
            if (bar == std::string::npos) {
                legacy = true;
            } else {
                subId = std::atoi(val.substr(0, bar).c_str());
                linkHex = val.substr(bar + 1);
            }
            if (!ParseLink(HexDecode(linkHex), s)) continue;
            s.sub = subId;
            servers.push_back(std::move(s));
        }
    }
    if (legacy && std::none_of(subs.begin(), subs.end(), [](const Subscription& s) { return s.id == 1; })) {
        Subscription saved;
        saved.id = 1;
        saved.title = "Saved servers";
        subs.insert(subs.begin(), std::move(saved));
    }
    // Values from an old or hand-edited config must not reach sing-box.
    if (settings.port < 1 || settings.port > 65535) settings.port = Settings{}.port;
    if (settings.pingTimeout < 200 || settings.pingTimeout > 10000) settings.pingTimeout = Settings{}.pingTimeout;
    if (settings.tunStack != "gvisor" && settings.tunStack != "system") settings.tunStack = "mixed";
    // Drop servers whose subscription record is missing so every row has a group.
    servers.erase(std::remove_if(servers.begin(), servers.end(),
                                 [&](const Server& s) {
                                     return std::none_of(subs.begin(), subs.end(),
                                                         [&](const Subscription& sub) { return sub.id == s.sub; });
                                 }),
                  servers.end());
    if (!servers.empty() && savedActive >= 0 && savedActive < static_cast<int>(servers.size())) active = savedActive;
    if (!servers.empty() && active < 0) active = 0;
    return !servers.empty();
}

// The whole file is rewritten on every change; it is tiny and this avoids
// partial-update bugs.
void SaveState(const std::vector<Subscription>& subs, const std::vector<Server>& servers, int active,
               const Settings& settings) {
    std::ofstream out(std::filesystem::path(StatePath(L"config")), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << "active=" << active << "\n";
    out << "tun=" << (settings.tun ? 1 : 0) << "\n";
    out << "sysproxy=" << (settings.sysProxy ? 1 : 0) << "\n";
    out << "port=" << settings.port << "\n";
    out << "ping_timeout=" << settings.pingTimeout << "\n";
    out << "tun_stack=" << settings.tunStack << "\n";
    out << "lan_direct=" << (settings.lanDirect ? 1 : 0) << "\n";
    out << "autoconnect=" << (settings.autoConnect ? 1 : 0) << "\n";
    for (const Subscription& sub : subs) {
        out << "sub=" << sub.id << "|" << HexEncode(sub.url) << "|" << HexEncode(sub.title) << "|"
            << HexEncode(sub.description) << "\n";
    }
    for (const Server& s : servers) out << "server=" << s.sub << "|" << HexEncode(s.link) << "\n";
}
