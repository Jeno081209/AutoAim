// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// AutoAim 的 preloader 生命周期入口。
// PL_REGISTER_MOD 会导出 PLGetModRegistration —— 本 mod 唯一的导出符号（自检要求）。

#include <pl/Mod.hpp>

#include "AutoAim.hpp"

namespace {

class AutoAimMod {
public:
    static AutoAimMod &instance() {
        static AutoAimMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext &context) {
        return autoaim::AutoAim::instance().load(context);
    }

    bool enable(pl::mod::ModContext &context) {
        return autoaim::AutoAim::instance().enable(context);
    }

    bool disable(pl::mod::ModContext &context) {
        return autoaim::AutoAim::instance().disable(context);
    }

    bool unload(pl::mod::ModContext &context) {
        return autoaim::AutoAim::instance().unload(context);
    }
};

} // namespace

PL_REGISTER_MOD(AutoAimMod, AutoAimMod::instance())
