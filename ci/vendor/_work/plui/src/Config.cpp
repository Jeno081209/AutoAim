// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Config.hpp"

#include <cstdlib>
#include <cstring>

#include "plui/Log.hpp"

namespace plui::config {
namespace {

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    size_t start = 0;
    while (start < s.size() && s[start] == ' ') ++start;
    return s.substr(start);
}

} // namespace

bool Store::load() {
    m_items.clear();
    m_dirty = false;
    FILE *f = fopen(m_path.c_str(), "r");
    if (!f) return false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        const auto eq = s.find('=');
        if (eq == std::string::npos) continue;
        m_items.emplace_back(trim(s.substr(0, eq)), trim(s.substr(eq + 1)));
    }
    fclose(f);
    return true;
}

bool Store::save() {
    FILE *f = fopen(m_path.c_str(), "w");
    if (!f) {
        logf('W', "[cfg] cannot write %s", m_path.c_str());
        return false;
    }
    for (const auto &[key, value] : m_items) fprintf(f, "%s=%s\n", key.c_str(), value.c_str());
    fclose(f);
    m_dirty = false;
    return true;
}

void Store::flush() {
    if (m_dirty) save();
}

std::string Store::get(std::string_view key, std::string_view fallback) const {
    for (const auto &[k, v] : m_items) {
        if (k == key) return v;
    }
    return std::string(fallback);
}

int Store::getInt(std::string_view key, int fallback) const {
    const std::string v = get(key);
    return v.empty() ? fallback : std::atoi(v.c_str());
}

float Store::getFloat(std::string_view key, float fallback) const {
    const std::string v = get(key);
    return v.empty() ? fallback : std::strtof(v.c_str(), nullptr);
}

bool Store::getBool(std::string_view key, bool fallback) const {
    const std::string v = get(key);
    if (v.empty()) return fallback;
    return !(v == "0" || v == "false" || v == "off");
}

void Store::set(std::string_view key, std::string_view value) {
    for (auto &[k, v] : m_items) {
        if (k == key) {
            if (v != value) {
                v.assign(value);
                m_dirty = true;
            }
            return;
        }
    }
    m_items.emplace_back(std::string(key), std::string(value));
    m_dirty = true;
}

void Store::setInt(std::string_view key, int value) { set(key, std::to_string(value)); }
void Store::setFloat(std::string_view key, float value) { set(key, std::to_string(value)); }
void Store::setBool(std::string_view key, bool value) { set(key, value ? "1" : "0"); }

void Store::setIfMissing(std::string_view key, std::string_view value) {
    if (get(key).empty()) set(key, value);
}

void bind(pl::modmenu::ModuleBuilder &builder, const std::vector<Setting> &settings, Store &store,
          ApplyFn apply) {
    for (const auto &s : settings) {
        builder.config(s.key, s.label, s.type, s.def, s.minValue, s.maxValue, s.dependsOn);
        store.setIfMissing(s.key, s.def);
    }
    store.flush();
    builder.onConfigChanged([&store, apply = std::move(apply)](std::string_view, std::string_view key,
                                                              std::string_view value) {
        store.set(key, value);
        store.flush();
        if (apply) apply(key, value);
    });
}

void replay(const std::vector<Setting> &settings, Store &store, ApplyFn apply) {
    for (const auto &s : settings) {
        const std::string value = store.get(s.key, s.def);
        if (apply) apply(s.key, value);
    }
}

} // namespace plui::config
