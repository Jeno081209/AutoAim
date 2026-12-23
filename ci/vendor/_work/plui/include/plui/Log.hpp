// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Log.hpp —— 统一日志出口。宿主 mod 把自己的写文件实现接进来即可，
// kit 内部不直接依赖某个 mod 的日志路径。
#pragma once

namespace plui {

using LogSink = void (*)(char level, const char *message);

// 未设置时回落到 __android_log_print。
void setLogSink(LogSink sink);

// level: 'I' / 'W' / 'E'
void logf(char level, const char *fmt, ...);

} // namespace plui
