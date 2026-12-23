#pragma once
// 地址判据唯一真源（所有 mod 共用；-I"$WS/.tools/inc" + #include <pladdr.hpp>）
//
// 2026-11-17 / 11-19 两起静默失效的根因都是"固定地址窗口"（0x7000000000..0x8000000000）。
// 这里一律以 /proc/self/maps 为准：可读性 = 落在某条 'r' 映射里；模块范围 = 库名含
// libminecraftpe.so 的所有映射的最小 start..最大 end。无 dl_iterate_phdr、无锚点、无全局状态。
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace pladdr {
namespace detail {

struct Range { std::uintptr_t lo, hi; };

// 所有可读映射（2 秒缓存）
inline std::vector<Range> &mem() {
    static std::vector<Range> v;
    static std::chrono::steady_clock::time_point stamp{};
    const auto now = std::chrono::steady_clock::now();
    if (!v.empty() &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - stamp).count() < 2000)
        return v;
    stamp = now;
    v.clear();
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return v;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        char perms[8] = {};
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perms) != 3 || perms[0] != 'r') continue;
        v.push_back({static_cast<std::uintptr_t>(a), static_cast<std::uintptr_t>(b)});
    }
    fclose(f);
    std::sort(v.begin(), v.end(), [](const Range &x, const Range &y) { return x.lo < y.lo; });
    return v;
}

// libminecraftpe.so 的总跨度（首次调用算好）
inline const Range &game() {
    static Range r{0, 0};
    if (r.hi) return r;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return r;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (!std::strstr(line, "libminecraftpe.so")) continue;
        unsigned long a = 0, b = 0;
        if (sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
        const auto lo = static_cast<std::uintptr_t>(a), hi = static_cast<std::uintptr_t>(b);
        if (!r.lo || lo < r.lo) r.lo = lo;
        if (hi > r.hi) r.hi = hi;
    }
    fclose(f);
    return r;
}

inline std::uintptr_t untag(const void *p) {
    return reinterpret_cast<std::uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
}

} // namespace detail

// p（可带 tag）指向的地址是否落在某条可读映射里，且 len 字节不越界
inline bool readable(const void *p, std::size_t len = 8) {
    const auto a = detail::untag(p);
    if (!a || a + len < a) return false;
    const auto &v = detail::mem();
    if (v.empty()) return false;
    auto it = std::upper_bound(v.begin(), v.end(), a,
                               [](std::uintptr_t x, const detail::Range &r) { return x < r.lo; });
    if (it == v.begin()) return false;
    const auto &r = *(it - 1);
    return a >= r.lo && a + len <= r.hi;
}

inline std::uintptr_t base() { return detail::game().lo; }
inline std::uintptr_t end() { return detail::game().hi; }

inline bool inModule(const void *p) {
    const auto a = detail::untag(p);
    const auto &r = detail::game();
    return r.hi != 0 && a >= r.lo && a < r.hi;
}

} // namespace pladdr
