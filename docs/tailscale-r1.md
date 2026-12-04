# Tailscale on the HiBy R1

## Target and transport

The [upstream Tailscale v1.106.4 MIPS little-endian archive](https://pkgs.tailscale.com/stable/tailscale_1.106.4_mipsle.tgz)
contained a 42,188,717-byte daemon and a 35,028,847-byte CLI. Its static ELF
uses MIPS32 O32 and software floating point. The Sonix build pins the release
source archive's SHA-256, uses Go 1.27.4 and targets
`CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat`. The resulting
daemon is 17,170,623 bytes. Its static linkage avoids glibc dependencies.
The [Tailscale Services client requirements](https://tailscale.com/docs/features/tailscale-services#step-4-access-tailscale-services-from-other-devices)
allow Service routes in this version with general route acceptance off.

The checked-in R1 `xImage-R1` is Linux 4.4.94-sonix, SHA-256
`9222276c59d7bc9ffb8594106475b986bf66066c4f8f4db99c6fb34cb4fc64f6`. The
same bytes are in the published Sonix v1.3.3 R1 image. It has no embedded
kernel config. The decompressed image's kallsyms include the O32 `mmap2`,
`clone`, `futex`, `epoll`, `eventfd2`, `getrandom` and IPv4 routing
entry points. Go 1.27.4 uses the older futex and timer syscalls on kernels
before Linux 5.1. No built-in TUN symbols or packaged `tun.ko` were found.
Sonix normally gets IPv4 and resolver settings from Wi-Fi DHCP. The
existing SonixLink listener binds TCP 7800 on all IPv4 interfaces. AirPlay,
DLNA, Wi-Fi transfer and any stock listeners also need to remain on the
existing LAN path. [Go runtime source](https://github.com/golang/go/blob/go1.27.4/src/runtime/os_linux32.go)

The reduced daemon uses the control plane's DNS records and a userspace
route. The stock SOCKS5 proxy can fall back to the system dialer when
the destination is missing from its tailnet data. The Sonix daemon instead
accepts the LocalAPI dial upgrade over an owner-only Unix socket and
uses the resolved address directly in the userspace stack. Missing names
and routes fail before opening an origin socket. The HTTP client opens that
tunnel for both API and file POSTs, then uses its existing TLS client with
the original hostname for SNI and certificate verification.

Review the daemon source pin and dial change in
[`scripts/tailscale`](../scripts/tailscale), the process and socket lifecycle
in [`tailscale.c`](../sonix-player/src/system/net/tailscale.c), and the
connection selection in [`http.c`](../sonix-player/src/system/net/http.c) and
[`subsonicpage.c`](../sonix-player/src/gui/streaming/subsonicpage.c). The
state directory is `/usr/data/sonix-tailscale` with mode 0700,
and the control socket is beneath the owner-only
`/run/sonix-tailscale` directory. The enrollment URL is shown as a QR code
and kept in memory. The daemon uses the image's certificate bundle and
has remote logging disabled. Sonix discards the daemon's standard output
and error streams.

## R1 acceptance checks

1. Confirm the test image matches the R1 hardware revision and keep the
   currently working firmware available for recovery. Start with Tailscale
   off. Check ordinary Wi-Fi, DNS, routes, local playback, and any enabled
   LAN features. Record `uname -a`, `/proc/meminfo`, `/proc/swaps`,
   `ip route` or `/proc/net/route`, `/etc/resolv.conf` and local listeners.
2. On an authorized disposable tailnet, enable the option, scan the QR code
   and check both the approval and connected states. Verify the USB shell
   can see the owner-only directories and that an ordinary LAN client
   sees the same application listeners as before. Use the resolver
   and route records from step 1 to check that association is unaffected.
3. Enter the test Service's HTTPS address. Check the clock and CA bundle,
   then verify browse, raw playback and a qualifying listen reaching
   Aurral once. Repeat with the wrong hostname or trust chain, a missing
   Service, and a denied client. The private Service path must fail
   without accepting the certificate or retrying over Wi-Fi directly.
4. Cancel a slow transfer, toggle Wi-Fi during progressive playback, and
   check that a canceled item cannot start after reconnect. Test a queued
   listen across reconnect and reboot with the same credentials. Let the
   player enter its normal screen-off/standby behavior and verify DNS,
   range of playback controls, resume, and shutdown. Toggle Tailscale
   off and confirm its process exits. Turn it back on and confirm the
   saved identity reconnects. Remove the local identity, reboot, and
   confirm enrollment is required again.
5. On the R1, time power-on to usable UI with the option off and on, then
   time Wi-Fi association to successful access to the named Service.
   During idle, playback, reconnect, and suspend/resume, record
   `MemAvailable`, zram usage, OOM messages and the daemon's
   `VmRSS`, `RssAnon` and `RssFile` from `/proc/<pid>/status`. Compare
   battery drain over identical screen-off idle and streaming intervals
   with the same brightness, volume, Wi-Fi and audio. Repeat on a
   relay-only connection if that is a typical path.

Only use the existing private service after device enrollment and access
are authorized. A working fixture does not establish access to a particular
tailnet or device.


## Verification record

| Check | Result |
| --- | --- |
| `scripts/tailscale/build-r1.sh` | Reproducible, stripped Tailscale v1.106.4 binary with the pinned Go toolchain. |
| `readelf -hAl sonix-packer/tailscaled` | ELF32 little-endian MIPS32 O32, software floating point, no interpreter. |
| `python3 scripts/check_languages.py` | 1,290 keys in both firmware overlays. The new messages use English text in the other language packs. |
| `docker exec -w /src/sonix-player sonix-subsonic-verify make host -j8` | Linux simulator built. |
| `docker exec sonix-subsonic-verify python3 /src/scripts/tests/check_subsonic.py` | Direct and private transport passed. Includes unavailable daemon, unrouteable Service, certificate trust/name, redirects, file cancellation, reconnect and one submitted listen. |
| `docker exec -w /work/sonix-r1 sonix-subsonic-verify make target -j8` and `make check-abi` in the same directory | Built the MIPS32r2 player and launcher. The player has no dependency on glibc symbols later than 2.22. |
| `sonix-packer/sonix_firmware_packer.sh --tailscale --strip-debug-tools` in a temporary packer copy with HiBy R1 stock 2.0, MD5 `c9577de224859fc76272ca340ed6eb82` | Generated the R1 image. The SquashFS uses 256 KiB LZO blocks and takes 47,054,848 of 47,185,920 partition bytes. |
| `qemu-mipsel -cpu 24Kc ./sonix-tailscaled --version` and a disposable two-node control-plane fixture | Reached a synthetic named Service over HTTPS using the actual MIPS daemon and rejected a missing name. The missing name was rejected by the private dial endpoint. |
| `pnpm exec vp test run --project integration .tests/subsonic/sonix-tailnet.tmp.int.test.ts -t 'records one Sonix outbox listen' --testTimeout 90000` in the isolated Aurral v3.1.0 archive | The Sonix outbox used the MIPS daemon and fixture Service to reach Aurral. The database had one row with the original timestamp after two drain attempts. The temporary test was removed. |

Separately, a 56 MiB Malta VM running Linux 4.9.58 booted the reduced
Tailscale build in userspace mode without network hardware. Before login
it used 15,580 KiB resident (14,464 KiB file-backed and 1,116 KiB anonymous).
Those figures cover daemon startup on a different board and kernel.
Measure real boot time, RAM pressure during playback, and battery drain on
the R1 before using the optional image regularly.

The verified R1 image's SHA-256 is
`3ade90b8e2adfd86018275e948917464ecb2fa09a5b54f04a272a16cc0d065c2` and its
OTA build stamp is `041220261435`. The SquashFS MD5 matched its OTA manifest,
and the hashes of the extracted daemon and player matched the build outputs.
The image includes the existing R1 kernel from the Sonix checkout. It
requires hardware validation on the intended R1 revision.
