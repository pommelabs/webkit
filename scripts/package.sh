#!/usr/bin/env bash
# Packages an installed WPE WebKit and libpomme-web into a relocatable
# release archive, with the shared libraries they need from the build
# machine, their licences, and the corresponding source.
#
#   scripts/package.sh <webkit-prefix> <pomme-web-build-dir> <out-dir>
#
# Writes <out-dir>/pomme-web-<version>-<revision>-linux-<arch>.tar.xz, the
# matching -source.tar.xz, and a .sha256 file for each.
set -euo pipefail

here="$(cd "$(dirname "$0")/.." && pwd)"
prefix="$(cd "$1" && pwd)"
shim="$(cd "$2" && pwd)"
out="$(mkdir -p "$3" && cd "$3" && pwd)"
# shellcheck source=../webkit.env
source "$here/webkit.env"
work="${WORK_DIR:-$(dirname "$out")/work}"

arch="$(uname -m)"
case "$arch" in aarch64) arch=arm64 ;; esac
tag="$WEBKIT_VERSION-$POMME_WEB_REVISION"
name="pomme-web-$tag-linux-$arch"
stage="$out/$name"
rm -rf "$stage"
mkdir -p "$stage"/{lib/wpe-webkit-2.0/injected-bundle,libexec/wpe-webkit-2.0,include,bin,share/licenses}

# WebKit, its platform library and helper processes, and the C API.
cp -a "$prefix"/lib/libWPE*.so* "$stage/lib/"
cp -a "$prefix"/libexec/wpe-webkit-2.0/* "$stage/libexec/wpe-webkit-2.0/"
# The web process loads this into every page: it carries script messages
# and other UI-process features.
cp -a "$prefix"/lib/wpe-webkit-2.0/injected-bundle/*.so "$stage/lib/wpe-webkit-2.0/injected-bundle/"
cp -a "$shim"/libpomme-web.so* "$stage/lib/"
cp "$shim"/pomme-web-smoke "$stage/bin/"
cp "$here/api/pomme_web.h" "$stage/include/"

# libsoup loads TLS support as a GIO module.
gio_modules="$(pkg-config --variable=giomoduledir gio-2.0)"
if [ -f "$gio_modules/libgiognutls.so" ]; then
    mkdir -p "$stage/lib/gio/modules"
    cp "$gio_modules/libgiognutls.so" "$stage/lib/gio/modules/"
fi

# Bundle every shared library these need except glibc's own, which every
# Linux machine has and which must match the kernel's loader.
is_system() {
    case "$(basename "$1")" in
        ld-linux*|libc.so*|libm.so*|libpthread.so*|libdl.so*|librt.so*|libresolv.so*|libutil.so*|libanl.so*|libmvec.so*) return 0 ;;
    esac
    return 1
}
elfs() {
    find "$stage" -type f \( -name '*.so*' -o -path '*/libexec/*' -o -path '*/bin/*' \) -exec sh -c 'head -c4 "$1" | grep -q ELF' _ {} \; -print
}
: > "$work.bundled"
changed=1
while [ "$changed" = 1 ]; do
    changed=0
    for f in $(elfs); do
        LD_LIBRARY_PATH="$stage/lib" ldd "$f" | awk '/=> \// { print $3 }' | while read -r dep; do
            is_system "$dep" && continue
            base="$(basename "$dep")"
            [ -e "$stage/lib/$base" ] && continue
            cp -L "$dep" "$stage/lib/$base"
            echo "$dep" >> "$work.bundled"
            echo 1 > "$work.changed"
        done
    done
    if [ -f "$work.changed" ]; then changed=1; rm "$work.changed"; fi
done

# Find everything relative to where the archive is unpacked.
for f in $(elfs); do
    case "$f" in
        "$stage"/lib/gio/modules/*) rpath='$ORIGIN/../..' ;;
        "$stage"/lib/wpe-webkit-2.0/injected-bundle/*) rpath='$ORIGIN/../..' ;;
        "$stage"/lib/*) rpath='$ORIGIN' ;;
        "$stage"/libexec/*) rpath='$ORIGIN/../../lib' ;;
        "$stage"/bin/*) rpath='$ORIGIN/../lib' ;;
    esac
    chmod u+w "$f"
    patchelf --set-rpath "$rpath" "$f"
done
strip --strip-unneeded "$stage"/lib/*.so* "$stage"/lib/gio/modules/*.so 2>/dev/null || true
strip "$stage"/libexec/wpe-webkit-2.0/* "$stage"/bin/* 2>/dev/null || true

# Licences: WebKit's, ours, and each bundled package's copyright file.
src="$work/wpewebkit-$WEBKIT_VERSION"
mkdir -p "$stage/share/licenses/webkit"
cp "$src"/Source/WebCore/LICENSE-* "$src"/Source/WTF/LICENSE-* "$stage/share/licenses/webkit/" 2>/dev/null || true
for d in "$src"/Source/ThirdParty/*/; do
    for l in "$d"LICENSE* "$d"COPYING*; do
        [ -f "$l" ] && cp "$l" "$stage/share/licenses/webkit/$(basename "$d")-$(basename "$l")"
    done
done
cp "$here/LICENSE" "$stage/share/licenses/pomme-web-LICENSE"
cp "$here/NOTICE.md" "$stage/NOTICE.md"
{
    echo "# Shared libraries bundled from the build machine ($(. /etc/os-release; echo "$PRETTY_NAME"))."
    echo "# Each line: library, Debian/Ubuntu package, package version. The source of"
    echo "# every package is in the distribution's archive (apt-get source <package>=<version>)."
    sort -u "$work.bundled" | while read -r lib; do
        pkg="$(dpkg -S "$(readlink -f "$lib")" 2>/dev/null | head -n1 | cut -d: -f1 || true)"
        [ -z "$pkg" ] && pkg="$(dpkg -S "$lib" 2>/dev/null | head -n1 | cut -d: -f1 || true)"
        ver="$( [ -n "$pkg" ] && dpkg-query -W -f='${Version}' "$pkg" 2>/dev/null || true)"
        echo "$(basename "$lib") ${pkg:-unknown} ${ver:-unknown}"
        if [ -n "$pkg" ] && [ -f "/usr/share/doc/$pkg/copyright" ]; then
            cp "/usr/share/doc/$pkg/copyright" "$stage/share/licenses/$pkg.copyright"
        fi
    done
} > "$stage/share/licenses/bundled-libraries.txt"
rm -f "$work.bundled"

echo "$tag" > "$stage/VERSION"
tar -C "$out" -cJf "$out/$name.tar.xz" "$name"
(cd "$out" && sha256sum "$name.tar.xz" > "$name.tar.xz.sha256")

# The corresponding source: the upstream release, our patches, the C API and
# these scripts, which together rebuild the binaries above. Every platform's
# build makes the same one, so CI makes it on one only (SOURCE_ARCHIVE=0).
if [ "${SOURCE_ARCHIVE:-1}" = 0 ]; then
    echo "Packaged $out/$name.tar.xz"
    exit 0
fi
srcname="pomme-web-$tag-source"
srcstage="$out/$srcname"
rm -rf "$srcstage"
mkdir -p "$srcstage"
cp "$work/wpewebkit-$WEBKIT_VERSION.tar.xz" "$srcstage/"
(cd "$here" && git ls-files -z | xargs -0 cp --parents -t "$srcstage")
tar -C "$out" -cJf "$out/$srcname.tar.xz" "$srcname"
(cd "$out" && sha256sum "$srcname.tar.xz" > "$srcname.tar.xz.sha256")
rm -rf "$srcstage"

echo "Packaged $out/$name.tar.xz"
du -sh "$stage" "$out/$name.tar.xz"
