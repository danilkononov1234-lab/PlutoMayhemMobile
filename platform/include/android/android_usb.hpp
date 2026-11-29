/*
 * Android USB bridge: the list of SDR dongles the Java side has opened.
 *
 * An Android app cannot open /dev/bus/usb nodes itself. MayhemActivity
 * (android/app/src/main/java/.../MayhemActivity.java) watches for supported
 * dongles, asks the user for permission through UsbManager, opens each granted
 * device and passes its file descriptor down here. The SDR backends then adopt
 * that descriptor (libusb_wrap_sys_device) instead of scanning the bus.
 *
 * The descriptor stays owned by Java (UsbDeviceConnection); native code never
 * closes it. When the dongle is unplugged Java removes it from this list.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

#ifndef __HOST_ANDROID_USB_HPP__
#define __HOST_ANDROID_USB_HPP__

#include <cstdint>
#include <string>
#include <vector>

namespace android_usb {

struct UsbDevice {
    int fd{-1};
    uint16_t vid{0};
    uint16_t pid{0};
    std::string product; /* USB product string, may be empty */
    std::string serial;  /* USB serial string, may be empty */
    std::string path;    /* /dev/bus/usb/BBB/DDD, identifies the device */
};

/* Snapshot of the currently opened devices. */
std::vector<UsbDevice> devices();

/* Incremented on every attach/detach, so a screen can refresh its list. */
unsigned generation();

/* Asks Java to look for dongles again (and request permission for new ones).
 * Asynchronous: results arrive later through the attach callback. */
void request_rescan();

/* Stable identifier of a device for the launcher / preferred-device record:
 * "vvvv:pppp:<serial>" (or the bus path when the dongle has no serial). It
 * survives unplug/replug, unlike the file descriptor. */
std::string key_of(const UsbDevice& dev);

/* Finds the opened device whose key_of() equals `key`; an empty key matches the
 * first device accepted by `accept`. */
bool find(const std::string& key, bool (*accept)(uint16_t, uint16_t), UsbDevice& out);

/* Known device tables (VID/PID). */
bool is_rtlsdr(uint16_t vid, uint16_t pid);
bool is_pluto(uint16_t vid, uint16_t pid);

/* Calls libusb_set_option(NULL, LIBUSB_OPTION_NO_DEVICE_DISCOVERY) once, before
 * any libusb context is created: on Android the bus cannot be scanned, only
 * descriptors handed over by Java can be used. */
void prepare_libusb();

}  // namespace android_usb

#endif /* __HOST_ANDROID_USB_HPP__ */
