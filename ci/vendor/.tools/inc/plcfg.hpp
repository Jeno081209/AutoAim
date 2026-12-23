#pragma once

// plcfg.hpp — 模组自用的小型配置存储（key=value 文本，原子落盘）。
//
// 背景：启动器的 Mod Menu 只负责"显示 + 回调"，不会保存任何值，也不会在启动时
// 回放。所以持久化必须模组自己做。这里把 2026-11-14 战斗辅助里验证过的做法
// （整份重写 + 启动回放 + 菜单默认值取自存档）收成一份公共实现，避免每个模组
// 各写一套。
//
// 用法（单一状态源）：
//   1. load() 时 open(<mod root>/<mod>.cfg)，再 forEach() 把存档值灌进全局变量；
//   2. 注册菜单项时 defaultValue 用 get(...)，界面显示才和实际一致；
//   3. 菜单回调 / 悬浮按钮 / 快捷键，所有改动都走同一个 applySetting()，
//      它负责改变量 + set() 落盘，不允许第二处写文件。
//
// 写盘是"临时文件 + rename"，避免进程内被杀时留下半截 cfg。

#include <cstdio>
#include <cstring>

#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include <unistd.h>

namespace pl::cfg {

class Store {
public:
    void open(std::string path) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_path = std::move(path);
        m_map.clear();
        FILE *f = std::fopen(m_path.c_str(), "r");
        if (!f) return;
        char line[512];
        while (std::fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            const auto eq = s.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            m_map[s.substr(0, eq)] = s.substr(eq + 1);
        }
        std::fclose(f);
    }

    [[nodiscard]] std::string get(std::string_view key, std::string_view def) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_map.find(std::string(key));
        return it == m_map.end() ? std::string(def) : it->second;
    }

    [[nodiscard]] bool on(std::string_view key, bool def) const {
        const std::string v = get(key, def ? "1" : "0");
        return v == "1" || v == "true";
    }

    // 写入并立即落盘；返回值 = 值是否真的变了（避免每帧拖拽都重写文件）。
    bool set(std::string_view key, std::string_view value) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::string k(key);
        const std::string v(value);
        const auto it = m_map.find(k);
        if (it != m_map.end() && it->second == v) return false;
        m_map[k] = v;
        saveLocked();
        return true;
    }

    template <class F>
    void forEach(F &&fn) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &kv : m_map) fn(kv.first, kv.second);
    }

    [[nodiscard]] bool empty() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_map.empty();
    }

    [[nodiscard]] const std::string &path() const { return m_path; }

private:
    void saveLocked() const {
        if (m_path.empty()) return;
        const std::string tmp = m_path + ".tmp";
        FILE *f = std::fopen(tmp.c_str(), "w");
        if (!f) return;
        for (const auto &kv : m_map) std::fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
        std::fclose(f);
        ::rename(tmp.c_str(), m_path.c_str());
    }

    std::string m_path;
    std::map<std::string, std::string> m_map;
    mutable std::mutex m_mutex;
};

} // namespace pl::cfg
