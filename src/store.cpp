// Copyright (c) 2026 Greg

#include "store.h"

#include <windows.h>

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
// index outside the list falls back to the first server.
bool LoadState(std::vector<Server>& servers, int& active, Settings& settings) {
    servers.clear();
    active = -1;
    settings = Settings{};
    std::ifstream in(std::filesystem::path(StatePath(L"config")), std::ios::binary);
    if (!in) return false;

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
        } else if (key == "server") {
            Server s;
            if (ParseLink(HexDecode(val), s)) servers.push_back(std::move(s));
        }
    }
    if (!servers.empty() && savedActive >= 0 && savedActive < static_cast<int>(servers.size())) active = savedActive;
    if (!servers.empty() && active < 0) active = 0;
    return !servers.empty();
}

// The whole file is rewritten on every change; it is tiny and this avoids
// partial-update bugs.
void SaveState(const std::vector<Server>& servers, int active, const Settings& settings) {
    std::ofstream out(std::filesystem::path(StatePath(L"config")), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << "active=" << active << "\n";
    out << "tun=" << (settings.tun ? 1 : 0) << "\n";
    out << "sysproxy=" << (settings.sysProxy ? 1 : 0) << "\n";
    for (const Server& s : servers) out << "server=" << HexEncode(s.link) << "\n";
}
