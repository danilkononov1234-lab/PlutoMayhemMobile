/*
 * Android entry point.
 *
 * SDLActivity loads libmain.so and calls SDL_main() on its own thread. This
 * prepares what the desktop gets from its shell, then runs the unchanged host
 * main() (platform/src/main.cpp, compiled as mayhem_host_main on Android):
 *
 *   HOME            the app's internal files folder (private storage)
 *   XDG_CONFIG_HOME HOME/config, where host_settings keeps settings.conf
 *   MAYHEM_SD       the emulated SD card: <external app files>/mayhem-sd,
 *                   i.e. Android/data/<package>/files/mayhem-sd, reachable over
 *                   USB (MTP) and with a file manager, so captures, playlists
 *                   and frequency lists can be copied in and out.
 *
 * On first start the SD folder is seeded with the firmware's stock SD card
 * content (bundled into the APK as assets/sdcard by the Gradle build), the same
 * files a PortaPack user copies onto a fresh card. Existing files are never
 * overwritten.
 *
 * When the host main() returns (Exit in the setup window, or the activity is
 * closed) the process exits: the firmware keeps a lot of static state (UI tree,
 * threads, the baseband service) that cannot be brought up twice in one
 * process, and Android would otherwise reuse the process for the next launch.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

#undef __I
#undef __O
#undef __IO

#include <SDL.h>
#include <SDL_system.h>

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <jni.h>

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "android_usb.hpp"

int mayhem_host_main(int argc, char** argv);

namespace {

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "mayhem", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "mayhem", __VA_ARGS__)

void make_dirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty()) ::mkdir(cur.c_str(), 0775);
        }
        if (i < path.size()) cur.push_back(path[i]);
    }
}

bool exists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

/* Copies one asset file unless the destination already exists. */
void copy_asset(AAssetManager* am, const std::string& asset, const std::string& dst) {
    if (exists(dst)) return;
    AAsset* a = AAssetManager_open(am, asset.c_str(), AASSET_MODE_STREAMING);
    if (a == nullptr) return;
    FILE* f = std::fopen(dst.c_str(), "wb");
    if (f != nullptr) {
        char buf[16384];
        int n;
        while ((n = AAsset_read(a, buf, sizeof(buf))) > 0) std::fwrite(buf, 1, n, f);
        std::fclose(f);
    }
    AAsset_close(a);
}

/* The asset manager cannot list sub-folders, so the Gradle build writes a
 * manifest (assets/sdcard.lst, one relative file path per line). */
void seed_sd_card(const std::string& sd_dir) {
    const std::string marker = sd_dir + "/.android_seeded";
    if (exists(marker)) return;

    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
    if (env == nullptr || activity == nullptr) return;

    jclass cls = env->GetObjectClass(activity);
    jmethodID get_assets = env->GetMethodID(cls, "getAssets", "()Landroid/content/res/AssetManager;");
    jobject jam = get_assets ? env->CallObjectMethod(activity, get_assets) : nullptr;
    AAssetManager* am = jam ? AAssetManager_fromJava(env, jam) : nullptr;

    if (am != nullptr) {
        AAsset* lst = AAssetManager_open(am, "sdcard.lst", AASSET_MODE_BUFFER);
        if (lst != nullptr) {
            const size_t len = static_cast<size_t>(AAsset_getLength(lst));
            std::string list(static_cast<const char*>(AAsset_getBuffer(lst)), len);
            AAsset_close(lst);

            size_t start = 0, count = 0;
            while (start < list.size()) {
                size_t end = list.find('\n', start);
                if (end == std::string::npos) end = list.size();
                std::string rel = list.substr(start, end - start);
                start = end + 1;
                if (!rel.empty() && rel.back() == '\r') rel.pop_back();
                if (rel.empty()) continue;
                const std::string dst = sd_dir + "/" + rel;
                const size_t slash = dst.rfind('/');
                if (slash != std::string::npos) make_dirs(dst.substr(0, slash));
                copy_asset(am, "sdcard/" + rel, dst);
                ++count;
            }
            LOGI("SD card seeded with %zu stock files", count);
        }
    }

    if (jam) env->DeleteLocalRef(jam);
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);

    if (FILE* f = std::fopen(marker.c_str(), "w")) std::fclose(f);
}

/* Startup breadcrumbs in mayhem-log.txt (stderr is redirected there by
 * android_crash.cpp) and in logcat. */
void stage(const char* what) {
    std::fprintf(stderr, "[android] %s\n", what);
    std::fflush(stderr);
    LOGI("%s", what);
}

/* Records an abnormal exit for LauncherActivity to show on the next start. */
void write_exit_report(int rc) {
    const char* dir = std::getenv("MAYHEM_LOG_DIR");
    if (dir == nullptr || *dir == '\0') return;
    const std::string path = std::string(dir) + "/crash.txt";
    if (FILE* f = std::fopen(path.c_str(), "w")) {
        std::fprintf(f, "Mayhem Port stopped: host main() returned %d.\n", rc);
        std::fclose(f);
    }
}

void clear_session_marker() {
    const char* dir = std::getenv("MAYHEM_LOG_DIR");
    if (dir == nullptr || *dir == '\0') return;
    ::unlink((std::string(dir) + "/session.running").c_str());
}

}  // namespace

extern "C" int SDL_main(int argc, char* argv[]) {
    stage("SDL_main start");
    /* Private storage for HOME / settings. */
    std::string home = SDL_AndroidGetInternalStoragePath() ? SDL_AndroidGetInternalStoragePath() : "";
    if (home.empty()) home = "/data/local/tmp";
    ::setenv("HOME", home.c_str(), 1);
    const std::string config = home + "/config";
    make_dirs(config);
    ::setenv("XDG_CONFIG_HOME", config.c_str(), 1);
    /* Memory-mapped firmware settings: internal storage (see host_regs.cpp). */
    ::setenv("MAYHEM_PMEM_DIR", home.c_str(), 0);

    /* The emulated SD card. App-specific external storage needs no permission
     * and is visible to the user; fall back to private storage if the external
     * volume is unavailable. */
    std::string sd;
    if (const char* ext = SDL_AndroidGetExternalStoragePath()) sd = std::string(ext) + "/mayhem-sd";
    if (sd.empty()) sd = home + "/mayhem-sd";
    make_dirs(sd);
    ::setenv("MAYHEM_SD", sd.c_str(), 1);
    LOGI("HOME=%s SD=%s", home.c_str(), sd.c_str());

    stage("seeding SD card");
    seed_sd_card(sd);
    stage("SD card ready");

    /* The bus cannot be scanned on Android; libusb only adopts descriptors. */
    android_usb::prepare_libusb();

    /* Screen-like defaults: the phone/tablet screen is the window, the body is
     * always fit to it (see lcd_sdl.cpp). */
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "Portrait PortraitUpsideDown LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");

    stage("host main start");
    const int rc = mayhem_host_main(argc, argv);
    std::fprintf(stderr, "[android] host main returned %d\n", rc);
    std::fflush(stderr);
    LOGI("host main returned %d, exiting", rc);
    if (rc != 0) write_exit_report(rc);
    else clear_session_marker();

    /* Run the static destructors (the open app's baseband shutdown) and end the
     * process, so the next launch starts from a clean firmware state. */
    std::exit(rc);
}
