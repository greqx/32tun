// Copyright (c) 2026 Greg

#pragma once

#include <string>

// Makes sure only one 32tun is running: takes the instance lock, and if another
// instance holds it, asks that instance to close and waits for it. Returns false
// with an error when the old instance refuses to exit.
bool TakeSingleInstance(const wchar_t* windowClass, std::wstring& error);

// Polled by the running instance: false once another instance has claimed the
// pid file, which is the signal to close gracefully.
bool StillInstanceOwner();
