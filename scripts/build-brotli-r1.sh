#!/bin/sh
# Build the optional font decoder with the player toolchain, without the encoder.
set -eu

version=1.2.0
sha=816c96e8e8f193b40151dad7e8ff37b1221d019dbcb9c35cd3fadbfe6477dfec
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
packer="$repo/sonix-packer"
toolchain="$repo/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

if [ "$#" -eq 1 ]; then
    cp "$1" "$work/source.tgz"
elif [ "$#" -eq 0 ]; then
    curl -fsSL "https://codeload.github.com/google/brotli/tar.gz/refs/tags/v$version" -o "$work/source.tgz"
else
    echo "usage: $0 [brotli-source.tar.gz]" >&2
    exit 2
fi
printf '%s  %s\n' "$sha" "$work/source.tgz" | shasum -c -
tar -xzf "$work/source.tgz" -C "$work"
cd "$work/brotli-$version"
"${toolchain}-gcc" -Os -march=mips32r2 -mno-madd4 -fPIC -ffunction-sections -fdata-sections -I c/include \
    -shared -Wl,--gc-sections,-soname,libsonix-brotlidec.so -o "$work/libsonix-brotlidec.so" c/common/*.c c/dec/*.c
"${toolchain}-strip" --strip-unneeded --remove-section=.pdr "$work/libsonix-brotlidec.so"
bad=$("${toolchain}-readelf" --dyn-syms -W "$work/libsonix-brotlidec.so" |
    awk '{ for (i = 1; i <= NF; i++) if ($i ~ /@GLIBC_[0-9]/) {
        split($i, a, "[_.]"); if (a[2] > 2 || (a[2] == 2 && a[3] > 22)) print $i
    } }')
if [ -n "$bad" ]; then
    printf '%s\n' "$bad" >&2
    exit 1
fi
install -m 755 "$work/libsonix-brotlidec.so" "$packer/libsonix-brotlidec.so"
install -m 644 LICENSE "$packer/brotli.LICENSE"
