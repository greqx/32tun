// Copyright (c) 2026 Greg

#pragma once

#include <string>
#include <vector>

#include "subscription.h"

struct Settings {
    bool tun = false;
    bool sysProxy = false;
    int port = 2080;         // local mixed inbound, also the system proxy port
    int pingTimeout = 2000;  // ms per TCP probe
    std::string tunStack = "mixed"; // mixed, gvisor or system
    bool lanDirect = true;   // keep private addresses outside the tunnel
    bool autoConnect = false; // connect on launch when a server is selected
};

std::wstring StateDir();
std::wstring StatePath(const wchar_t* file);

bool LoadState(std::vector<Subscription>& subs, std::vector<Server>& servers, int& active, Settings& settings);
void SaveState(const std::vector<Subscription>& subs, const std::vector<Server>& servers, int active,
               const Settings& settings);

std::string HexEncode(const std::string& bytes);
std::string HexDecode(const std::string& text);
