/*
 * Android USB bridge (see platform/include/android/android_usb.hpp).
 *
 * MayhemActivity calls the two JNI entry points below on its UI thread when a
 * dongle has been opened or unplugged; the SDR backends read the list from the
 * baseband and launcher threads, so it is guarded by a mutex.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

#include "android_usb.hpp"

/* hal.h (force-included) defines __I/__O/__IO as LPC43xx register qualifiers;
 * SDL's headers reuse those tokens. Drop them before SDL is seen. */
#undef __I
#undef __O
#undef __IO

#include <SDL.h>
#include <SDL_system.h>
#include <android/log.h>
#include <jni.h>
#include <libusb.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

namespace android_usb {
namespace {

std::mutex g_mutex;
std::vector<UsbDevice> g_devices;
std::atomic<unsigned> g_generation{0};

struct VidPid {
    uint16_t vid;
    uint16_t pid;
};

/* librtlsdr's known_devices[] table (rtl-sdr v2.0.2). Keep in sync with
 * android/app/src/main/res/xml/usb_device_filter.xml and MayhemActivity. */
constexpr VidPid kRtlDevices[] = {
    {0x0bda, 0x2832}, {0x0bda, 0x2838}, {0x0413, 0x6680}, {0x0413, 0x6f0f},
    {0x0458, 0x707f}, {0x0ccd, 0x00a9}, {0x0ccd, 0x00b3}, {0x0ccd, 0x00b4},
    {0x0ccd, 0x00b5}, {0x0ccd, 0x00b7}, {0x0ccd, 0x00b8}, {0x0ccd, 0x00b9},
    {0x0ccd, 0x00c0}, {0x0ccd, 0x00c6}, {0x0ccd, 0x00d3}, {0x0ccd, 0x00d7},
    {0x0ccd, 0x00e0}, {0x1554, 0x5020}, {0x15f4, 0x0131}, {0x15f4, 0x0133},
    {0x185b, 0x0620}, {0x185b, 0x0650}, {0x185b, 0x0680}, {0x1b80, 0xd393},
    {0x1b80, 0xd394}, {0x1b80, 0xd395}, {0x1b80, 0xd397}, {0x1b80, 0xd398},
    {0x1b80, 0xd39d}, {0x1b80, 0xd3a4}, {0x1b80, 0xd3a8}, {0x1b80, 0xd3af},
    {0x1b80, 0xd3b0}, {0x1d19, 0x1101}, {0x1d19, 0x1102}, {0x1d19, 0x1103},
    {0x1d19, 0x1104}, {0x1f4d, 0xa803}, {0x1f4d, 0xb803}, {0x1f4d, 0xc803},
    {0x1f4d, 0xd286}, {0x1f4d, 0xd803},
};

std::string to_string(JNIEnv* env, jstring s) {
    if (s == nullptr) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

}  // namespace

std::vector<UsbDevice> devices() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_devices;
}

unsigned generation() { return g_generation.load(); }

std::string key_of(const UsbDevice& dev) {
    char head[16];
    std::snprintf(head, sizeof(head), "%04x:%04x:", dev.vid, dev.pid);
    return std::string(head) + (dev.serial.empty() ? dev.path : dev.serial);
}

bool find(const std::string& key, bool (*accept)(uint16_t, uint16_t), UsbDevice& out) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (const auto& d : g_devices) {
        if (accept != nullptr && !accept(d.vid, d.pid)) continue;
        if (!key.empty() && key_of(d) != key) continue;
        out = d;
        return true;
    }
    return false;
}

bool is_rtlsdr(uint16_t vid, uint16_t pid) {
    return std::any_of(std::begin(kRtlDevices), std::end(kRtlDevices),
                       [&](const VidPid& d) { return d.vid == vid && d.pid == pid; });
}

bool is_pluto(uint16_t vid, uint16_t pid) {
    /* ADALM-Pluto in normal (not DFU) mode. */
    return vid == 0x0456 && pid == 0xb673;
}

void prepare_libusb() {
    static std::once_flag once;
    std::call_once(once, [] {
        /* NULL context: becomes the default for every context created later
         * (libusb >= 1.0.27), including the one inside librtlsdr. */
        libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
    });
}

void request_rescan() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
    if (env == nullptr || activity == nullptr) return;
    jclass cls = env->GetObjectClass(activity);
    jmethodID mid = env->GetMethodID(cls, "rescanUsb", "()V");
    if (mid != nullptr) env->CallVoidMethod(activity, mid);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
}

}  // namespace android_usb

/* ---- JNI entry points (MayhemActivity) ----------------------------------- */

extern "C" JNIEXPORT void JNICALL
Java_io_github_cardzerostrum_mayhemport_MayhemActivity_nativeUsbAttached(
    JNIEnv* env, jclass, jint fd, jint vid, jint pid, jstring product, jstring serial,
    jstring path) {
    using namespace android_usb;
    UsbDevice dev;
    dev.fd = fd;
    dev.vid = static_cast<uint16_t>(vid);
    dev.pid = static_cast<uint16_t>(pid);
    dev.product = to_string(env, product);
    dev.serial = to_string(env, serial);
    dev.path = to_string(env, path);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_devices.erase(std::remove_if(g_devices.begin(), g_devices.end(),
                                       [&](const UsbDevice& d) { return d.path == dev.path; }),
                        g_devices.end());
        g_devices.push_back(dev);
    }
    ++g_generation;
    __android_log_print(ANDROID_LOG_INFO, "mayhem", "USB attached %04x:%04x fd=%d %s",
                        dev.vid, dev.pid, dev.fd, dev.product.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_io_github_cardzerostrum_mayhemport_MayhemActivity_nativeUsbDetached(
    JNIEnv* env, jclass, jstring path) {
    using namespace android_usb;
    const std::string p = to_string(env, path);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_devices.erase(std::remove_if(g_devices.begin(), g_devices.end(),
                                       [&](const UsbDevice& d) { return d.path == p; }),
                        g_devices.end());
    }
    ++g_generation;
    __android_log_print(ANDROID_LOG_INFO, "mayhem", "USB detached %s", p.c_str());
}
