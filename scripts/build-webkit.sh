#!/usr/bin/env bash
# Downloads the pinned WPE WebKit release, applies patches/, and builds and
# installs it with only what pomme needs.
#
#   scripts/build-webkit.sh <work-dir> <install-prefix>
#
# Rerunning reuses <work-dir>/build, so with ccache a rebuild after a small
# change is quick.
set -euo pipefail

here="$(cd "$(dirname "$0")/.." && pwd)"
work="$(mkdir -p "$1" && cd "$1" && pwd)"
prefix="$2"
# shellcheck source=../webkit.env
source "$here/webkit.env"

tarball="$work/wpewebkit-$WEBKIT_VERSION.tar.xz"
src="$work/wpewebkit-$WEBKIT_VERSION"
build="$work/build"

if [ ! -f "$tarball" ]; then
    curl -sSfL --retry 4 -o "$tarball.part" "https://wpewebkit.org/releases/wpewebkit-$WEBKIT_VERSION.tar.xz"
    mv "$tarball.part" "$tarball"
fi
echo "$WEBKIT_SHA256  $tarball" | sha256sum -c -

# Extract afresh when the patches change, so none is applied twice.
stamp="$(cat "$here"/patches/*.patch | sha256sum | cut -c1-16)"
if [ ! -f "$src/.pomme-patches-$stamp" ]; then
    rm -rf "$src"
    tar -xf "$tarball" -C "$work"
    for p in "$here"/patches/*.patch; do
        echo "Applying $(basename "$p")"
        patch -d "$src" -p1 --forward < "$p"
    done
    touch "$src/.pomme-patches-$stamp"
fi

# What pomme does not need is off: media, WebRTC, the sandbox (pomme runs
# trusted test content), accessibility bridges, the Wayland and DRM
# platforms (pomme draws into its own frame), docs and introspection.
cmake -S "$src" -B "$build" -G Ninja \
    -DPORT=WPE \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_LIBEXECDIR=libexec \
    -DCMAKE_C_COMPILER="${CC:-clang}" \
    -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
    -DCMAKE_C_COMPILER_LAUNCHER=ccache \
    -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
    -DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON \
    -DENABLE_DOCUMENTATION=OFF \
    -DENABLE_INTROSPECTION=OFF \
    -DENABLE_JOURNALD_LOG=OFF \
    -DENABLE_WPE_PLATFORM=ON \
    -DENABLE_WPE_PLATFORM_HEADLESS=ON \
    -DENABLE_WPE_PLATFORM_DRM=OFF \
    -DENABLE_WPE_PLATFORM_WAYLAND=OFF \
    -DENABLE_WPE_LEGACY_API=OFF \
    -DENABLE_WPE_QT_API=OFF \
    -DENABLE_BUBBLEWRAP_SANDBOX=OFF \
    -DENABLE_WEBDRIVER=OFF \
    -DENABLE_XSLT=OFF \
    -DENABLE_SPEECH_SYNTHESIS=OFF \
    -DENABLE_SPELLCHECK=OFF \
    -DENABLE_PDFJS=OFF \
    -DENABLE_MINIBROWSER=OFF \
    -DENABLE_API_TESTS=OFF \
    -DENABLE_GAMEPAD=OFF \
    -DENABLE_VIDEO=OFF \
    -DENABLE_WEB_AUDIO=OFF \
    -DENABLE_MEDIA_STREAM=OFF \
    -DENABLE_MEDIA_RECORDER=OFF \
    -DENABLE_ENCRYPTED_MEDIA=OFF \
    -DENABLE_WEB_CODECS=OFF \
    -DUSE_GSTREAMER=OFF \
    -DUSE_ATK=OFF \
    -DUSE_FLITE=OFF \
    -DUSE_GBM=OFF \
    -DUSE_LIBDRM=OFF \
    -DUSE_LIBBACKTRACE=OFF \
    -DUSE_LIBHYPHEN=OFF \
    -DUSE_JPEGXL=OFF \
    -DUSE_AVIF=OFF \
    -DUSE_LCMS=OFF \
    -DUSE_WOFF2=OFF \
    -DUSE_SYSPROF_CAPTURE=OFF \
    -DUSE_SYSTEM_SYSPROF_CAPTURE=OFF

# Precompiled headers are off above: ccache cannot reuse their objects, and
# they race WebKit's generated headers on a cold build. If a build step still
# fails on a race, a second run picks up where the first stopped.
ninja -C "$build" -j"${JOBS:-$(nproc)}" || ninja -C "$build" -j"${JOBS:-$(nproc)}"
ninja -C "$build" install > /dev/null
echo "Installed WPE WebKit $WEBKIT_VERSION to $prefix"
