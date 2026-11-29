#!/bin/sh
# Fetches everything the Android build needs into third_party/ at pinned
# versions (all of it is ignored by git):
#
#   third_party/mayhem-firmware  PortaPack Mayhem firmware (the same pinned
#                                commit as the desktop build, see README)
#   third_party/SDL2             SDL 2 (native library + Java activity glue)
#   third_party/libusb           libusb 1.0 (USB through Android descriptors)
#   third_party/rtl-sdr          librtlsdr (RTL2832U dongles)
#
# Existing checkouts are left alone. Run from anywhere:
#   tools/android/fetch-deps.sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
TP="$ROOT/third_party"
mkdir -p "$TP"

FIRMWARE_COMMIT=77798cb09f227de5c58dea48899ddb7448b44a07
SDL_TAG=release-2.32.8
LIBUSB_TAG=v1.0.28
RTLSDR_TAG=v2.0.2

clone_tag() { # url tag dir
    if [ -e "$3/.git" ] || [ -e "$3/CMakeLists.txt" ] || [ -e "$3/libusb" ]; then
        echo "keep  $3"
        return
    fi
    echo "fetch $1 @ $2"
    git clone --quiet --depth 1 --branch "$2" "$1" "$3"
}

if [ -e "$TP/mayhem-firmware/firmware" ]; then
    echo "keep  $TP/mayhem-firmware"
else
    echo "fetch mayhem-firmware @ $FIRMWARE_COMMIT"
    mkdir -p "$TP/mayhem-firmware"
    git -C "$TP/mayhem-firmware" init --quiet
    git -C "$TP/mayhem-firmware" remote add origin https://github.com/portapack-mayhem/mayhem-firmware.git
    GIT_LFS_SKIP_SMUDGE=1 git -C "$TP/mayhem-firmware" fetch --quiet --depth 1 origin "$FIRMWARE_COMMIT"
    git -C "$TP/mayhem-firmware" checkout --quiet FETCH_HEAD
fi

clone_tag https://github.com/libsdl-org/SDL.git "$SDL_TAG" "$TP/SDL2"
clone_tag https://github.com/libusb/libusb.git "$LIBUSB_TAG" "$TP/libusb"
clone_tag https://github.com/osmocom/rtl-sdr.git "$RTLSDR_TAG" "$TP/rtl-sdr"

echo "done: dependencies are in $TP"
