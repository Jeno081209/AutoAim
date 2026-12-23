// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Icon.hpp"

#include <dlfcn.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <pl/ModMenu.hpp>

#include "plui/Log.hpp"

namespace plui::icon {
namespace {

JavaVM *g_vm = nullptr;
std::mutex g_mu;
std::string g_lastError;

struct ScopedEnv {
    JNIEnv *env = nullptr;
    bool attached = false;

    explicit ScopedEnv(JavaVM *vm) {
        if (!vm) return;
        void *e = nullptr;
        const jint st = vm->GetEnv(&e, JNI_VERSION_1_6);
        if (st == JNI_OK) {
            env = static_cast<JNIEnv *>(e);
            return;
        }
        if (st == JNI_EDETACHED) {
            JNIEnv *ne = nullptr;
            if (vm->AttachCurrentThread(&ne, nullptr) == JNI_OK) {
                env = ne;
                attached = true;
            }
        }
    }
    ~ScopedEnv() {
        if (attached && g_vm) g_vm->DetachCurrentThread();
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;
    [[nodiscard]] bool ok() const { return env != nullptr; }
};

void fail(std::string_view why) {
    g_lastError.assign(why);
    logf('W', "[icon] %s", std::string(why).c_str());
}

// Bitmap → RGBA 字节
bool bitmapToRgba(JNIEnv *env, jobject bitmap, std::vector<uint8_t> &out, int &w, int &h) {
    if (!bitmap) return false;
    jclass cls = env->GetObjectClass(bitmap);
    jmethodID getW = env->GetMethodID(cls, "getWidth", "()I");
    jmethodID getH = env->GetMethodID(cls, "getHeight", "()I");
    jmethodID getPixels = env->GetMethodID(cls, "getPixels", "([IIIIIII)V");
    if (!getW || !getH || !getPixels) {
        env->DeleteLocalRef(cls);
        fail("Bitmap.getPixels not found");
        return false;
    }
    w = env->CallIntMethod(bitmap, getW);
    h = env->CallIntMethod(bitmap, getH);
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) {
        env->DeleteLocalRef(cls);
        fail("bitmap size out of range");
        return false;
    }
    jintArray pixels = env->NewIntArray(static_cast<jsize>(w) * h);
    if (!pixels) {
        env->DeleteLocalRef(cls);
        fail("NewIntArray failed");
        return false;
    }
    env->CallVoidMethod(bitmap, getPixels, pixels, 0, w, 0, 0, w, h);
    std::vector<jint> argb(static_cast<size_t>(w) * static_cast<size_t>(h));
    env->GetIntArrayRegion(pixels, 0, static_cast<jsize>(argb.size()), argb.data());
    env->DeleteLocalRef(pixels);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        fail("getPixels threw");
        return false;
    }
    out.resize(argb.size() * 4);
    for (size_t i = 0; i < argb.size(); ++i) {
        const uint32_t v = static_cast<uint32_t>(argb[i]);
        out[i * 4 + 0] = static_cast<uint8_t>((v >> 16) & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>(v & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }
    return true;
}

bool registerDecoded(std::string_view imageId, std::vector<uint8_t> &&rgba, int w, int h) {
    if (rgba.empty() || w <= 0 || h <= 0) return false;
    const bool ok = pl::modmenu::registerImage(
        imageId, std::span<const unsigned char>(rgba.data(), rgba.size()), w, h);
    if (!ok) fail("registerImage rejected the image");
    return ok;
}

} // namespace

void init(JavaVM *vm) {
    std::lock_guard lock(g_mu);
    g_vm = vm;
}

std::string lastError() { return g_lastError; }

bool registerRgba(std::string_view imageId, std::span<const uint8_t> rgba, int width, int height) {
    if (rgba.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4) {
        fail("rgba buffer smaller than w*h*4");
        return false;
    }
    const bool ok = pl::modmenu::registerImage(imageId, rgba, width, height);
    if (!ok) fail("registerImage rejected the image");
    return ok;
}

bool registerFile(std::string_view imageId, std::string_view path) {
    ScopedEnv e(g_vm);
    if (!e.ok()) {
        fail("no JavaVM");
        return false;
    }
    JNIEnv *env = e.env;
    jclass factory = env->FindClass("android/graphics/BitmapFactory");
    if (!factory) {
        env->ExceptionClear();
        fail("BitmapFactory not found");
        return false;
    }
    jmethodID decodeFile = env->GetStaticMethodID(
        factory, "decodeFile", "(Ljava/lang/String;)Landroid/graphics/Bitmap;");
    std::string pathStr(path);
    jstring jpath = env->NewStringUTF(pathStr.c_str());
    jobject bitmap = (decodeFile && jpath)
                         ? env->CallStaticObjectMethod(factory, decodeFile, jpath)
                         : nullptr;
    if (jpath) env->DeleteLocalRef(jpath);
    env->DeleteLocalRef(factory);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!bitmap) {
        fail("decodeFile returned null: " + pathStr);
        return false;
    }
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    const bool decoded = bitmapToRgba(env, bitmap, rgba, w, h);
    env->DeleteLocalRef(bitmap);
    return decoded && registerDecoded(imageId, std::move(rgba), w, h);
}

bool registerPngBytes(std::string_view imageId, std::span<const uint8_t> png) {
    ScopedEnv e(g_vm);
    if (!e.ok()) {
        fail("no JavaVM");
        return false;
    }
    JNIEnv *env = e.env;
    jclass factory = env->FindClass("android/graphics/BitmapFactory");
    if (!factory) {
        env->ExceptionClear();
        fail("BitmapFactory not found");
        return false;
    }
    jmethodID decodeArray = env->GetStaticMethodID(
        factory, "decodeByteArray", "([BII)Landroid/graphics/Bitmap;");
    jbyteArray arr = env->NewByteArray(static_cast<jsize>(png.size()));
    jobject bitmap = nullptr;
    if (decodeArray && arr) {
        env->SetByteArrayRegion(arr, 0, static_cast<jsize>(png.size()),
                                reinterpret_cast<const jbyte *>(png.data()));
        bitmap = env->CallStaticObjectMethod(factory, decodeArray, arr, 0,
                                             static_cast<jint>(png.size()));
    }
    if (arr) env->DeleteLocalRef(arr);
    env->DeleteLocalRef(factory);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!bitmap) {
        fail("decodeByteArray returned null");
        return false;
    }
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    const bool decoded = bitmapToRgba(env, bitmap, rgba, w, h);
    env->DeleteLocalRef(bitmap);
    return decoded && registerDecoded(imageId, std::move(rgba), w, h);
}

bool registerSvgFile(std::string_view imageId, std::string_view path, int sizePx) {
    // 1) 读 SVG 文本
    std::string svg;
    {
        FILE *f = fopen(std::string(path).c_str(), "rb");
        if (!f) {
            fail("open svg failed");
            return false;
        }
        char buffer[4096];
        size_t n = 0;
        while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0) svg.append(buffer, n);
        fclose(f);
    }
    if (svg.empty()) {
        fail("svg is empty");
        return false;
    }

    ScopedEnv e(g_vm);
    if (!e.ok()) {
        fail("no JavaVM");
        return false;
    }
    JNIEnv *env = e.env;

    // 2) 启动器自带的 SVG→PNG 桥（preloader 一个 JNI 导出符号，直接 dlsym）
    using RenderSvgFn = jbyteArray (*)(JNIEnv *, jclass, jbyteArray, jint, jint);
    static RenderSvgFn renderSvg = nullptr;
    if (!renderSvg) {
        renderSvg = reinterpret_cast<RenderSvgFn>(::dlsym(
            RTLD_DEFAULT,
            "Java_org_levimc_launcher_core_mods_inbuilt_MoreButtonsSvgBridge_nativeRenderSvgToPng"));
    }
    if (!renderSvg) {
        fail("launcher SVG renderer not exported by this build");
        return false;
    }
    jbyteArray svgArr = env->NewByteArray(static_cast<jsize>(svg.size()));
    if (!svgArr) {
        fail("NewByteArray failed");
        return false;
    }
    env->SetByteArrayRegion(svgArr, 0, static_cast<jsize>(svg.size()),
                            reinterpret_cast<const jbyte *>(svg.data()));
    jbyteArray pngArr = renderSvg(env, nullptr, svgArr, sizePx, sizePx);
    env->DeleteLocalRef(svgArr);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (!pngArr) {
        fail("SVG rasterization failed");
        return false;
    }
    const jsize pngSize = env->GetArrayLength(pngArr);
    std::vector<uint8_t> png(static_cast<size_t>(pngSize));
    env->GetByteArrayRegion(pngArr, 0, pngSize, reinterpret_cast<jbyte *>(png.data()));
    env->DeleteLocalRef(pngArr);

    // 3) PNG → RGBA → registerImage
    return registerPngBytes(imageId, std::span<const uint8_t>(png.data(), png.size()));
}

} // namespace plui::icon
