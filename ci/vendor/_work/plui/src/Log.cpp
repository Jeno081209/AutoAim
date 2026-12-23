// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Log.hpp"

#include <android/log.h>

#include <cstdarg>
#include <cstdio>

namespace plui {
namespace {

constexpr const char *kTag = "plui";
LogSink g_sink = nullptr;

} // namespace

void setLogSink(LogSink sink) { g_sink = sink; }

void logf(char level, const char *fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    if (g_sink) {
        g_sink(level, buffer);
        return;
    }
    const int prio = level == 'E' ? ANDROID_LOG_ERROR
                                  : (level == 'W' ? ANDROID_LOG_WARN : ANDROID_LOG_INFO);
    __android_log_print(prio, kTag, "%s", buffer);
}

} // namespace plui
