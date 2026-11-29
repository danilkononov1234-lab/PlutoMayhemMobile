# Android port

**BETA, not yet run on a real phone.** The APK builds, but the author of this
port has not run it on an Android device or with an SDR attached. Treat
everything here as untested until someone confirms it.

The Android app runs the same code as the Linux build: the unmodified Mayhem
UI, the host platform layer (`platform/`) and SDL2. Only the parts Android does
differently are new.

## What is different on Android

| Area | Desktop | Android |
|---|---|---|
| Window | SDL2 window, x1/x2/x3, `F` = fullscreen | always full screen; the PortaPack body is fit to the screen, aspect kept |
| Input | keyboard + mouse | touch (= mouse), the system **Back** key = `Esc` |
| SD card | `mayhem-sd/` next to the binary | `Android/data/io.github.cardzerostrum.mayhemport/files/mayhem-sd` (visible over USB/MTP and in file managers) |
| Stock SD content | copy by hand | copied on first start (all folders except `ADSB`, `CVSFILES` and `SAMPLES`, ~370 MB, copy those by hand if you need them) |
| Settings | `$XDG_CONFIG_HOME/mayhem-desktop/` | app private storage |
| Battery | `/sys/class/power_supply` | Android battery status (via SDL) |
| RTL-SDR | librtlsdr scans USB | the app asks for USB permission, librtlsdr uses the descriptor Android gives it |
| PlutoSDR | libiio | built-in IIOD client: **USB** (through Android USB permission) or **network** `ip:192.168.2.1` |

Exit from the setup screen, Back on the setup screen, or "HackRF mode" in the
main menu closes the app (there is no HackRF to switch to).

## Using it

1. Install the APK (`Mayhem Port`). Android 7.0+ on **64-bit** ARM (or x86_64).
2. Connect the SDR through a USB OTG adapter. Android asks whether to open the
   app or allow access. Allow it. The setup screen updates its device list on its own.
3. Pick `Driver` (rtlsdr / pluto) and `Device`, then **START**.

The PlutoSDR draws about 500 mA. Some phones cannot power it; use a powered OTG
hub then. For the network Pluto entry the phone must reach `192.168.2.1`, for
example over Wi-Fi to a Pluto behind a router, or another host set with
`MAYHEM_PLUTO_IP` (debug builds only).

## Building

Requirements: Android SDK with platform 34, NDK `27.2.12479018`, CMake
`3.22.1` (Android Studio installs them on demand), JDK 17+.

```sh
tools/android/fetch-deps.sh          # firmware + SDL2 + libusb + rtl-sdr, pinned
cd android
./gradlew assembleRelease            # app/build/outputs/apk/release/app-release.apk
```

Or open the `android/` folder in Android Studio.

Without `android/keystore.properties` (`storeFile`, `storePassword`, `keyAlias`,
`keyPassword`) the release APK is signed with the local debug key. That is fine
for side-loading, but an APK built on another machine will not install over it
without uninstalling first.

Native code is always built optimised (`-DCMAKE_BUILD_TYPE=Release`), even for
`assembleDebug`. The firmware DSP is too slow otherwise.

## How it works

* `CMakeLists.txt` has an `ANDROID` branch: it builds SDL2, libusb and
  librtlsdr from `third_party/` (`cmake/AndroidDeps.cmake`) and the firmware +
  host layer as `libmain.so`, which SDL's activity loads.
* **Memory map.** The firmware reaches its shared memory and backup RAM through
  fixed LPC43xx addresses (`0x10016000`, `0x40041000`), which the desktop maps
  with `MAP_FIXED`. In an Android process those addresses can belong to the
  Java heap (ART keeps it in the low 4 GiB). The Android build moves the regions
  to `0xD0000000`/`0xE0000000` (`platform/include/android/host_android_memory.hpp`)
  and maps them with `MAP_FIXED_NOREPLACE`, so the app stops with a clear log line
  instead of corrupting the heap if an address is taken.
* **clang.** The NDK has no GCC. A few firmware constructs GCC accepts are
  rejected by clang/libc++ (`std::pow` in `constexpr`, pointer to `uint32_t`
  casts, an ambiguous `abs`). The firmware checkout is not modified. CMake
  mirrors its sources into the build tree and applies small checked
  replacements (`cmake/AndroidFirmwareFixes.cmake`). Each replacement computes
  the same value. A firmware update that no longer matches stops the build with
  a message.
* **USB.** `MayhemActivity.java` requests permission for known RTL-SDR and Pluto
  VID/PIDs, opens them and passes the file descriptor to native code
  (`platform/src/android/android_usb.cpp`). librtlsdr gets a small generated hook
  (`rtlsdr_android_fd`, `libusb_wrap_sys_device`). The upstream source is not
  edited.
* **PlutoSDR.** `platform/src/sdr_pluto_iiod.cpp` speaks the IIOD protocol
  directly over the Pluto's USB IIO interface or over TCP port 30431. Rates
  below the AD936x minimum (~2.1 MS/s without an on-chip FIR) are made by
  oversampling and averaging.

## Known limitations

* Untested on hardware: RX and TX on both SDRs, as well as the app itself on a phone.
* TX on the Pluto is as unfinished as on the desktop (see the main README).
* 32-bit Android (armeabi-v7a) is not supported.
* The 1 kHz input scan of the desktop loop is kept, so CPU use is higher than a
  typical Android app's. Leaving the app in the background pauses the screen,
  but the radio keeps running.
