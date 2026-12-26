// Copyright (c) 2026 Greg

#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "subscription.h"
#include "store.h"

class Core {
public:
    Core() = default;
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    bool Start(const std::vector<Server>& servers, int active, const Settings& settings, std::wstring& error);
    void Stop();
    bool Running();

private:
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
};
