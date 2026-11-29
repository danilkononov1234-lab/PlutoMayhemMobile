/*
 * Android: relocated fixed addresses for the firmware memory map.
 *
 * The firmware reaches a few memory regions through fixed LPC43xx addresses:
 *   - the M0/M4 shared memory (message queues) in local SRAM, 0x10016000;
 *   - the battery-backed backup RAM (persistent settings), 0x40041000;
 *   - the GPDMA and I2S register blocks, 0x40002000 / 0x400a2000 / 0x400a3000.
 * The desktop port maps host memory at exactly those addresses
 * (platform/src/host_regs.cpp).
 *
 * In an Android app process that is not safe. ART keeps every Java object in
 * the low 4 GiB (compressed 32-bit references) and, on a typical device,
 * reserves twice the maximum heap size starting at 0x12c00000 for its region
 * space; with a 512 MiB heap limit that reservation runs up to 0x52c00000 and
 * swallows 0x40041000. Mapping there with MAP_FIXED would silently replace part
 * of the Java heap.
 *
 * This header is force-included (after host_forced.hpp) into every C++
 * translation unit of the Android build and moves those regions to the top of
 * the 32-bit range, which ART does not use (its boot image sits near
 * 0x70000000 and its own low-4G allocations stay well below that):
 *
 *   local SRAM (shared memory)  0x10000000 -> 0xD0000000
 *   AHB peripherals (GPDMA)     0x40000000 -> 0xE0000000
 *   RTC domain (backup RAM)     0x40040000 -> 0xE0040000
 *   APB1 peripherals (I2S)      0x400a0000 -> 0xE00a0000
 *
 * The addresses still fit the firmware's uint32_t region_t, and only the
 * offsets inside each block are used beyond the base, so nothing else changes.
 * host_regs.cpp maps the regions with MAP_FIXED_NOREPLACE on Android and stops
 * with a clear message if one is taken, instead of overwriting it.
 *
 * Two mechanisms:
 *   1. The peripheral base macros from lpc43xx.inc (already included through
 *      hal.h by host_forced.hpp, and guarded so it is never re-read) are
 *      re-pointed below.
 *   2. firmware/common/memory_map.hpp hard-codes the SRAM bank addresses, so a
 *      copy with relocated banks is provided here under the same include guard;
 *      the upstream header then compiles to nothing. The layout logic (HackRF
 *      One, LPC4320) is otherwise identical to upstream.
 *
 * PortaPack desktop port (Android). GPLv3-or-later derived work.
 */

#ifndef __HOST_ANDROID_MEMORY_HPP__
#define __HOST_ANDROID_MEMORY_HPP__

#include <cstddef>
#include <cstdint>

/* Integer power of ten usable in constant expressions. clang does not fold
 * std::pow in constexpr initialisers (GCC does as a builtin); the Android
 * firmware mirror uses this instead (cmake/AndroidFirmwareFixes.cmake). */
constexpr int host_ipow10(int n) {
    int v = 1;
    while (n-- > 0) v *= 10;
    return v;
}

/* ---- 1. peripheral blocks ------------------------------------------------ */

#undef LPC_AHB_BASE
#define LPC_AHB_BASE (0xE0000000)
#undef LPC_RTC_DOMAIN_BASE
#define LPC_RTC_DOMAIN_BASE (0xE0040000)
#undef LPC_APB1_BASE
#define LPC_APB1_BASE (0xE00a0000)

/* ---- 2. memory_map.hpp --------------------------------------------------- */

#ifndef __MEMORY_MAP_H__
#define __MEMORY_MAP_H__

#include "utility.hpp"

using namespace lpc43xx;

namespace portapack {
namespace memory {

struct region_t {
   public:
    constexpr region_t(
        const uint32_t base,
        const size_t size)
        : base_{base},
          size_{size} {
    }

    constexpr uint32_t base() const {
        return base_;
    }

    constexpr uint32_t end() const {
        return base_ + size_;
    }

    constexpr size_t size() const {
        return size_;
    }

   private:
    const uint32_t base_;
    const size_t size_;
};

namespace map {

/* HackRF One (LPC4320) bank sizes, relocated from 0x10000000 / 0x10080000. */
constexpr region_t local_sram_0{0xD0000000, 96_KiB};
constexpr region_t local_sram_1{0xD0080000, 40_KiB};

/* Relocated from 0x20000000; never dereferenced on the host. */
constexpr region_t ahb_ram_0{0xD8000000, 32_KiB};
constexpr region_t ahb_ram_1{0xD8008000, 16_KiB};
constexpr region_t ahb_ram_2{0xD800c000, 16_KiB};

constexpr region_t backup_ram{LPC_BACKUP_REG_BASE, 256};

constexpr region_t spifi_uncached{LPC_SPIFI_DATA_BASE, FLASH_SIZE_MB * 1024 * 1024};
constexpr region_t spifi_cached{LPC_SPIFI_DATA_CACHED_BASE, spifi_uncached.size()};

constexpr region_t m4_code{local_sram_1.base(), 40_KiB};
constexpr region_t shared_memory{local_sram_0.end() - 8_KiB, 8_KiB};

static_assert(m4_code.base() >= local_sram_1.base() &&
                  m4_code.end() <= local_sram_1.end(),
              "m4_code does not fit in local SRAM bank 2");
static_assert(shared_memory.base() == 0xD0016000, "relocated shared memory moved");
static_assert(backup_ram.base() == 0xE0041000, "relocated backup RAM moved");

constexpr region_t m4_code_hackrf = local_sram_0;

} /* namespace map */
} /* namespace memory */
} /* namespace portapack */

#endif /* __MEMORY_MAP_H__ */

#endif /* __HOST_ANDROID_MEMORY_HPP__ */
