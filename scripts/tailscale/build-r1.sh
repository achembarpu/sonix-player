#!/bin/sh
# Build the small userspace daemon used by the optional R1 firmware.
set -eu

version=1.106.4
source_sha=6bfa4ff98d97323bce5d6628b02263f6aa01ca9e956bcea1483ac8f68165a66b
export GOTOOLCHAIN=local GOWORK=off GOFLAGS=-mod=readonly
if [ "$(go env GOVERSION)" != go1.27.4 ]; then
    echo "Install Go 1.27.4 before building the R1 daemon." >&2
    exit 1
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH= cd -- "$script_dir/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
curl -fsSL "https://codeload.github.com/tailscale/tailscale/tar.gz/refs/tags/v$version" -o "$work/source.tgz"
printf '%s  %s\n' "$source_sha" "$work/source.tgz" | shasum -c -
tar -xzf "$work/source.tgz" -C "$work"
cd "$work/tailscale-$version"
patch -p1 < "$script_dir/private-dial.patch"
patch -p1 < "$script_dir/private-transfer.patch"
patch -p1 < "$script_dir/control-tls-timeout.patch"
# Bound packet queues, per-connection TCP buffers and endpoint diagnostics on the R1.
patch -p1 < "$script_dir/r1-packet-memory.patch"
mkdir -p ipn/ipnlocal/sonixtransfer
cp "$script_dir/transfer/"*.go ipn/ipnlocal/sonixtransfer/
cp "$script_dir/sonix_transfer.go" "$script_dir/sonix_transfer_test.go" ipn/ipnlocal/
cp "$script_dir/sonix_transfer_api.go" ipn/localapi/
cp "$script_dir/sonix_proxy.go" cmd/tailscaled/proxy.go
cp "$script_dir/sonix_control_tls_test.go" net/dnscache/
tags=$(go run ./cmd/featuretags --min --add=netstack,nattraversal,tailnetlock,acme,outboundproxy)
CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat go build -trimpath -buildvcs=false \
    -tags="$tags" -ldflags="-s -w -X tailscale.com/version.shortStamp=$version -X tailscale.com/version.longStamp=$version" \
    -o "$work/tailscaled" ./cmd/tailscaled
install -m 755 "$work/tailscaled" "$repo_dir/sonix-packer/tailscaled"
install -m 644 LICENSE "$repo_dir/sonix-packer/tailscaled.LICENSE"
