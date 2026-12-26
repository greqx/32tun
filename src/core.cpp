// Copyright (c) 2026 Greg

#include "core.h"

#include <windows.h>

#include <filesystem>
#include <fstream>

#include "store.h"

namespace {

// The core is looked up relative to our exe, never relative to the working
// directory: the second instance is started elevated via ShellExecute, where
// the working directory is not under our control.
std::wstring ExecutableDir() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring s(path, n);
    auto slash = s.rfind(L'\\');
    return slash == std::wstring::npos ? std::wstring() : s.substr(0, slash);
}

std::wstring FindCoreExe() {
    std::wstring dir = ExecutableDir();
    if (dir.empty()) return {};
    // a copy next to the app wins over the bundled subfolder
    const wchar_t* candidates[] = {L"\\sing-box.exe", L"\\core\\sing-box.exe"};
    for (const wchar_t* rel : candidates) {
        std::wstring path = dir + rel;
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return path;
    }
    return {};
}

// Builds the sing-box config for a fresh run. Pure proxy mode only opens the
// local mixed inbound. TUN mode adds the tun inbound plus DNS routing:
//   dns-remote resolves names through the proxy (DoH to 1.1.1.1, detour proxy)
//     so ISP DNS cannot leak or poison answers;
//   dns-local is used only to resolve the VPN server's own domain, which is a
//     chicken-and-egg case: that lookup cannot go through the tunnel;
//   default_domain_resolver tells sing-box 1.12+ which resolver to use for
//     outbound domains (older configs did not require this field).
// The stack name is one of three known values; anything else falls back to the
// default so a hand-edited config cannot break sing-box.
std::string TunStack(const Settings& settings) {
    if (settings.tunStack == "gvisor" || settings.tunStack == "system") return settings.tunStack;
    return "mixed";
}

std::string BuildConfig(const std::vector<Server>& servers, int active, const Settings& settings) {
    bool tun = settings.tun;
    std::string json;
    json += "{\n";
    json += "  \"log\": {\"level\": \"warn\"},\n";
    if (tun) {
        json += "  \"dns\": {\n";
        json += "    \"servers\": [\n";
        json += "      {\"type\": \"https\", \"tag\": \"dns-remote\", \"server\": \"1.1.1.1\", \"detour\": \"proxy\"},\n";
        json += "      {\"type\": \"local\", \"tag\": \"dns-local\"}\n";
        json += "    ],\n";
        json += "    \"final\": \"dns-remote\"\n";
        json += "  },\n";
    }
    // The mixed inbound stays in both modes so explicit proxy clients keep
    // working while TUN is on.
    json += "  \"inbounds\": [\n";
    json += "    {\"type\": \"mixed\", \"tag\": \"mixed-in\", \"listen\": \"127.0.0.1\", \"listen_port\": " +
            std::to_string(settings.port) + "}";
    if (tun) {
        json += ",\n";
        json += "    {\"type\": \"tun\", \"tag\": \"tun-in\", \"interface_name\": \"32tun\", "
                "\"address\": [\"172.19.0.1/30\", \"fdfe:dcba:9876::1/126\"], "
                "\"auto_route\": true, \"strict_route\": true, \"stack\": \"" +
                TunStack(settings) + "\"}";
    }
    json += "\n  ],\n";
    // One outbound per server, then a selector that route points at. Tags are
    // "s0", "s1"...; the selector default is what switching servers changes.
    json += "  \"outbounds\": [\n";
    for (size_t i = 0; i < servers.size(); ++i) {
        json += "    " + BuildOutbound(servers[i], "s" + std::to_string(i)) + ",\n";
    }
    json += "    {\"type\": \"selector\", \"tag\": \"proxy\", \"outbounds\": [";
    for (size_t i = 0; i < servers.size(); ++i) {
        if (i) json += ", ";
        json += "\"s" + std::to_string(i) + "\"";
    }
    json += "], \"default\": \"s" + std::to_string(active) + "\"},\n";
    json += "    {\"type\": \"direct\", \"tag\": \"direct\"}\n";
    json += "  ],\n";
    if (tun) {
        // Rule order matters: sniff first so hijack-dns can recognise DNS
        // packets. Private addresses go direct only when the user asked for it;
        // otherwise the LAN is tunnelled like everything else.
        json += "  \"route\": {\n";
        json += "    \"rules\": [\n";
        json += "      {\"action\": \"sniff\"},\n";
        json += "      {\"protocol\": \"dns\", \"action\": \"hijack-dns\"}";
        if (settings.lanDirect) json += ",\n      {\"ip_is_private\": true, \"outbound\": \"direct\"}";
        json += "\n    ],\n";
        json += "    \"final\": \"proxy\",\n";
        json += "    \"auto_detect_interface\": true,\n";
        json += "    \"default_domain_resolver\": \"dns-local\"\n";
        json += "  }\n";
    } else {
        json += "  \"route\": {\"final\": \"proxy\", \"auto_detect_interface\": true}\n";
    }
    json += "}\n";
    return json;
}

} // namespace

Core::~Core() {
    Stop();
    if (job_) CloseHandle(job_);
}

bool Core::Start(const std::vector<Server>& servers, int active, const Settings& settings, std::wstring& error) {
    Stop();
    if (active < 0 || active >= static_cast<int>(servers.size())) {
        error = L"No server selected";
        return false;
    }

    std::wstring exe = FindCoreExe();
    if (exe.empty()) {
        error = L"sing-box.exe not found next to the app or in core\\";
        return false;
    }

    // Config lives in %APPDATA%\32tun; quoting the path below makes the space
    // in "Application Data" safe.
    std::wstring configPath = StatePath(L"sing-box.json");
    {
        std::ofstream out(std::filesystem::path(configPath), std::ios::binary | std::ios::trunc);
        out << BuildConfig(servers, active, settings);
        if (!out) {
            error = L"Failed to write core config";
            return false;
        }
    }

    // A job with KILL_ON_JOB_CLOSE ties the core's lifetime to ours: if the GUI
    // crashes or is killed, the handle closes and Windows terminates sing-box.
    // The job is also what makes TUN route cleanup happen when the GUI dies.
    if (!job_) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof(info));
        }
    }

    std::wstring cmd = L"\"" + exe + L"\" run -c \"" + configPath + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // CREATE_NO_WINDOW hides the console sing-box would otherwise allocate.
    // Suspended start lets us assign the job before the core runs any code.
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        nullptr, &si, &pi)) {
        error = L"Failed to start core (code " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (job_) AssignProcessToJobObject(job_, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    return true;
}

// TerminateProcess without a grace period: sing-box handles no state we need
// to keep and the TUN adapter is removed by the os when the process exits.
void Core::Stop() {
    if (!process_) return;
    TerminateProcess(process_, 1);
    WaitForSingleObject(process_, 2000);
    CloseHandle(process_);
    process_ = nullptr;
}

// Polled from the UI timer every 500 ms; a zero timeout reports whether the
// process is still alive and reaps the handle once it has exited (bad config,
// port busy, TUN failure...).
bool Core::Running() {
    if (!process_) return false;
    if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) return true;
    CloseHandle(process_);
    process_ = nullptr;
    return false;
}
