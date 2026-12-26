// Copyright (c) 2026 Greg

#include "proxy.h"

#include <windows.h>
#include <wininet.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "core.h"
#include "store.h"

namespace {

// Per-user Internet Settings key: this is what WinINet, WinHTTP (default proxy
// mode), Edge, Chrome and most Electron apps read for the system proxy.
const wchar_t kRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool ReadDword(const wchar_t* name, DWORD& out) {
    DWORD size = sizeof(out);
    return RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
}

// Two-call pattern: first ask for the byte size, then read. The stored size
// includes the terminating null, which is trimmed afterwards.
bool ReadString(const wchar_t* name, std::wstring& out) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS ||
        size == 0)
        return false;
    out.resize(size / sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS)
        return false;
    out.resize(wcslen(out.c_str()));
    return true;
}

bool WriteDword(const wchar_t* name, DWORD value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRegPath, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

bool WriteString(const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRegPath, name, REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

void DeleteValue(const wchar_t* name) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegPath, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, name);
        RegCloseKey(key);
    }
}

// Without both notifications already running applications keep using the old
// proxy; SETTINGS_CHANGED invalidates the cached settings, REFRESH reloads them.
void NotifyWinInet() {
    InternetSetOptionW(nullptr, INTERNET_OPTION_SETTINGS_CHANGED, nullptr, 0);
    InternetSetOptionW(nullptr, INTERNET_OPTION_REFRESH, nullptr, 0);
}

std::wstring BackupPath() {
    return StatePath(L"proxy.backup");
}

} // namespace

// TUN creation needs an elevated token; the UI uses this to decide between
// starting sing-box directly and relaunching itself through UAC.
bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    bool elevated = GetTokenInformation(token, TokenElevation, &elevation, size, &size) && elevation.TokenIsElevated != 0;
    CloseHandle(token);
    return elevated;
}

// Points the system proxy at our mixed port. Before the first change the
// current registry values are saved to proxy.backup. The file is both the
// restore source and the marker "the proxy is currently ours": if the process
// dies before restoring, RecoverSystemProxy() on the next start undoes it.
// Strings are hex-encoded since registry data is UTF-16 and may hold anything.
bool EnableSystemProxy() {
    std::wstring backup = BackupPath();
    if (GetFileAttributesW(backup.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DWORD enable = 0;
        ReadDword(L"ProxyEnable", enable);
        std::wstring server, override;
        bool hadServer = ReadString(L"ProxyServer", server);
        bool hadOverride = ReadString(L"ProxyOverride", override);

        std::ofstream out(std::filesystem::path(backup), std::ios::binary | std::ios::trunc);
        out << "enable=" << enable << "\n";
        out << "had_server=" << (hadServer ? 1 : 0) << "\n";
        out << "server=" << HexEncode(WideToUtf8(server)) << "\n";
        out << "had_override=" << (hadOverride ? 1 : 0) << "\n";
        out << "override=" << HexEncode(WideToUtf8(override)) << "\n";
    }

    // ProxyOverride <local> keeps intranet hosts and plain machine names direct
    std::wstring proxy = L"127.0.0.1:" + std::to_wstring(Core::kProxyPort);
    bool ok = WriteDword(L"ProxyEnable", 1) && WriteString(L"ProxyServer", proxy) && WriteString(L"ProxyOverride", L"<local>");
    NotifyWinInet();
    return ok;
}

// Restores the exact pre-32tun state, including values that did not exist
// before (deleted instead of written as empty). No-op when no backup is present.
void DisableSystemProxy() {
    std::wstring backup = BackupPath();
    std::ifstream in(std::filesystem::path(backup), std::ios::binary);
    if (!in) return;

    std::map<std::string, std::string> values;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto eq = line.find('=');
        if (eq != std::string::npos) values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    in.close();

    WriteDword(L"ProxyEnable", static_cast<DWORD>(std::atoi(values["enable"].c_str())));
    if (values["had_server"] == "1")
        WriteString(L"ProxyServer", Utf8ToWideLocal(HexDecode(values["server"])));
    else
        DeleteValue(L"ProxyServer");
    if (values["had_override"] == "1")
        WriteString(L"ProxyOverride", Utf8ToWideLocal(HexDecode(values["override"])));
    else
        DeleteValue(L"ProxyOverride");
    NotifyWinInet();
    DeleteFileW(backup.c_str());
}

// Called once at startup: if a leftover backup exists, the previous run was
// killed while the system proxy was on, so undo that before doing anything.
void RecoverSystemProxy() {
    DisableSystemProxy();
}
