#!/usr/bin/env bash
# msga-huddle, the media process of huddles (src/huddle/main.cpp) → dist/msga-huddle.
# It goes beside the msga executable; without it huddles open in the browser.
#
# Links Google's WebRTC, prebuilt for Ubuntu 26.04 by
# github.com/shiguredo-webrtc-build (pinned by hash), with the libc++ headers
# of the very commits it was built from. Needs glibc and, at run time,
# PulseAudio or PipeWire's stand-in for it. x86_64 Linux.
#
# Usage: scripts/build-huddle-helper.sh      (needs clang++, lld, curl, git,
#        libpipewire-0.3-dev and libdbus-1-dev;
#        CACHE=<dir> keeps the 109 MB download, default build-huddle/)
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CACHE="${CACHE:-$ROOT/build-huddle}"
VERSION=m161.8219.0.0
SHA256=214d9c2af22bb91c926e98b30a15fa4a07e17d8996d65b7b92bceff2a763df25
BUILDTOOLS=4713b9cdc3c300a3ce5aed3d490574901ea2fd7f
LIBCXX=9eef546d253af069690a233e59cb7951cbd1a181
LIBCXXABI=2c724179b05bf30cbde94b8220485d0b0912f977
GS=https://chromium.googlesource.com

mkdir -p "$CACHE" "$ROOT/dist"
cd "$CACHE"
if [[ ! -f webrtc/.done-$VERSION ]]; then
    curl -fsSL -o webrtc.tgz "https://github.com/shiguredo-webrtc-build/webrtc-build/releases/download/$VERSION/webrtc.ubuntu-26.04_x86_64.tar.gz"
    echo "$SHA256  webrtc.tgz" | sha256sum -c --quiet
    rm -rf webrtc && tar -xzf webrtc.tgz --no-same-owner && rm webrtc.tgz
    touch "webrtc/.done-$VERSION"
fi
# Commits, which git itself verifies.
at() { # dir url commit
    [[ "$(git -C "$1" rev-parse HEAD 2>/dev/null)" == "$3" ]] && return
    rm -rf "$1" && git init -q "$1"
    git -C "$1" fetch -q --depth 1 "$2" "$3"
    git -C "$1" checkout -q FETCH_HEAD
}
at libcxx "$GS/external/github.com/llvm/llvm-project/libcxx.git" $LIBCXX
at libcxxabi "$GS/external/github.com/llvm/llvm-project/libcxxabi.git" $LIBCXXABI
at buildtools "$GS/chromium/src/buildtools" $BUILDTOOLS

I=webrtc/include
"${CXX:-clang++}" -std=c++20 -Os -ffunction-sections -fdata-sections -fno-rtti -fno-exceptions \
    -nostdinc++ -isystem buildtools/third_party/libc++ -isystem libcxx/include -isystem libcxxabi/include \
    -I$I -I$I/third_party/abseil-cpp -I$I/third_party/libyuv/include \
    -DWEBRTC_POSIX -DWEBRTC_LINUX -DNDEBUG \
    -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE -Wno-everything \
    $(pkg-config --cflags libpipewire-0.3 dbus-1) \
    "$ROOT/src/huddle/main.cpp" "$ROOT/src/huddle/screen.cpp" -o "$ROOT/dist/msga-huddle.new" \
    -fuse-ld=lld -Wl,--gc-sections -Wl,-s -nostdlib++ webrtc/lib/libwebrtc.a -ldbus-1 -lpthread -ldl -lm -lrt
mv "$ROOT/dist/msga-huddle.new" "$ROOT/dist/msga-huddle"
python3 -I "$ROOT/tests/support/check_huddle_helper.py" "$ROOT/dist/msga-huddle"
ls -l "$ROOT/dist/msga-huddle"
