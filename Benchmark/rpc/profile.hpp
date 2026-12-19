#pragma once

// 仅由 profile.py 插入独立构建副本。每个进程只跑一组负载，最后一条请求结束后写一次。
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <string>

namespace rpc_profile
{
enum stage
{
    prepare, encode, socket_setup, resolve, tcp, tls, send, receive, parse, route, release,
    call, // 客户端 async_send 总时长，包含 encode 至 parse；报表仅显示未归入这些阶段的余量
    stages
};
inline std::atomic<long long> elapsed[stages]{}, hits[stages]{};

struct timer
{
    using clock = std::chrono::steady_clock;
    clock::time_point start = clock::now();
    void reset() { start = clock::now(); }
    void step(stage id)
    {
        const auto now = clock::now();
        elapsed[id].fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count(),
                              std::memory_order_relaxed);
        hits[id].fetch_add(1, std::memory_order_relaxed);
        start = now;
    }
};

inline void complete(const char *side)
{
    static const char *dir = std::getenv("PZ_RPC_PROFILE_DIR");
    static const char *count = std::getenv("PZ_RPC_PROFILE_COUNT");
    static const auto target = count ? std::stoll(count) : 0;
    if (!dir || target <= 0)
        throw std::runtime_error("Set PZ_RPC_PROFILE_DIR and PZ_RPC_PROFILE_COUNT (including warmup)");
    static std::atomic<long long> completed{};
    if (++completed != target)
        return;

    static constexpr const char *names[] = {
        "prepare", "encode", "socket_setup", "resolve", "tcp", "tls", "send", "receive", "parse", "route", "release", "other"
    };
    static_assert(sizeof(names) / sizeof(*names) == stages);
    long long total = 0;
    for (int i = 0; i < call; ++i)
        total += elapsed[i];
    if (hits[call])
    {
        const long long wall = elapsed[prepare] + elapsed[call] + elapsed[release];
        if (total > wall || hits[call] != target)
            throw std::runtime_error("Overlapping RPC stages or incomplete profile");
        elapsed[call] = wall - total;
        total = wall;
    }

    std::filesystem::create_directories(dir);
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(std::filesystem::path(dir) / (std::string(side) + ".csv"));
    out << "side,requests,stage,calls,ns,total_ns,us_per_request,percent\n" << std::fixed << std::setprecision(4);
    for (int i = 0; i < stages; ++i)
    {
        if (hits[i])
            out << side << ',' << target << ',' << names[i] << ',' << hits[i] << ',' << elapsed[i] << ',' << total
                << ',' << elapsed[i] / 1000.0 / target << ',' << elapsed[i] * 100.0 / total << '\n';
    }
    out.close();
}
}// namespace rpc_profile
