// Copyright (c) 2026 Greg

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "subscription.h"

class Core {
public:
    Core() = default;
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    bool Start(const std::vector<Server>& servers, int active, bool tun, std::wstring& error);
    void Stop();
    bool Running();

    // local mixed (HTTP + SOCKS5) inbound; also the port the system proxy points at
    static constexpr int kProxyPort = 2080;

private:
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
};
