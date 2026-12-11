#!/bin/sh
# Build the optional TCP-only MIPS service. It is installed outside the OTA.
set -eu

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 OUTPUT" >&2
    exit 2
fi

version=2.2.0
source_sha=53366a604eb942cb2a5b327912a6b94d70f9e47503503fbc5b045de2b6d307cb
export GOTOOLCHAIN=local GOWORK=off GOFLAGS=-mod=readonly
if [ "$(go env GOVERSION)" != go1.27.4 ]; then
    echo "Install Go 1.27.4 before building the Syncthing package." >&2
    exit 1
fi
if ! command -v zig >/dev/null || [ "$(zig version)" != 0.17.1 ]; then
    echo "Install Zig 0.17.1 for the soft-float MIPS musl toolchain." >&2
    exit 1
fi

case "$1" in
    /*) output=$1 ;;
    *) output="$(pwd)/$1" ;;
esac
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
curl -fsSL "https://codeload.github.com/syncthing/syncthing/tar.gz/refs/tags/v$version" -o "$work/source.tgz"
printf '%s  %s\n' "$source_sha" "$work/source.tgz" | shasum -c -
tar -xzf "$work/source.tgz" -C "$work"
cd "$work/syncthing-$version"
go generate ./lib/api/auto

export GOOS=linux GOARCH=mipsle GOMIPS=softfloat CGO_ENABLED=1
export CC="zig cc -target mipsel-linux-musleabi -mcpu=mips32r2"
export CGO_CFLAGS="-O2 -g0"
flags="-s -w -linkmode external -extldflags '-static -Wl,--strip-all'"
flags="$flags -X github.com/syncthing/syncthing/lib/build.Version=v$version"
flags="$flags -X github.com/syncthing/syncthing/lib/build.User=sonix"
go build -trimpath -buildvcs=false -tags sqlite_omit_load_extension,sqlite_dbstat,netgo,osusergo,noupgrade,noquic \
    -ldflags "$flags" -o "$work/syncthing" ./cmd/syncthing
install -m 755 "$work/syncthing" "$output"
