// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Icon.hpp —— 图标：内嵌 RGBA / PNG 文件 / SVG 文件
//
// 三个 mod 的做法各不相同：
//   碰撞箱  ：把 96x96 RGBA 直接编进 .so（icon_data.h），registerImage 上天，零 JNI；
//   BetterZoom：config/ 目录放 png/svg，运行时解码；svg 用启动器自带的 lunasvg
//               （dlsym "Java_..._MoreButtonsSvgBridge_nativeRenderSvgToPng"）栅格化成 PNG 再解码；
//   战斗辅助：用启动器 HUD 图标的 PNG 路径注册。
// kit 统一成三条入口，宿主按需要选；任何一步失败都返回 false 并记日志，不影响其它功能。
#pragma once

#include <jni.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace plui::icon {

void init(JavaVM *vm);

// 内嵌 RGBA（每像素 4 字节，顺序 R,G,B,A）。最稳、无 JNI，推荐发布版用。
bool registerRgba(std::string_view imageId, std::span<const uint8_t> rgba, int width, int height);

// 从 PNG/JPG/WEBP 文件解出一张图并注册（走 BitmapFactory）。
bool registerFile(std::string_view imageId, std::string_view path);

// 从 PNG 字节注册（例如从网络/资源包里拿到的字节）。
bool registerPngBytes(std::string_view imageId, std::span<const uint8_t> png);

// 从 SVG 文件注册：先读文本，再调启动器自带的 SVG 渲染桥栅格化成 PNG，再解码。
// sizePx 为栅格化边长（建议 256～512，越大越清晰也越占内存）。
bool registerSvgFile(std::string_view imageId, std::string_view path, int sizePx = 384);

// 诊断：最近一次失败原因
std::string lastError();

} // namespace plui::icon
