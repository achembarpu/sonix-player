# Tailscale on the HiBy R1

## Target and transport

The [upstream Tailscale v1.106.4 MIPS little-endian archive](https://pkgs.tailscale.com/stable/tailscale_1.106.4_mipsle.tgz)
contained a 42,188,717-byte daemon and a 35,028,847-byte CLI. Its static ELF
uses MIPS32 O32 and software floating point. The Sonix build pins the release
source archive's SHA-256, uses Go 1.27.4 and targets
`CGO_ENABLED=0 GOOS=linux GOARCH=mipsle GOMIPS=softfloat`. The resulting
daemon is 18,022,591 bytes and retains Tailnet Lock verification. Its static linkage avoids glibc dependencies.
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
connection selection in [`http.c`](../sonix-player/src/system/net/http.c).
On the player, use **Wireless → Tailscale** for the daemon and
**Subsonic → Connection** for music-server credentials. The
state directory is `/usr/data/sonix-tailscale` with mode 0700. The control
socket has mode 0600 beneath the owner-only `/run/sonix-tailscale` directory.
The worker uses a compact enrollment status endpoint and starts the daemon
without inherited player sockets. When Wi-Fi Transfer is inactive, the daemon
enforces outbound-only tailnet traffic even when a saved profile allows
incoming connections. With the Tailscale route selected and Wi-Fi Transfer
active, the tailnet policy authorizes peers, and the node's TCP 443 serves
the same Sonix browser page with microSD-only file operations. Sonix stops
the LAN listener before opening the tailnet route.
Clients on the player can use the loopback SOCKS5 listener with explicitly
configured tailnet destinations. An unreadable
or corrupt state store blocks daemon startup. Local control replies have
deadlines so a stalled daemon cannot hold up the worker indefinitely. When
connected, the supervisor checks every ten seconds in the background. Opening
Tailscale settings or a Wi-Fi address change wakes it immediately. The
enrollment URL is shown as a QR code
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
   off and confirm its process exits. Turn it back on immediately and confirm
   a new process reconnects with the saved identity. Verify that a permitted
   tailnet peer still cannot connect to SonixLink on the R1. Remove the local
   identity, reboot, and confirm enrollment is required again. Repeat using
   factory reset on a disposable device. For a test tailnet with Tailnet Lock,
   check the signed-device enrollment flow and access to a signed Service host.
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


## Review verification

The player and firmware checks ran in the local Linux verification container.
The emulated tailnet used a disposable in-container control server and DERP
relay on an internal Docker network with no default route.

| Check | Result |
| --- | --- |
| `python3 scripts/check_languages.py` | Both overlays passed with 1,292 English keys. |
| `python3 scripts/tests/check_tailscale.py` | Rapid off/on, Wi-Fi restart, enrollment retry, failed settings write during identity removal, interrupted removal, rollback and shutdown passed. |
| `python3 scripts/tests/check_subsonic.py` | Direct and tailnet TLS, malformed and stalled LocalAPI replies, cancellation, history retries and no replay after an ambiguous response passed. |
| `make host -j8` and `make target -j8 ROCKBOX_TOOLCHAIN_DIR=/work/sonix-r1/rockbox-toolchain FREETYPE_PREFIX=/work/sonix-r1/freetype-target AUDIO_PREFIX=/work/sonix-r1/audio-target` from `sonix-player/` | Linux simulator and R1 binaries built. The target ABI check found no symbols later than glibc 2.22. |
| `scripts/tailscale/build-r1.sh` and `readelf -hAl sonix-packer/tailscaled` | Go 1.27.4 built the pinned v1.106.4 daemon as 32-bit little-endian MIPS O32 with soft float and no interpreter. |
| `qemu-mipsel -cpu 24Kc ./sonix-tailscaled` with the isolated control-plane fixture | After restart with a saved profile, verified TLS to a named Service, fail-closed missing-name handling, a mode-0600 LocalAPI socket and blocked inbound connections with ShieldsUp false in the saved profile. A corrupt state store blocked startup and was kept for recovery. |
| `sonix-packer/sonix_firmware_packer.sh --tailscale --strip-debug-tools` with the HiBy R1 stock 2.0 base | Packed 46,583,808 of 47,185,920 rootfs bytes, with 588 KiB free. Both OTA chunk checksum chains, the R1 kernel and the packaged daemon and license verified. |

The reviewed image's SHA-256 is
`daf47c3c5eb8bc40580ea34fc6f457cd05739e651a7b6394c19289eab04b3d81`.
It was inspected offline. Device enrollment, boot and playback remain
hardware acceptance checks.

## Prior verification and size measurements

| Check | Result |
| --- | --- |
| `scripts/tailscale/build-r1.sh` | Reproducible, stripped Tailscale v1.106.4 binary with the pinned Go toolchain. |
| `readelf -hAl sonix-packer/tailscaled` | ELF32 little-endian MIPS32 O32, software floating point, no interpreter. |
| `python3 scripts/check_languages.py` | 1,292 keys in both firmware overlays. The new messages use English text in the other language packs. |
| `docker exec -w /src/sonix-player sonix-subsonic-verify make host -j8` | Linux simulator built. |
| `docker exec sonix-subsonic-verify python3 /src/scripts/tests/check_tailscale.py` | Passed listener isolation, sign-in retry, Wi-Fi restart, disable, identity removal, interrupted removal, shutdown and firmware rollback. |
| `docker exec sonix-subsonic-verify python3 /src/scripts/tests/check_subsonic.py` | Direct and private transport passed. Includes unavailable daemon, missing route, TLS trust and hostname checks, SNI, redirects, cancellation before the tunnel opens and during a stream, reconnect and one submitted listen. |
| `docker exec -w /work/sonix-r1 sonix-subsonic-verify make target -j8` and `make check-abi` in the same directory | Built the MIPS32r2 player and launcher. The player has no dependency on glibc symbols later than 2.22. |
| `sonix-packer/sonix_firmware_packer.sh --tailscale --strip-debug-tools` in a temporary packer copy with HiBy R1 stock 2.0, MD5 `c9577de224859fc76272ca340ed6eb82` | Generated the R1 image. The SquashFS uses 256 KiB LZO blocks and takes 46,579,712 of 47,185,920 partition bytes. The packer also rejected a missing stock image, an old daemon protocol and a non-MIPS daemon in the previous review. |
| `qemu-mipsel -cpu 24Kc ./sonix-tailscaled --version` and a disposable two-node control-plane fixture | Reached a synthetic named Service over HTTPS and rejected a missing name. The compact status was 39 bytes with a 14,887-byte full status, the socket was mode 0600, and a corrupt persistent state prevented startup. |
| Upstream `go test ./tka` and `ipnlocal-review.test -test.run '^TestTKA'` in Linux | Passed. A preliminary macOS run of `TestTKAForceDisable` was unable to initialize its fake network engine because the operation was denied. |
| `pnpm exec vp test run --project integration .tests/subsonic/sonix-tailnet.tmp.int.test.ts -t 'records one Sonix outbox listen' --testTimeout 90000` in the isolated Aurral v3.1.0 archive | The Sonix outbox used the MIPS daemon and fixture Service to reach Aurral. The database had one row with the original timestamp after two drain attempts. The temporary test was removed. |

Separately, a 56 MiB Malta VM running Linux 4.9.58 booted the reduced
Tailscale build in userspace mode without network hardware. Before login
it used 15,968 KiB resident (14,844 KiB file-backed and 1,124 KiB anonymous).
Those figures cover daemon startup on a different board and kernel.
This test covers the daemon independently of booting the firmware image. Measure real boot time, RAM pressure during playback, and
battery drain on the R1 before using the optional image regularly.

The earlier R1 image's SHA-256 was
`60ce149f7ace2798da39416f45d68930257ca051dbeddd1d0d4c3f0d0b8b6091` and its
OTA build stamp is `041220261707`. The SquashFS MD5 matched its OTA manifest.
Comparing the extracted rootfs with the previous image confirmed the 46
removed paths all belonged to the standalone `ntpd`, the dormant BlueZ OBEX
daemon and libical libraries, and the BlueZ test suite. The player, daemon,
kernel, both radio families, and `ntpdate` match the previous image byte
for byte. A build with only `--strip-debug-tools` retained the 46 paths.
That Tailscale rootfs had 592 KiB free, up from 32 KiB.

Disabling Go inlining would save about 1 MiB more, but the 32 MiB HTTPS
transfer through the isolated Service took 8.9–11.6 seconds with that
build versus 2.8–3.1 seconds with the current daemon under QEMU user-mode
MIPS. The firmware keeps the existing daemon build. Actual playback, RAM
and battery performance still need hardware validation.
