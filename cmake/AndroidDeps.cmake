# Android build of the native dependencies: SDL2, libusb and librtlsdr.
#
# On a desktop these come from the system through pkg-config. Android has no
# system copies, so they are compiled from source next to the firmware checkout
# (see tools/android/fetch-deps.sh, which clones them at pinned tags):
#
#   third_party/SDL2      SDL 2 (video, input, audio, Java glue for the activity)
#   third_party/libusb    libusb 1.0 (USB access through a file descriptor)
#   third_party/rtl-sdr   librtlsdr (RTL2832U dongles, RX only)
#
# Android apps cannot open /dev/bus/usb nodes themselves: the Java side asks
# UsbManager for permission, opens the device and hands the native code a file
# descriptor. libusb adopts that descriptor with libusb_wrap_sys_device(), and
# librtlsdr is given a small hook (applied below, the upstream source stays
# untouched) so rtlsdr_open() takes the wrapped descriptor instead of scanning
# the bus. The PlutoSDR does not use libiio here at all; see
# platform/src/sdr_pluto_iiod.cpp.
#
# PortaPack desktop port. GPLv3-or-later derived work.

set(MAYHEM_ANDROID_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party" CACHE PATH
    "Folder holding the SDL2, libusb and rtl-sdr checkouts for Android")

set(_sdl_dir "${MAYHEM_ANDROID_DEPS_DIR}/SDL2")
set(_usb_dir "${MAYHEM_ANDROID_DEPS_DIR}/libusb")
set(_rtl_dir "${MAYHEM_ANDROID_DEPS_DIR}/rtl-sdr")

foreach(_d IN ITEMS "${_sdl_dir}/CMakeLists.txt" "${_usb_dir}/libusb/core.c" "${_rtl_dir}/src/librtlsdr.c")
    if(NOT EXISTS "${_d}")
        message(FATAL_ERROR "Android dependency missing: ${_d}\n"
                            "Run tools/android/fetch-deps.sh first.")
    endif()
endforeach()

# ---- SDL2 -------------------------------------------------------------------
# Shared library "libSDL2.so": SDLActivity loads it before libmain.so. HIDAPI
# must stay enabled: SDLActivity.onCreate() always calls into its JNI methods
# (HIDDeviceManager), and a build without them crashes at start with
# UnsatisfiedLinkError. It only touches USB once the joystick subsystem is
# initialised, which this app never does, so it does not compete with the SDR
# for USB permission.
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL_HIDAPI ON CACHE BOOL "" FORCE)
set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
add_subdirectory("${_sdl_dir}" "${CMAKE_CURRENT_BINARY_DIR}/SDL2")

# ---- libusb -----------------------------------------------------------------
add_library(mayhem_libusb STATIC
    ${_usb_dir}/libusb/core.c
    ${_usb_dir}/libusb/descriptor.c
    ${_usb_dir}/libusb/hotplug.c
    ${_usb_dir}/libusb/io.c
    ${_usb_dir}/libusb/sync.c
    ${_usb_dir}/libusb/strerror.c
    ${_usb_dir}/libusb/os/linux_usbfs.c
    ${_usb_dir}/libusb/os/linux_netlink.c
    ${_usb_dir}/libusb/os/events_posix.c
    ${_usb_dir}/libusb/os/threads_posix.c
)
# android/config.h is libusb's own configuration for Android builds.
target_include_directories(mayhem_libusb
    PRIVATE "${_usb_dir}/android" "${_usb_dir}/libusb/os"
    PUBLIC "${_usb_dir}/libusb")
target_compile_options(mayhem_libusb PRIVATE -w)
target_link_libraries(mayhem_libusb PUBLIC log)
set_target_properties(mayhem_libusb PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---- librtlsdr --------------------------------------------------------------
# The hook: a global descriptor that rtlsdr_open() wraps instead of scanning the
# bus when it is set. Applied to a generated copy, so the checkout stays pristine.
file(READ "${_rtl_dir}/src/librtlsdr.c" _rtl_src)

set(_rtl_scan "\tcnt = libusb_get_device_list(dev->ctx, &list);\n")
string(FIND "${_rtl_src}" "${_rtl_scan}" _pos_scan)
set(_rtl_claim "\tif (libusb_kernel_driver_active(dev->devh, 0) == 1) {\n")
string(FIND "${_rtl_src}" "${_rtl_claim}" _pos_claim)
if(_pos_scan LESS 0 OR _pos_claim LESS 0)
    message(FATAL_ERROR "librtlsdr.c does not match the expected v2.0.x layout; "
                        "cannot apply the Android file-descriptor hook.")
endif()

string(REPLACE "${_rtl_scan}"
"\tif (rtlsdr_android_fd >= 0) {
\t\tr = libusb_wrap_sys_device(dev->ctx, (intptr_t)rtlsdr_android_fd, &dev->devh);
\t\tif (r < 0) {
\t\t\tfprintf(stderr, \"libusb_wrap_sys_device error %d\\n\", r);
\t\t\tgoto err;
\t\t}
\t\tgoto android_opened;
\t}
${_rtl_scan}" _rtl_src "${_rtl_src}")
string(REPLACE "${_rtl_claim}" "android_opened:\n${_rtl_claim}" _rtl_src "${_rtl_src}")
set(_rtl_src "/* Generated for Android by cmake/AndroidDeps.cmake from librtlsdr.c. */
#include <stdint.h>
/* File descriptor handed over by the Java UsbManager; -1 = scan the bus. */
int rtlsdr_android_fd = -1;
${_rtl_src}")

set(_rtl_gen "${CMAKE_CURRENT_BINARY_DIR}/librtlsdr_android.c")
file(WRITE "${_rtl_gen}.tmp" "${_rtl_src}")
configure_file("${_rtl_gen}.tmp" "${_rtl_gen}" COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rtl_dir}/src/librtlsdr.c")

add_library(mayhem_rtlsdr STATIC
    "${_rtl_gen}"
    ${_rtl_dir}/src/tuner_e4k.c
    ${_rtl_dir}/src/tuner_fc0012.c
    ${_rtl_dir}/src/tuner_fc0013.c
    ${_rtl_dir}/src/tuner_fc2580.c
    ${_rtl_dir}/src/tuner_r82xx.c
)
target_include_directories(mayhem_rtlsdr PUBLIC "${_rtl_dir}/include")
# Android has no dvb kernel driver bound to the dongle as a rule, but if one is,
# detach it through the wrapped descriptor rather than failing.
target_compile_definitions(mayhem_rtlsdr PUBLIC rtlsdr_STATIC PRIVATE DETACH_KERNEL_DRIVER)
target_compile_options(mayhem_rtlsdr PRIVATE -w)
target_link_libraries(mayhem_rtlsdr PUBLIC mayhem_libusb)
set_target_properties(mayhem_rtlsdr PROPERTIES POSITION_INDEPENDENT_CODE ON)
