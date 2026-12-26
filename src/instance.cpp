// Copyright (c) 2026 Greg

#include "instance.h"

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "store.h"

namespace {

// Held for the whole lifetime of the process. The kernel drops file locks when
// the process ends in any way, including a crash or Task Manager kill, so the
// lock file can never be left stuck.
HANDLE g_lock = nullptr;

std::wstring LockPath() {
    return StatePath(L"instance.lock");
}

std::wstring PidPath() {
    return StatePath(L"instance.pid");
}

bool WritePid(DWORD pid) {
    std::ofstream out(std::filesystem::path(PidPath()), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << pid;
    return static_cast<bool>(out);
}

DWORD ReadPid() {
    std::ifstream in(std::filesystem::path(PidPath()), std::ios::binary);
    if (!in) return 0;
    std::string text;
    std::getline(in, text);
    return static_cast<DWORD>(std::strtoul(text.c_str(), nullptr, 10));
}

bool TryLock(HANDLE file) {
    OVERLAPPED ov{};
    return LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov) != 0;
}

struct WindowSearch {
    DWORD pid = 0;
    const wchar_t* className = nullptr;
    HWND found = nullptr;
};

BOOL CALLBACK FindWindowProc(HWND hwnd, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != search->pid) return TRUE;
    wchar_t name[64] = {};
    if (search->className) {
        if (GetClassNameW(hwnd, name, 64) == 0) return TRUE;
        if (wcscmp(name, search->className) != 0) return TRUE;
    }
    search->found = hwnd;
    return FALSE;
}

// Looked up by pid, not by class alone: another copy running on a different
// state directory would share the class name and must not be touched.
HWND WindowOfProcess(DWORD pid, const wchar_t* className) {
    WindowSearch search{pid, className};
    EnumWindows(FindWindowProc, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// Only used when the old instance ignores the close request. Works when it runs
// at our integrity level; an elevated old instance cannot be killed from here.
bool TerminatePid(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!p) return false;
    bool ok = TerminateProcess(p, 1) != 0;
    CloseHandle(p);
    return ok;
}

} // namespace

bool TakeSingleInstance(const wchar_t* windowClass, std::wstring& error) {
    HANDLE lock = CreateFileW(LockPath().c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        error = L"Failed to create the instance lock";
        return false;
    }
    const DWORD self = GetCurrentProcessId();

    if (TryLock(lock)) {
        WritePid(self);
        g_lock = lock;
        return true;
    }

    // Another instance holds the lock. Its pid is written right after taking
    // the lock, so retry briefly in case it is just starting up.
    DWORD oldPid = 0;
    for (int i = 0; i < 10 && oldPid == 0; ++i) {
        oldPid = ReadPid();
        if (oldPid == 0) Sleep(50);
    }
    if (oldPid != 0 && oldPid != self) {
        HWND oldWindow = WindowOfProcess(oldPid, windowClass);
        if (oldWindow) PostMessageW(oldWindow, WM_CLOSE, 0, 0);
    }

    // Overwriting the pid file is the takeover signal. The old instance checks
    // it on its timer and closes itself; unlike window messages this also works
    // when the old instance is elevated (it may own the TUN adapter) and we are
    // not, because the file sits in the current user's AppData.
    WritePid(self);

    ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        if (TryLock(lock)) {
            WritePid(self);
            g_lock = lock;
            return true;
        }
        if (GetTickCount64() >= deadline) break;
        Sleep(50);
    }

    if (oldPid != 0 && oldPid != self && TerminatePid(oldPid)) {
        for (int i = 0; i < 40; ++i) {
            Sleep(50);
            if (TryLock(lock)) {
                WritePid(self);
                g_lock = lock;
                return true;
            }
        }
    }

    if (oldPid != 0 && oldPid != self) WritePid(oldPid);
    CloseHandle(lock);
    error = L"Another 32tun instance is running and did not close";
    return false;
}

bool StillInstanceOwner() {
    return ReadPid() == GetCurrentProcessId();
}
