// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Conflict.hpp"

#include <dlfcn.h>

#include <cstring>
#include <string>

#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include "plui/Log.hpp"

namespace plui::conflict {
namespace {

const char *baseName(const char *path) {
    if (!path) return "";
    const char *slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}

} // namespace

uintptr_t resolveFirst(std::string_view name, std::span<const char *const> patterns,
                       std::string_view module, int *which) {
    for (size_t i = 0; i < patterns.size(); ++i) {
        if (!patterns[i] || !patterns[i][0]) continue;
        const uintptr_t address =
            pl::memory::resolveSignature(patterns[i], std::string(module));
        if (address) {
            if (which) *which = static_cast<int>(i);
            logf('I', "[sig] %-28s anchor#%zu -> 0x%llx", std::string(name).c_str(), i,
                 static_cast<unsigned long long>(address));
            return address;
        }
    }
    if (which) *which = -1;
    logf('E', "[sig] %-28s NO ANCHOR MATCHED (%zu tried)", std::string(name).c_str(),
         patterns.size());
    return 0;
}

bool inModule(const void *address, std::string_view module) {
    if (!address) return false;
    Dl_info info{};
    if (!dladdr(address, &info) || !info.dli_fname) return false;
    return std::string_view(baseName(info.dli_fname)).find(module) != std::string_view::npos;
}

bool installHook(void *target, void *detour, void **original, int priority,
                 std::string_view what) {
    const std::string name(what);
    if (!target || !detour || !original) {
        logf('E', "[hook] %s: null argument", name.c_str());
        return false;
    }
    if (!inModule(target, "libminecraftpe.so")) {
        // 跳野地址/数据段进过两次崩溃；宁可功能不生效也不装。
        logf('E', "[hook] %s: target %p is NOT inside libminecraftpe.so - refused",
             name.c_str(), target);
        return false;
    }
    const int rc = pl::memory::hook(target, detour, original,
                                    static_cast<pl::memory::HookPriority>(priority));
    if (rc != 0) {
        logf('W', "[hook] %s: install failed rc=%d", name.c_str(), rc);
        *original = nullptr;
        return false;
    }
    logf('I', "[hook] %s: installed (priority=%d)", name.c_str(), priority);
    return true;
}

} // namespace plui::conflict
