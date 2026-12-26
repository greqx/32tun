// Copyright (c) 2026 Greg

#pragma once

#include <vector>

#include "subscription.h"

// TCP connect time to each server's host:port, in milliseconds, or -1 when the
// connection is not established within timeoutMs. Runs a handful of probes in
// parallel; order matches the input vector.
std::vector<int> PingServers(const std::vector<Server>& servers, int timeoutMs);
