# Experimental XZ root filesystem on the HiBy R1

XZ changes the on-flash root filesystem encoding. The kernel mounts that
filesystem before starting any userspace process, so the XZ decoder must be
built into the kernel. The current Sonix kernel enables only LZO for SquashFS.
Keep the same Linux 4.4.94 board support, device tree, memory layout and module
ABI, and build XZ alongside LZO so the new kernel can also read existing images.
The compressed root filesystem uses 256 KiB blocks. The XZ decoder and block
cache affect RAM use and read latency, especially during boot and first-time
font and library reads. [Linux SquashFS documentation](https://www.kernel.org/doc/html/latest/filesystems/squashfs.html)

## Build the kernel

The current Sonix R1 kernel came from hiby-custom-kernel revision
`57f39303f145de8c11ccb6651f2a46952fcfd952`. It needs Ingenic's original
`ingenic-linux-kernel4.4.94-x1600-v6.0-20240606.tar.bz2`, which includes the
vendor kernel source and the MIPS GCC 7.2 toolchain. Obtain the archive and
check it against the SDK share's `md5sum.txt`. Keep the SDK and its extracted
files outside this repository. [Pinned build kit](https://github.com/xpg109329/hiby-custom-kernel/tree/57f39303f145de8c11ccb6651f2a46952fcfd952) · [Ingenic SDK listing](https://forum.ingenic.com/official-docs/id-414.html)

Put the SDK and the audited HiBy R1 stock 2.0 `r1_original.upt` in a scratch
directory. The stock image has MD5 `c9577de224859fc76272ca340ed6eb82`.
Create the Docker builder and use a separate volume for this build. Set
`sonix` to the absolute path of this Sonix checkout.

```sh
git clone https://github.com/xpg109329/hiby-custom-kernel.git
git -C hiby-custom-kernel checkout 57f39303f145de8c11ccb6651f2a46952fcfd952
python3 hiby-custom-kernel/tools/extract-stock.py r1 r1_original.upt
cp "$sonix/sonix-packer/kernel/r1-squashfs-xz.config" hiby-custom-kernel/configs/
docker build --platform linux/amd64 -t sonix-r1-kbuild hiby-custom-kernel/docker
docker run --platform linux/amd64 --rm -e LOCALVERSION= \
  -v "$PWD":/work -v sonix-r1-xz-kbuild:/build sonix-r1-kbuild \
  bash /work/hiby-custom-kernel/build.sh --model r1 --name r1-xz \
  --fragment r1-parity.config --fragment r1-ram.config \
  --fragment r1-brcmfmac.config --fragment r1-squashfs-xz.config
```

Inspect `out/config-r1-xz` and `out/report-r1-xz.txt` in the kernel kit. Both
SquashFS decoders must be built in. Check that the open modules used by Sonix
have kernel release `4.4.94-sonix` and that the report finds their imported
symbols. The R1 stock AIC modules use release `4.4.94+`. Support for the AIC
board requires a separate radio integration and hardware test.

## Build and verify the experimental OTA

Copy the path to the freshly built `out/xImage-r1-xz`. From `sonix-packer/`, run
the normal packer with that kernel specified explicitly. The packer checks the
uImage header and CRCs, the R1 device tree, the embedded config, and the
compiled SquashFS decoder entries. It then
packages the kernel and XZ filesystem together in `r1-xz-experimental.upt`.
Ordinary builds continue to use LZO.

```sh
./sonix_firmware_packer.sh --r1-xz-kernel /path/to/hiby-custom-kernel/out/xImage-r1-xz
```

Check both images against the OTA manifest and verify the packaged filesystem
with `unsquashfs`. Hardware validation starts with recovery and a known-good
R1 OTA ready on a separate card. On the first test use an R1 revision that
already runs the normal Sonix image. Check boot, display and touch, SD access,
audio playback, Wi-Fi and Bluetooth, then compare boot time and available RAM
with the LZO image. Test rollback through recovery before relying on the build.
