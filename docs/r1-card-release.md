# Signed card updates for the Broadcom HiBy R1

The release bundle carries the firmware and optional Tailscale and Syncthing
packages. A release public key is part of the read-only player firmware. Keep
the matching private key on the build machine, outside the checkout and the
release. Card packages contain executables and licenses. Their signatures
bind the digest to the firmware variant or add-on type.

## Prepare and apply the card

On the computer, use the public key from your trusted build configuration.
The staging command checks each selected package and copies it to the mounted
card. Eject the card cleanly before using it on the player.

```sh
scripts/r1/prepare-r1-card stage ./release /Volumes/R1 \
    --key /path/to/trusted-release.pub.pem --device r1-broadcom
```

Open **Settings → System → Update firmware → From SD card** with the card
inserted. If Tailscale was enabled, the new firmware imports the signed
package on its first normal boot and starts with the existing identity.
Otherwise, select **Wireless → Tailscale → Install from microSD** when needed.
The installed service can run with the card removed.

On **Wireless → Syncthing**, choose **Install from microSD** or **Update from
microSD**. The update checks internal free space before copying, verifies
the signed digest while copying, and pauses sync only when the replacement
is ready to publish. The previous executable stays installed if there is
insufficient space. Replacement needs space for a temporary package plus
the userdata reserve. The temporary file takes the executable's place
after verification.

Pairing keys and configuration stay in internal storage. Music and the sync
index stay on the card. Keep the package on the card until the receiver starts.
If the copy is interrupted, apply the package again.

For a Syncthing-only release, add `--only syncthing` to the staging command.
The same action in Wireless applies the update without a firmware reboot.

For the compact firmware, the same staging command copies an optional font
set to `.local/fonts/sonix` on the card. The regular Japanese and Korean
faces remain in firmware. They cover the bold sizes when the optional faces
are unavailable. The e-book reader uses its interface font when it cannot
find Bookerly. Restart Sonix with the card inserted to discover its UI fonts.

## Build a local release

Build the firmware with `sonix_firmware_packer.sh --r1-broadcom-only
--r1-release-key /path/to/release.pub.pem` and the normal Broadcom packaging
options. Add `--r1-card-fonts ./card-fonts` for the optional card faces.
With FontTools installed in the packer environment, `--r1-compact-bold`
keeps the original bold glyphs used by translations and common scripts,
and uses synthetic weight on the full regular face for other glyphs.
Use `--r1-rootfs-32k` for a matched 32 KiB LZO trial with the same kernel.
The R1 pins playback and rendering code at startup. Other player code stays
pageable, and shared-library code is pinned as it is used. For a full-lock
comparison, build a clean target with `make target R1_HOT_CODE_LOCK=0` and
compare it under audio playback, UI activity, and network sync on the same R1.
Use the kernel's `Mlocked` total to measure resident locked memory.
Build the player-matched daemon with `scripts/tailscale/build-r1.sh`.
Use the verified official Linux `mipsle` Syncthing executable or a verified
[browser asset trial](syncthing-r1.md#browser-asset-trials). Make the read-only
packages with the corresponding license files.

```sh
scripts/r1/make-addon tailscale tailscaled tailscaled.LICENSE tailscale.squashfs
scripts/r1/make-addon syncthing syncthing syncthing.LICENSE syncthing.squashfs
scripts/r1/prepare-r1-card seal ./release --key /path/to/release.pem \
    --firmware r1-broadcom.upt --tailscale tailscale.squashfs \
    --syncthing syncthing.squashfs --fonts ./card-fonts
```
