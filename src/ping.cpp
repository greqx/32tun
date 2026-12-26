// Copyright (c) 2026 Greg

#include "ping.h"

// winsock2.h must come before windows.h
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace {

// One probe: resolve, then try each address with a non-blocking connect so the
// timeout is actually enforceable. Time includes DNS resolution, like `ping`.
int PingOne(const Server& s, int timeoutMs) {
    if (s.host.empty() || s.port <= 0 || s.port > 65535) return -1;
    using clock = std::chrono::steady_clock;
    auto start = clock::now();
    auto deadline = start + std::chrono::milliseconds(timeoutMs);

    // MinGW's getaddrinfo is the narrow variant; hosts are ASCII punycode here.
    std::string port = std::to_string(s.port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(s.host.c_str(), port.c_str(), &hints, &list) != 0 || !list) return -1;

    int result = -1;
    for (addrinfo* ai = list; ai; ai = ai->ai_next) {
        auto remaining = [&]() {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
            return ms > 0 ? static_cast<int>(ms) : 0;
        };
        if (remaining() == 0) break;

        SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        u_long nonBlocking = 1;
        ioctlsocket(sock, FIONBIO, &nonBlocking);

        int rc = connect(sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc != 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(sock, &writable);
            timeval tv{};
            int left = remaining();
            tv.tv_sec = left / 1000;
            tv.tv_usec = (left % 1000) * 1000;
            rc = select(0, nullptr, &writable, nullptr, &tv);
            if (rc > 0) {
                int soError = 0;
                int len = sizeof(soError);
                getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &len);
                rc = soError == 0 ? 0 : -1;
            } else {
                rc = -1;
            }
        } else if (rc != 0) {
            rc = -1;
        }
        closesocket(sock);

        if (rc == 0) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count();
            result = static_cast<int>(std::max<long long>(1, ms));
            break;
        }
    }
    freeaddrinfo(list);
    return result;
}

} // namespace

std::vector<int> PingServers(const std::vector<Server>& servers, int timeoutMs) {
    std::vector<int> results(servers.size(), -1);
    if (servers.empty()) return results;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return results;

    // A few probes at a time: enough parallelism for big subscriptions without
    // creating a thread per server.
    const size_t kWorkers = std::min<size_t>(8, servers.size());
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (size_t w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                size_t i = next.fetch_add(1);
                if (i >= servers.size()) break;
                results[i] = PingOne(servers[i], timeoutMs);
            }
        });
    }
    for (std::thread& t : workers) t.join();

    WSACleanup();
    return results;
}
