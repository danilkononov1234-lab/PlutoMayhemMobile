# Android: clang/libc++ compatibility for the firmware sources.
#
# The desktop build compiles the upstream firmware with GCC and libstdc++. The
# Android NDK only has clang and libc++, which reject a handful of constructs
# GCC accepts:
#   - std::pow / std::log10 in constant expressions (GCC folds them as builtins);
#   - constexpr locals read from non-constexpr members;
#   - pointer -> uint32_t casts on a 64-bit target (GCC -fpermissive warns only);
#   - unqualified abs() of an unsigned difference (ambiguous in libc++; the
#     fix keeps the device meaning: wrap to int32_t, then abs);
#   - <fstream>, which in libc++ pulls in the real std::filesystem and clashes
#     with the firmware's own filesystem shim (the includes in question are
#     unused).
#
# GCC 13 on a desktop also rejects two of these spots (operator delete declared
# without noexcept, an ARM "dmb" instruction), so desktop builds use the same
# mirror unless MAYHEM_FIRMWARE_FIXES is turned off.
#
# The upstream checkout is never modified. Instead the three source folders the
# build uses (common, application, baseband) and the two ChibiOS include folders
# are mirrored into the build tree once, and the minimal textual fixes below are
# applied to the mirror. Every fix must match exactly, so a firmware update that
# changes these lines fails loudly here instead of silently building something
# else. Behaviour is unchanged: every replacement computes the same value.
#
# Sets MAYHEM_DIR and FW to the mirror.
#
# PortaPack desktop port (Android). GPLv3-or-later derived work.

set(_fw_src "${MAYHEM_DIR}/firmware")
set(_fw_dst "${CMAKE_CURRENT_BINARY_DIR}/fw/firmware")

# Each fix: file | exact text | replacement (no ';' inside, it is a CMake list). Edit the version below whenever a
# fix is added so existing build trees refresh their mirror.
set(_fw_fixes_version 3)
set(_fw_fixes
    "common/spi_image.hpp|reinterpret_cast<uint32_t>(&_textend)|static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&_textend))"
    "common/untar.hpp|(uint32_t)buff|(uint32_t)(uintptr_t)buff"
    "application/ui/ui_receiver.hpp|static constexpr int mhz_mod = pow(10, mhz_digits)|static constexpr int mhz_mod = host_ipow10(mhz_digits)"
    "application/ui/ui_receiver.hpp|static constexpr int submhz_base = pow(10, 6 - submhz_digits)|static constexpr int submhz_base = host_ipow10(6 - submhz_digits)"
    "baseband/proc_pocsag2.cpp|    constexpr size_t decim_0_output_fs|    const size_t decim_0_output_fs"
    "baseband/proc_pocsag2.cpp|    constexpr size_t decim_1_output_fs|    const size_t decim_1_output_fs"
    "baseband/proc_pocsag2.cpp|    constexpr size_t channel_filter_output_fs|    const size_t channel_filter_output_fs"
    "baseband/proc_pocsag2.cpp|    constexpr size_t demod_input_fs|    const size_t demod_input_fs"
    "baseband/audio_compressor.hpp|static constexpr float lin_floor = std::pow(|static inline const float lin_floor = std::pow("
    "baseband/audio_compressor.hpp|static constexpr float log2_db_k = 20.0f * std::log10(|static inline const float log2_db_k = 20.0f * std::log10("
    "baseband/audio_compressor.cpp|constexpr float makeup_gain = std::pow(|const float makeup_gain = std::pow("
    "application/tone_key.cpp|diff = abs(value - tone_keys[idx].second)|diff = std::abs(static_cast<int32_t>(value - tone_keys[idx].second))"
    "application/tone_key.cpp|if (abs(value - last_value)|if (std::abs(static_cast<int32_t>(value - last_value))"
    "application/apps/ui_flash_utility.cpp|simple_checksum((uint32_t)read_buffer|simple_checksum((uint32_t)(uintptr_t)read_buffer"
    "application/external/hard_reset/ui_hard_reset.cpp|simple_checksum((uint32_t)buffer|simple_checksum((uint32_t)(uintptr_t)buffer"
    "baseband/proc_noaaapt_rx.cpp|    constexpr size_t |    const size_t "
    "baseband/proc_vor_rx.cpp|    constexpr size_t |    const size_t "
    "baseband/proc_wefaxrx.cpp|    constexpr size_t |    const size_t "
    "baseband/proc_sstvrx.cpp|__asm__ volatile(\"dmb\" ::: \"memory\")|__atomic_thread_fence(__ATOMIC_SEQ_CST)"
    "common/chibios_cpp.hpp|void operator delete(void* p)|void operator delete(void* p) noexcept"
    "common/chibios_cpp.hpp|void operator delete[](void* p)|void operator delete[](void* p) noexcept"
    "common/chibios_cpp.hpp|void operator delete(void* ptr, std::size_t)|void operator delete(void* ptr, std::size_t) noexcept"
    "common/chibios_cpp.hpp|void operator delete[](void* ptr, std::size_t)|void operator delete[](void* ptr, std::size_t) noexcept"
    "application/apps/ui_playlist.cpp|#include <fstream>|/* <fstream> unused (libc++ clash) */"
    "common/portapack_persistent_memory.cpp|#include <fstream>|/* <fstream> unused (libc++ clash) */"
    "application/external/random_password/sha512.h|#include <fstream>|/* <fstream> unused (libc++ clash) */"
)

# The mirror is rebuilt only when the firmware commit or the fix list changes,
# so ordinary reconfigures do not touch timestamps (and trigger no rebuild).
set(_fw_head "")
if(EXISTS "${MAYHEM_DIR}/.git")
    execute_process(COMMAND git -C "${MAYHEM_DIR}" rev-parse HEAD
                    OUTPUT_VARIABLE _fw_head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
string(SHA1 _fw_stamp_value "${_fw_head}|${_fw_fixes_version}|${_fw_fixes}")
set(_fw_stamp "${CMAKE_CURRENT_BINARY_DIR}/fw/.stamp")
set(_fw_old_stamp "")
if(EXISTS "${_fw_stamp}")
    file(READ "${_fw_stamp}" _fw_old_stamp)
endif()

if(NOT _fw_old_stamp STREQUAL _fw_stamp_value)
    message(STATUS "Mirroring firmware sources for the Android (clang) build")
    file(REMOVE_RECURSE "${CMAKE_CURRENT_BINARY_DIR}/fw")
    foreach(_d IN ITEMS common application baseband)
        file(COPY "${_fw_src}/${_d}" DESTINATION "${_fw_dst}")
    endforeach()
    foreach(_d IN ITEMS chibios-portapack/ext/fatfs/src chibios-portapack/os/hal/platforms/LPC43xx)
        get_filename_component(_parent "${_fw_dst}/${_d}" DIRECTORY)
        file(COPY "${_fw_src}/${_d}" DESTINATION "${_parent}")
    endforeach()

    foreach(_fix IN LISTS _fw_fixes)
        string(REPLACE "|" ";" _parts "${_fix}")
        list(GET _parts 0 _file)
        list(GET _parts 1 _old)
        list(GET _parts 2 _new)
        set(_path "${_fw_dst}/${_file}")
        file(READ "${_path}" _text)
        string(FIND "${_text}" "${_old}" _at)
        if(_at LESS 0)
            message(FATAL_ERROR "Android firmware fix no longer matches ${_file}:\n  ${_old}\n"
                                "Update cmake/AndroidFirmwareFixes.cmake for this firmware version.")
        endif()
        string(REPLACE "${_old}" "${_new}" _text "${_text}")
        file(WRITE "${_path}" "${_text}")
    endforeach()
    file(WRITE "${_fw_stamp}" "${_fw_stamp_value}")
endif()

# The generated source lists address files through MAYHEM_DIR, the include
# directories through FW: point both at the mirror.
set(MAYHEM_DIR "${CMAKE_CURRENT_BINARY_DIR}/fw")
set(FW "${_fw_dst}")
