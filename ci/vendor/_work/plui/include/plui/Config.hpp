// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Config.hpp —— 设置项：一份声明、一处落地、一处持久化
//
// 背景（实测）：启动器的 Mod Menu **只显示与回调，不保存任何值**（2026-11-14 战斗辅助实测：
// 重开后不回放 onConfigChanged，launcher 数据目录里也没有对应记录）。所以持久化必须模组自己做。
// 三个 mod 之前各写一套（战斗辅助 autoaim.cfg、自动补货 autorestock.cfg、碰撞箱无持久化），
// kit 统一成：Store（k=v 文件）+ Setting（声明）+ bind()（把声明接到 ModMenu 并把改动写回）。
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pl/ModMenu.hpp>

namespace plui::config {

// ---------------------------------------------------------------------------
// key=value 文件存储（保留插入顺序，写回时整份重写）
// ---------------------------------------------------------------------------
class Store {
public:
    explicit Store(std::string path) : m_path(std::move(path)) {}

    bool load();
    bool save();
    void flush();                     // 只有脏了才写
    [[nodiscard]] bool dirty() const { return m_dirty; }
    [[nodiscard]] const std::string &path() const { return m_path; }

    [[nodiscard]] std::string get(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] int getInt(std::string_view key, int fallback = 0) const;
    [[nodiscard]] float getFloat(std::string_view key, float fallback = 0.0f) const;
    [[nodiscard]] bool getBool(std::string_view key, bool fallback = false) const;

    void set(std::string_view key, std::string_view value);
    void setInt(std::string_view key, int value);
    void setFloat(std::string_view key, float value);
    void setBool(std::string_view key, bool value);
    // 首次运行时铺默认值（已存在则不覆盖）
    void setIfMissing(std::string_view key, std::string_view value);

    [[nodiscard]] size_t size() const { return m_items.size(); }

private:
    std::string m_path;
    std::vector<std::pair<std::string, std::string>> m_items;
    bool m_dirty{false};
};

// ---------------------------------------------------------------------------
// 设置项声明
// ---------------------------------------------------------------------------
struct Setting {
    std::string key;
    std::string label;
    pl::modmenu::ConfigType type{pl::modmenu::ConfigType::Toggle};
    std::string def;
    std::string minValue;
    std::string maxValue;
    std::string dependsOn;
};

using ApplyFn = std::function<void(std::string_view key, std::string_view value)>;

// 把设置项声明装进 ModuleBuilder，并接好 onConfigChanged：
//   value → Store.set → Store.flush → ApplyFn（宿主唯一落地入口）
void bind(pl::modmenu::ModuleBuilder &builder, const std::vector<Setting> &settings,
          Store &store, ApplyFn apply);

// 便捷：把 store 里的值回放到 apply（启动时调用一次，恢复上次设置）
void replay(const std::vector<Setting> &settings, Store &store, ApplyFn apply);

} // namespace plui::config
