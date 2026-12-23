// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Draw.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <span>

#include "plui/Log.hpp"

namespace plui::draw {
namespace {

using pl::modmenu::DrawCommandType;

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

Command make(DrawCommandType type, Rect r, Color c) {
    Command d{};
    d.type = type;
    d.x = r.x;
    d.y = r.y;
    d.w = r.w;
    d.h = r.h;
    d.color = c.argb;
    return d;
}

bool finite(float v) { return std::isfinite(v); }

} // namespace

void Frame::clear() { m_cmds.clear(); }

void Frame::rect(Rect r, Color c) { m_cmds.push_back(make(DrawCommandType::RectFilled, r, c)); }

void Frame::roundedRect(Rect r, float radiusPx, Color c) {
    if (!r.valid()) return;
    const float minSide = std::min(r.w, r.h);
    const float radius = std::clamp(radiusPx, 0.0f, minSide * 0.5f);
    if (radius <= 0.5f) {
        rect(r, c);
        return;
    }
    // 两条互相覆盖的内缩矩形：视觉上等价于圆角（三个 mod 都在用这个做法）
    const float inset = radius * 0.5f;
    rect(Rect{r.x + inset, r.y, r.w - inset * 2.0f, r.h}, c);
    rect(Rect{r.x, r.y + inset, r.w, r.h - inset * 2.0f}, c);
}

void Frame::outline(Rect r, float thickness, Color c) {
    if (!r.valid() || thickness <= 0.0f) return;
    rect(Rect{r.x, r.y, r.w, thickness}, c);                          // 上
    rect(Rect{r.x, r.bottom() - thickness, r.w, thickness}, c);       // 下
    rect(Rect{r.x, r.y, thickness, r.h}, c);                          // 左
    rect(Rect{r.right() - thickness, r.y, thickness, r.h}, c);        // 右
}

void Frame::circle(float cx, float cy, float radius, Color c) {
    if (radius <= 0.0f) return;
    Command d = make(DrawCommandType::CircleFilled,
                     Rect{cx - radius, cy - radius, radius * 2.0f, radius * 2.0f}, c);
    m_cmds.push_back(d);
}

void Frame::line(float x1, float y1, float x2, float y2, float thickness, Color c) {
    Command d{};
    d.type = DrawCommandType::Line;
    d.x = x1;
    d.y = y1;
    d.x3 = x2;
    d.y3 = y2;
    d.w = thickness;
    d.color = c.argb;
    m_cmds.push_back(d);
}

void Frame::image(std::string_view imageId, Rect r, Color tint) {
    if (imageId.empty() || !r.valid()) return;
    Command d = make(DrawCommandType::Image, r, tint);
    d.imageId.assign(imageId);
    m_cmds.push_back(d);
}

void Frame::text(std::string_view text, float x, float y, float size, Color c,
                 std::string_view fontId) {
    if (text.empty()) return;
    Command d{};
    d.type = DrawCommandType::Text;
    d.x = x;
    d.y = y;
    d.size = size;
    d.color = c.argb;
    d.text.assign(text);
    d.fontId.assign(fontId);
    m_cmds.push_back(d);
}

void Frame::progress(Rect track, float t, Color fg, Color bg, bool vertical) {
    if (!track.valid()) return;
    t = std::clamp(t, 0.0f, 1.0f);
    rect(track, bg);
    if (t <= 0.0f) return;
    if (vertical) {
        const float h = track.h * t;
        rect(Rect{track.x, track.bottom() - h, track.w, h}, fg);
    } else {
        rect(Rect{track.x, track.y, track.w * t, track.h}, fg);
    }
}

void Frame::sevenSeg(int value, float x, float y, float digitH, Color c) {
    // 七段数码管：每段是一个矩形。digitH 为数字高度，宽度按 0.6 比例。
    const float w = digitH * 0.6f;
    const float th = std::max(1.0f, digitH * 0.12f);
    const float gap = digitH * 0.16f;
    bool neg = value < 0;
    long long v = neg ? -static_cast<long long>(value) : value;
    if (v == 0) {
        // 单段 0
    }
    // 拆位
    int digits[12];
    int n = 0;
    while (v > 0 && n < 12) {
        digits[n++] = static_cast<int>(v % 10);
        v /= 10;
    }
    if (n == 0) digits[n++] = 0;
    float cx = x;
    if (neg) {
        rect(Rect{cx + th, y + digitH * 0.5f - th * 0.5f, w * 0.6f, th}, c);
        cx += w * 0.8f + gap;
    }
    for (int i = n - 1; i >= 0; --i) {
        const int d = digits[i];
        // 段位定义（与常见七段一致）
        static const bool seg[10][7] = {
            {1, 1, 1, 1, 1, 1, 0}, {0, 1, 1, 0, 0, 0, 0}, {1, 1, 0, 1, 1, 0, 1},
            {1, 1, 1, 1, 0, 0, 1}, {0, 1, 1, 0, 0, 1, 1}, {1, 0, 1, 1, 0, 1, 1},
            {1, 0, 1, 1, 1, 1, 1}, {1, 1, 1, 0, 0, 0, 0}, {1, 1, 1, 1, 1, 1, 1},
            {1, 1, 1, 1, 0, 1, 1},
        };
        const bool *s = seg[d];
        const float hh = digitH * 0.5f;
        if (s[0]) rect(Rect{cx + th, y, w - th * 2.0f, th}, c);                        // 上
        if (s[1]) rect(Rect{cx + w - th, y + th, th, hh - th * 1.5f}, c);              // 右上
        if (s[2]) rect(Rect{cx + w - th, y + hh + th * 0.5f, th, hh - th * 1.5f}, c);  // 右下
        if (s[3]) rect(Rect{cx + th, y + digitH - th, w - th * 2.0f, th}, c);          // 下
        if (s[4]) rect(Rect{cx, y + hh + th * 0.5f, th, hh - th * 1.5f}, c);           // 左下
        if (s[5]) rect(Rect{cx, y + th, th, hh - th * 1.5f}, c);                        // 左上
        if (s[6]) rect(Rect{cx + th, y + hh - th * 0.5f, w - th * 2.0f, th}, c);       // 中
        cx += w + gap;
    }
}

// ---------------------------------------------------------------------------
uint64_t hashCommands(const std::vector<Command> &cmds) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    auto mix = [&h](const void *data, size_t len) {
        const auto *p = static_cast<const unsigned char *>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
    };
    auto mixF = [&h](float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        h ^= bits;
        h *= 1099511628211ull;
    };
    for (const auto &c : cmds) {
        const int type = static_cast<int>(c.type);
        mix(&type, sizeof(type));
        mixF(c.x); mixF(c.y); mixF(c.w); mixF(c.h); mixF(c.x3); mixF(c.y3);
        mixF(c.size);
        mix(&c.color, sizeof(c.color));
        mix(c.text.data(), c.text.size());
        mix(c.imageId.data(), c.imageId.size());
        mix(c.fontId.data(), c.fontId.size());
    }
    return h;
}

size_t sanitize(std::vector<Command> &cmds) {
    size_t dropped = 0;
    size_t keep = 0;
    for (size_t i = 0; i < cmds.size(); ++i) {
        const auto &c = cmds[i];
        bool ok = finite(c.x) && finite(c.y) && finite(c.w) && finite(c.h) &&
                  finite(c.x3) && finite(c.y3) && finite(c.size);
        // 尺寸必须为正（Text/Line 的 w/h 语义不同，不做此检查）
        if (ok && c.type != DrawCommandType::Text && c.type != DrawCommandType::Line) {
            ok = c.w >= 0.0f && c.h >= 0.0f;
        }
        if (ok) {
            if (keep != i) cmds[keep] = std::move(cmds[i]);
            ++keep;
        } else {
            ++dropped;
        }
    }
    cmds.resize(keep);
    // 命令数上限：启动器对单模块命令数有校验（"Rejected draw commands … invalid count"），
    // 这里保守截断，避免整批被扔。
    constexpr size_t kMaxCommands = 512;
    if (cmds.size() > kMaxCommands) {
        dropped += cmds.size() - kMaxCommands;
        cmds.resize(kMaxCommands);
    }
    return dropped;
}

// ---------------------------------------------------------------------------
Surface::Surface(std::string moduleId) : m_moduleId(std::move(moduleId)) {}

void Surface::submit(Frame &frame) {
    auto &cmds = frame.commands();
    const size_t dropped = sanitize(cmds);
    m_stats.sanitized += dropped;
    m_stats.dropped += dropped;
    if (dropped) {
        logf('W', "[draw] %s: %zu command(s) dropped (non-finite/oversize)", m_moduleId.c_str(),
             dropped);
    }

    const uint64_t hash = hashCommands(cmds);
    const long long now = nowMs();
    const bool changed = hash != m_lastHash;
    const bool refreshDue = (now - m_lastSubmitMs) >= m_refreshMs;
    const bool forced = m_force.exchange(false, std::memory_order_relaxed);
    if (!changed && !refreshDue && !forced) {
        ++m_stats.skipped;
        return;
    }
    if (!m_registered) {
        // 注册失败还在这里画 = 永远不会显示；只报一次，避免刷屏。
        static bool warned = false;
        if (!warned) {
            warned = true;
            logf('E', "[draw] module '%s' was not registered; its overlay will never show",
                 m_moduleId.c_str());
        }
    }
    pl::modmenu::submitDrawCommands(m_moduleId,
                                    std::span<const Command>(cmds.data(), cmds.size()));
    ++m_stats.submitted;
    m_stats.lastCount = cmds.size();
    m_lastHash = hash;
    m_lastSubmitMs = now;
}

void Surface::hide() {
    static const Command kNone{};
    pl::modmenu::submitDrawCommands(m_moduleId, std::span<const Command>(&kNone, 0));
    m_force.store(true, std::memory_order_relaxed);
    m_lastHash = 0;
    ++m_stats.submitted;
    m_stats.lastCount = 0;
}

} // namespace plui::draw
