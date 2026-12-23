// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#pragma once

#include <pl/Mod.hpp>

namespace autoaim {

// AutoAim：玩家攻击时把朝向对准最近的实体，并让这一刀落在它身上。
// 目标版本：MC Bedrock 1.26.60.04 / arm64-v8a。
class AutoAim {
public:
    static AutoAim &instance();

    bool load(pl::mod::ModContext &context);
    bool enable(pl::mod::ModContext &context);
    bool disable(pl::mod::ModContext &context);
    bool unload(pl::mod::ModContext &context);

private:
    AutoAim() = default;
};

} // namespace autoaim
