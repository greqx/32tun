// Copyright (c) 2026 Greg

#pragma once

#include <string>
#include <vector>

#include "subscription.h"

struct Settings {
    bool tun = false;
    bool sysProxy = false;
};

std::wstring StateDir();
std::wstring StatePath(const wchar_t* file);

bool LoadState(std::vector<Subscription>& subs, std::vector<Server>& servers, int& active, Settings& settings);
void SaveState(const std::vector<Subscription>& subs, const std::vector<Server>& servers, int active,
               const Settings& settings);

std::string HexEncode(const std::string& bytes);
std::string HexDecode(const std::string& text);
