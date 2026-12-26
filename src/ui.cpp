// Copyright (c) 2026 Greg

#include "ui.h"

// Common controls (ListView) and ShellExecuteW for the UAC relaunch.
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core.h"
#include "instance.h"
#include "ping.h"
#include "proxy.h"
#include "store.h"
#include "subscription.h"

namespace {

const wchar_t kWndClass[] = L"32tunMain";

// Child control ids, used both to create controls and to route WM_COMMAND.
enum : int {
    kIdUrl = 101,
    kIdAdd,
    kIdPing,
    kIdList,
    kIdToggle,
    kIdStatus,
    kIdTun,
    kIdSysProxy,
};

// Context menu commands, returned by TrackPopupMenu rather than WM_COMMAND.
enum : int {
    kMenuConnect = 1,
    kMenuPing,
    kMenuCopyLink,
    kMenuCopyAddress,
    kMenuDelete,
};

// kMsgFetchDone and kMsgPingDone carry heap results from the fetch and ping
// workers; the UI thread takes ownership and deletes them. kMsgAutoConnect is
// posted after WM_CREATE in the elevated relaunch (--connect), when the window
// is ready to start the core.
constexpr UINT kMsgFetchDone = WM_APP + 1;
constexpr UINT kMsgAutoConnect = WM_APP + 2;
constexpr UINT kMsgPingDone = WM_APP + 3;
constexpr UINT_PTR kTimerId = 1;

// TCP connect timeout for one server, same ballpark as ping's default.
constexpr int kPingTimeoutMs = 2000;

struct FetchResult {
    std::wstring error;
    std::vector<Server> servers;
};

struct PingResult {
    std::vector<int> ms;
    int index = -1; // -1 for the Ping button (all servers), otherwise one row
};

// Single window, so all UI state lives in one global. settings mirrors the
// saved config; servers/active are the authoritative in-memory copy.
struct App {
    HWND hwnd = nullptr;
    HWND edit = nullptr;
    HWND list = nullptr;
    HWND addBtn = nullptr;
    HWND pingBtn = nullptr;
    HWND toggleBtn = nullptr;
    HWND status = nullptr;
    HWND tunChk = nullptr;
    HWND proxyChk = nullptr;

    std::vector<Server> servers;
    int active = -1;
    Settings settings;
    bool fetching = false;
    bool pinging = false;
    bool running = false;
    bool closing = false;
    bool suppressSelect = false; // right-click highlights a row without switching to it
    std::thread worker;
    std::thread pingWorker;
    Core core;
};

App g;

// Pasted subscription links often come with trailing spaces or newlines.
std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

void SetStatus(const std::wstring& text) {
    SetWindowTextW(g.status, text.c_str());
}

void UpdateToggle() {
    SetWindowTextW(g.toggleBtn, g.running ? L"Disconnect" : L"Connect");
}

// TUN routes all traffic by itself, so the system proxy makes no sense next to
// it and is forced off and disabled. The handler for kIdSysProxy enforces the
// same rule in case the control is driven programmatically.
void SyncModeControls() {
    SendMessageW(g.tunChk, BM_SETCHECK, g.settings.tun ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g.proxyChk, BM_SETCHECK, g.settings.sysProxy ? BST_CHECKED : BST_UNCHECKED, 0);
    EnableWindow(g.proxyChk, !g.settings.tun);
}

std::wstring PingText(int ms) {
    if (ms < 0) return L"timeout";
    return std::to_wstring(ms) + L" ms";
}

// Rebuilds the whole list. LVM_INSERTITEM/LVM_SETITEMTEXT copy the strings
// during the call, so the temporary wide strings may die right after.
// Selecting the active row fires LVN_ITEMCHANGED, which ApplySelection ignores
// because the index does not change.
void PopulateList() {
    ListView_DeleteAllItems(g.list);
    for (size_t i = 0; i < g.servers.size(); ++i) {
        const Server& s = g.servers[i];
        std::wstring name = Utf8ToWide(s.name);
        std::wstring type = Utf8ToWide(s.type);
        std::wstring addr = Utf8ToWide(s.host) + L":" + std::to_wstring(s.port);

        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = name.data();
        ListView_InsertItem(g.list, &item);
        ListView_SetItemText(g.list, static_cast<int>(i), 1, type.data());
        ListView_SetItemText(g.list, static_cast<int>(i), 2, addr.data());
        if (s.ping != 0) {
            std::wstring ping = PingText(s.ping);
            ListView_SetItemText(g.list, static_cast<int>(i), 3, ping.data());
        }
    }
    if (g.active >= 0 && g.active < static_cast<int>(g.servers.size())) {
        ListView_SetItemState(g.list, g.active, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g.list, g.active, FALSE);
    }
}

// Stop the core first, then restore the system proxy: the proxy must never be
// left pointing at a port nobody listens on.
void StopCore() {
    g.core.Stop();
    DisableSystemProxy();
    g.running = false;
    UpdateToggle();
}

// Re-launches ourselves elevated with --connect. TUN devices cannot be created
// from a normal token, and the new instance is already elevated when it reads
// the saved settings, so it connects immediately. ShellExecute returns a value
// > 32 on success, <= 32 on failure (user cancelled UAC, no admin account).
bool LaunchElevated() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    HINSTANCE result = ShellExecuteW(nullptr, L"runas", path, L"--connect", nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

// (Re)starts sing-box with the current server and settings. Also called when
// the selection or mode changes while connected.
void StartCore() {
    if (g.running) StopCore();
    if (g.settings.tun && !IsElevated()) {
        SaveState(g.servers, g.active, g.settings);
        if (LaunchElevated())
            PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
        else
            SetStatus(L"Administrator rights are required for TUN mode");
        return;
    }

    std::wstring error;
    if (!g.core.Start(g.servers, g.active, g.settings.tun, error)) {
        g.running = false;
        UpdateToggle();
        SetStatus(error);
        return;
    }
    g.running = true;
    UpdateToggle();
    // System proxy is applied only after the core is up, so the port exists.
    bool proxyOk = !g.settings.sysProxy || EnableSystemProxy();
    if (!proxyOk)
        SetStatus(L"Connected, but system proxy failed to enable");
    else if (g.settings.tun)
        SetStatus(L"Connected, VPN is active");
    else
        SetStatus(L"Connected, proxy 127.0.0.1:" + std::to_wstring(Core::kProxyPort));
}

// Changing the server while connected restarts the core with a new selector
// default. Restarting is simpler and more predictable than switching through
// the Clash API, and a reconnect takes a fraction of a second.
void ApplySelection(int index) {
    if (index < 0 || index == g.active || index >= static_cast<int>(g.servers.size())) return;
    g.active = index;
    SaveState(g.servers, g.active, g.settings);
    if (g.running) StartCore();
}

// Input controls are off while either background job is running.
void UpdateBusy() {
    BOOL idle = !g.fetching && !g.pinging;
    EnableWindow(g.edit, idle);
    EnableWindow(g.addBtn, idle);
    EnableWindow(g.pingBtn, idle);
}

void OnAdd() {
    if (g.fetching || g.pinging) return;
    int len = GetWindowTextLengthW(g.edit);
    std::wstring url(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(g.edit, url.data(), len + 1);
    url.resize(static_cast<size_t>(len));
    url = TrimW(url);
    if (url.empty()) {
        SetStatus(L"Enter a subscription URL");
        return;
    }
    // A bare host is a common paste; panels are https by default.
    if (url.find(L"://") == std::wstring::npos) url = L"https://" + url;

    g.fetching = true;
    UpdateBusy();
    SetStatus(L"Loading subscription...");

    // WinHTTP blocks, so the fetch runs on a worker thread and reports back by
    // PostMessage. The UI thread stays responsive while the panel is slow.
    HWND hwnd = g.hwnd;
    g.worker = std::thread([hwnd, url]() {
        auto* result = new FetchResult;
        std::string body;
        result->error = FetchUrl(url, body);
        if (result->error.empty()) result->servers = ParseSubscription(body);
        PostMessageW(hwnd, kMsgFetchDone, 0, reinterpret_cast<LPARAM>(result));
    });
}

// Runs on the UI thread. Joins the finished worker before touching the list,
// and owns the posted result through unique_ptr so early returns cannot leak.
void OnFetchDone(FetchResult* raw) {
    std::unique_ptr<FetchResult> result(raw);
    if (g.worker.joinable()) g.worker.join();
    g.fetching = false;
    UpdateBusy();

    if (!result->error.empty()) {
        SetStatus(result->error);
        return;
    }
    if (result->servers.empty()) {
        SetStatus(L"No servers found in the subscription");
        return;
    }

    // Re-importing the same subscription must not duplicate rows: compare by the
    // original link, which is what we persist.
    int added = 0;
    for (Server& s : result->servers) {
        bool dup = std::any_of(g.servers.begin(), g.servers.end(),
                               [&](const Server& existing) { return existing.link == s.link; });
        if (!dup) {
            g.servers.push_back(std::move(s));
            ++added;
        }
    }
    if (added == 0) {
        SetStatus(L"No new servers");
        return;
    }
    if (g.active < 0) g.active = 0;
    SaveState(g.servers, g.active, g.settings);
    PopulateList();
    SetStatus(L"Added " + std::to_wstring(added) + L", total " + std::to_wstring(g.servers.size()));
}

void OnPing() {
    if (g.fetching || g.pinging) return;
    if (g.servers.empty()) {
        SetStatus(L"No servers to ping");
        return;
    }
    g.pinging = true;
    UpdateBusy();
    SetStatus(L"Pinging...");

    HWND hwnd = g.hwnd;
    // Snapshot: the worker only reads its own copy, no sharing with the UI thread.
    std::vector<Server> servers = g.servers;
    g.pingWorker = std::thread([hwnd, servers = std::move(servers)]() {
        auto* result = new PingResult;
        result->ms = PingServers(servers, kPingTimeoutMs);
        PostMessageW(hwnd, kMsgPingDone, 0, reinterpret_cast<LPARAM>(result));
    });
}

// Right-click "Ping" probes only the clicked server and writes the result
// back to the same row.
void OnPingAt(int index) {
    if (g.fetching || g.pinging) return;
    if (index < 0 || index >= static_cast<int>(g.servers.size())) return;
    g.pinging = true;
    UpdateBusy();
    SetStatus(L"Pinging...");

    HWND hwnd = g.hwnd;
    Server server = g.servers[index];
    g.pingWorker = std::thread([hwnd, server = std::move(server), index]() {
        auto* result = new PingResult;
        result->index = index;
        result->ms = PingServers({server}, kPingTimeoutMs);
        PostMessageW(hwnd, kMsgPingDone, 0, reinterpret_cast<LPARAM>(result));
    });
}

// Runs on the UI thread once every probe has finished. Results are written
// straight into column 3; servers keep them only until the next restart.
void OnPingDone(PingResult* raw) {
    std::unique_ptr<PingResult> result(raw);
    if (g.pingWorker.joinable()) g.pingWorker.join();
    g.pinging = false;
    UpdateBusy();
    if (result->index >= 0) {
        if (result->index >= static_cast<int>(g.servers.size()) || result->ms.size() != 1) return;
        int ms = result->ms[0];
        g.servers[result->index].ping = ms;
        std::wstring text = PingText(ms);
        ListView_SetItemText(g.list, result->index, 3, text.data());
        SetStatus(L"Ping: " + text);
        return;
    }
    if (result->ms.size() != g.servers.size()) return;

    int reachable = 0;
    for (size_t i = 0; i < g.servers.size(); ++i) {
        g.servers[i].ping = result->ms[i];
        if (result->ms[i] > 0) ++reachable;
        std::wstring text = PingText(result->ms[i]);
        ListView_SetItemText(g.list, static_cast<int>(i), 3, text.data());
    }
    SetStatus(L"Ping: " + std::to_wstring(reachable) + L" of " + std::to_wstring(g.servers.size()) +
              L" reachable");
}

void OnToggle() {
    if (g.running) {
        StopCore();
        SetStatus(L"Disconnected");
        return;
    }
    // The core config requires a valid selector default; refuse to start
    // without a selected server instead of letting sing-box fail later.
    if (g.active < 0 || g.active >= static_cast<int>(g.servers.size())) {
        SetStatus(L"Select a server");
        return;
    }
    StartCore();
}

void OnConnectAt(int index) {
    if (g.fetching || g.pinging) return;
    if (index < 0 || index >= static_cast<int>(g.servers.size())) return;
    if (index != g.active) ApplySelection(index);
    if (!g.running) StartCore();
}

bool CopyToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g.hwnd)) return false;
    EmptyClipboard();
    bool ok = false;
    SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

// Deleting the active server shifts the selection to the next one (or the last
// remaining row), so a running core is restarted with the new default.
void OnDeleteAt(int index) {
    if (g.fetching || g.pinging) return;
    if (index < 0 || index >= static_cast<int>(g.servers.size())) return;
    std::wstring name = Utf8ToWide(g.servers[index].name);
    std::wstring prompt = L"Delete \"" + name + L"\"?";
    if (MessageBoxW(g.hwnd, prompt.c_str(), L"32tun", MB_ICONQUESTION | MB_YESNO) != IDYES) return;

    bool wasActive = index == g.active;
    bool wasRunning = g.running;
    g.servers.erase(g.servers.begin() + index);
    if (index < g.active)
        --g.active;
    else if (wasActive && g.active >= static_cast<int>(g.servers.size()))
        g.active = static_cast<int>(g.servers.size()) - 1;

    SaveState(g.servers, g.active, g.settings);
    PopulateList();
    if (wasActive && wasRunning) {
        if (g.active < 0) {
            StopCore();
            SetStatus(L"Disconnected");
        } else {
            StartCore();
        }
    } else {
        SetStatus(L"Deleted, total " + std::to_wstring(g.servers.size()));
    }
}

// Right-click (or the context-menu key) on the server list. Selecting the row
// under the cursor must not switch the active server on its own; only the
// Connect command does that.
void OnListContext(LPARAM lParam) {
    POINT pt{};
    int index = -1;
    if (lParam == -1) {
        GetCursorPos(&pt);
        index = ListView_GetNextItem(g.list, -1, LVNI_SELECTED);
    } else {
        pt.x = static_cast<short>(LOWORD(lParam));
        pt.y = static_cast<short>(HIWORD(lParam));
        POINT client = pt;
        ScreenToClient(g.list, &client);
        LVHITTESTINFO hit{};
        hit.pt = client;
        index = ListView_SubItemHitTest(g.list, &hit);
    }
    if (index < 0 || index >= static_cast<int>(g.servers.size())) return;

    if (index != g.active) {
        g.suppressSelect = true;
        ListView_SetItemState(g.list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        g.suppressSelect = false;
    }

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuConnect, L"Connect");
    AppendMenuW(menu, MF_STRING, kMenuPing, L"Ping");
    AppendMenuW(menu, MF_STRING, kMenuCopyLink, L"Copy link");
    AppendMenuW(menu, MF_STRING, kMenuCopyAddress, L"Copy address");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuDelete, L"Delete");
    SetMenuDefaultItem(menu, kMenuConnect, FALSE);
    if (g.fetching || g.pinging) {
        EnableMenuItem(menu, kMenuConnect, MF_GRAYED);
        EnableMenuItem(menu, kMenuPing, MF_GRAYED);
        EnableMenuItem(menu, kMenuDelete, MF_GRAYED);
    }

    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.hwnd, nullptr);
    DestroyMenu(menu);

    const Server& s = g.servers[index];
    if (cmd == kMenuConnect) {
        OnConnectAt(index);
    } else if (cmd == kMenuPing) {
        OnPingAt(index);
    } else if (cmd == kMenuCopyLink) {
        SetStatus(CopyToClipboard(Utf8ToWide(s.link)) ? L"Link copied" : L"Clipboard is busy");
    } else if (cmd == kMenuCopyAddress) {
        std::wstring addr = Utf8ToWide(s.host) + L":" + std::to_wstring(s.port);
        SetStatus(CopyToClipboard(addr) ? L"Address copied" : L"Clipboard is busy");
    } else if (cmd == kMenuDelete) {
        OnDeleteAt(index);
    }
}

// Join the worker before DestroyWindow: it posts to g.hwnd when done, and the
// message target must still be a valid window. StopCore also restores the proxy.
void OnClose() {
    g.closing = true;
    if (g.worker.joinable()) g.worker.join();
    if (g.pingWorker.joinable()) g.pingWorker.join();
    StopCore();
    SaveState(g.servers, g.active, g.settings);
    DestroyWindow(g.hwnd);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g.hwnd = hwnd;
            HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            auto applyFont = [&](HWND h) { SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE); };

            g.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 12, 14,
                                     310, 24, hwnd, reinterpret_cast<HMENU>(kIdUrl), nullptr, nullptr);
            g.addBtn = CreateWindowExW(0, L"BUTTON", L"Add", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 330, 11, 100,
                                       28, hwnd, reinterpret_cast<HMENU>(kIdAdd), nullptr, nullptr);
            g.pingBtn = CreateWindowExW(0, L"BUTTON", L"Ping", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 440, 11, 108,
                                        28, hwnd, reinterpret_cast<HMENU>(kIdPing), nullptr, nullptr);
            g.list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                                     WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS |
                                         LVS_NOSORTHEADER,
                                     12, 50, 536, 290, hwnd, reinterpret_cast<HMENU>(kIdList), nullptr, nullptr);
            g.tunChk = CreateWindowExW(0, L"BUTTON", L"VPN mode (TUN)", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12,
                                       348, 170, 22, hwnd, reinterpret_cast<HMENU>(kIdTun), nullptr, nullptr);
            g.proxyChk = CreateWindowExW(0, L"BUTTON", L"System proxy", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                         190, 348, 170, 22, hwnd, reinterpret_cast<HMENU>(kIdSysProxy), nullptr,
                                         nullptr);
            g.toggleBtn = CreateWindowExW(0, L"BUTTON", L"Connect", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 12, 380,
                                          130, 28, hwnd, reinterpret_cast<HMENU>(kIdToggle), nullptr, nullptr);
            g.status = CreateWindowExW(0, L"STATIC", L"Disconnected", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 154,
                                       386, 394, 20, hwnd, reinterpret_cast<HMENU>(kIdStatus), nullptr, nullptr);

            applyFont(g.edit);
            applyFont(g.addBtn);
            applyFont(g.pingBtn);
            applyFont(g.list);
            applyFont(g.tunChk);
            applyFont(g.proxyChk);
            applyFont(g.toggleBtn);
            applyFont(g.status);

            // Full-row selection looks better with the comctl32 v6 manifest;
            // columns are fixed because the window is not resizable.
            ListView_SetExtendedListViewStyle(g.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            const wchar_t* headers[] = {L"Server", L"Type", L"Address", L"Ping"};
            int widths[] = {240, 60, 150, 75};
            for (int i = 0; i < 4; ++i) {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.pszText = const_cast<wchar_t*>(headers[i]);
                col.cx = widths[i];
                ListView_InsertColumn(g.list, i, &col);
            }

            // Undo a proxy left over from a killed previous run before loading
            // the saved settings, and sanitise old configs that had both modes on.
            RecoverSystemProxy();
            LoadState(g.servers, g.active, g.settings);
            if (g.settings.tun) g.settings.sysProxy = false;
            SyncModeControls();
            PopulateList();
            if (!g.servers.empty()) SetStatus(L"Servers: " + std::to_wstring(g.servers.size()));
            // Watch for the core dying on its own (bad config, port busy, TUN error)
            SetTimer(hwnd, kTimerId, 500, nullptr);
            // --connect comes from the elevated relaunch; post instead of calling
            // StartCore here because the window is not fully created yet.
            if (wcsstr(GetCommandLineW(), L"--connect")) PostMessageW(hwnd, kMsgAutoConnect, 0, 0);
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == kIdAdd) {
                OnAdd();
            } else if (id == kIdPing) {
                OnPing();
            } else if (id == kIdToggle) {
                OnToggle();
            } else if (id == kIdTun) {
                // Modes are exclusive: enabling TUN clears the system proxy option.
                // Restarting the core applies the new mode immediately.
                g.settings.tun = SendMessageW(g.tunChk, BM_GETCHECK, 0, 0) == BST_CHECKED;
                if (g.settings.tun) g.settings.sysProxy = false;
                SyncModeControls();
                SaveState(g.servers, g.active, g.settings);
                if (g.running) StartCore();
            } else if (id == kIdSysProxy) {
                if (g.settings.tun) {
                    SyncModeControls();
                    return 0;
                }
                g.settings.sysProxy = SendMessageW(g.proxyChk, BM_GETCHECK, 0, 0) == BST_CHECKED;
                SaveState(g.servers, g.active, g.settings);
                if (g.running) {
                    if (g.settings.sysProxy) {
                        if (!EnableSystemProxy()) SetStatus(L"Failed to enable system proxy");
                    } else {
                        DisableSystemProxy();
                    }
                }
            }
            return 0;
        }
        case WM_NOTIFY: {
            // Act only on a newly selected row; every state change (focus,
            // redraw) sends LVN_ITEMCHANGED too.
            auto* hdr = reinterpret_cast<NMHDR*>(lParam);
            if (hdr->hwndFrom == g.list && hdr->code == LVN_ITEMCHANGED) {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if (!g.suppressSelect && (nmlv->uChanged & LVIF_STATE) && (nmlv->uNewState & LVIS_SELECTED) &&
                    !(nmlv->uOldState & LVIS_SELECTED))
                    ApplySelection(nmlv->iItem);
            }
            return 0;
        }
        case WM_CONTEXTMENU:
            if (reinterpret_cast<HWND>(wParam) == g.list) OnListContext(lParam);
            return 0;
        case kMsgFetchDone:
            OnFetchDone(reinterpret_cast<FetchResult*>(lParam));
            return 0;
        case kMsgPingDone:
            OnPingDone(reinterpret_cast<PingResult*>(lParam));
            return 0;
        case kMsgAutoConnect:
            if (g.active >= 0 && g.active < static_cast<int>(g.servers.size())) StartCore();
            return 0;
        case WM_TIMER: {
            // A newly launched instance claims the pid file; close down so it
            // can take over (this path also works from a non-elevated new
            // instance while we are elevated).
            if (!g.closing && !StillInstanceOwner()) {
                g.closing = true;
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            // The core can exit without us asking (invalid server, tun failure);
            // notice it, roll the proxy back and show a status instead of a
            // button stuck on "Disconnect".
            bool nowRunning = g.core.Running();
            if (nowRunning != g.running) {
                g.running = nowRunning;
                UpdateToggle();
                if (!nowRunning) {
                    DisableSystemProxy();
                    SetStatus(L"Core stopped");
                }
            }
            return 0;
        }
        case WM_CLOSE:
            OnClose();
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerId);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int RunUi(HINSTANCE instance, int showCmd) {
    std::wstring instanceError;
    if (!TakeSingleInstance(kWndClass, instanceError)) {
        MessageBoxW(nullptr, instanceError.c_str(), L"32tun", MB_ICONWARNING);
        return 1;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                              GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kWndClass;
    if (!RegisterClassExW(&wc)) return 1;

    // Fixed-size window: no WS_THICKFRAME, so control coordinates below never
    // have to be laid out again. The rect is the client area; AdjustWindowRectEx
    // adds the caption and borders, then the window is centred on the screen.
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{0, 0, 560, 420};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(0, kWndClass, L"32tun", style, std::max(0, (screenW - w) / 2),
                                std::max(0, (screenH - h) / 2), w, h, nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, showCmd);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
