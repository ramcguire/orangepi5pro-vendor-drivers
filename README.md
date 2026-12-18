# orangepi5pro-vendor-drivers

Hardware video transcoding and the NPU on the **Orange Pi 5 Pro** (RK3588S), on stock Armbian: Rockchip's vendor drivers as DKMS modules for its `current` (6.18) and `edge` (7.3) kernels. The main goal is [Immich](https://immich.app) with hardware transcoding, out of the box.

- **MPP** (`/dev/mpp_service`, group `video`): the video decoders and encoders.
- **RGA** (`/dev/rga`, group `video`): scaling and colour conversion.
- **RKNPU** (`/dev/rknpu`, group `render`): the NPU, for Rockchip's `librknnrt`.

## Install

```sh
curl -fLO https://github.com/ramcguire/orangepi5pro-vendor-drivers/releases/latest/download/orangepi5pro-vendor-drivers.deb
sudo apt install ./orangepi5pro-vendor-drivers.deb
sudo reboot
```

Kernel updates rebuild the modules, and an upgrade of this package loads at the next reboot. If something is wrong at boot, the login message says what. `apt remove` undoes it all.

## Immich

Follow [Immich's hardware transcoding guide](https://docs.immich.app/features/hardware-transcoding) with `rkmpp`. H.264, HEVC and VP9 are decoded and encoded in hardware. MPEG-4 and 10-bit video of 720p or less are decoded in software, as is AV1 unless [turned on](#av1), and HDR is tone mapped on the CPU, or [the GPU](#hdr-tone-mapping-on-the-gpu). What's tested, with which FFmpeg: [compatibility](docs/compatibility.md).

### AV1

Decoding AV1 in hardware is off by default. Rockchip's MPP library, which Immich's FFmpeg uses, hangs on some malformed AV1: the transcode never ends, and holds an Immich job until the container restarts. Off, Immich decodes AV1 in software, where a malformed file just fails, but each transcode takes about 5.5 of the 8 cores instead of under half of one.

To turn it on:

```sh
echo 'options rk_vcodec av1=1' | sudo tee /etc/modprobe.d/orangepi5pro-vendor-drivers-av1.conf
sudo reboot
```

`cat /sys/module/rk_vcodec/parameters/av1` then says `Y`. Delete the file and reboot to turn it off. Until Immich bundles a fixed MPP, [our patched build](userspace/mpp/README.md) works around the hang.

### HDR tone mapping on the GPU

Optional: Arm's Mali driver (kbase) in place of panthor, so that Immich tone maps HDR with OpenCL. That's about twice as fast as on the CPU, on a quarter of the CPU time (4K HDR10 to 1080p: 80 fps on 0.8 of a core, against 42 fps on 3.5). It needs Arm's proprietary `libmali`, and while it's installed Mesa has no GPU driver, so no desktop acceleration.

```sh
curl -fLO https://github.com/ramcguire/orangepi5pro-vendor-drivers/releases/latest/download/orangepi5pro-vendor-drivers-gpu.deb
curl -fLO https://github.com/tsukumijima/libmali-rockchip/releases/download/v1.9-1-20260312-bd33ee2/libmali-valhall-g610-g13p0-gbm_1.9-1_arm64.deb
sudo apt install ./orangepi5pro-vendor-drivers-gpu.deb ./libmali-valhall-g610-g13p0-gbm_1.9-1_arm64.deb
sudo reboot
```

Then in Immich's `hwaccel.transcoding.yml`, uncomment the three lines under `rkmpp` that Immich's guide names, and change the `/etc/OpenCL` one to the package's: `libmali`'s own names a library Immich doesn't mount.

```yaml
      - /dev/mali0:/dev/mali0
      - /usr/share/orangepi5pro-vendor-drivers-gpu/OpenCL:/etc/OpenCL:ro
      - /usr/lib/aarch64-linux-gnu/libmali.so.1:/usr/lib/aarch64-linux-gnu/libmali.so.1:ro
```

The driver is [our fork](https://github.com/ramcguire/mali-dkms) of [ginkage/mali-dkms](https://github.com/ginkage/mali-dkms), Rockchip's kbase for mainline kernels. `apt remove orangepi5pro-vendor-drivers-gpu` and a reboot give the GPU back to panthor.

## Limits

- Programs with access to these devices are trusted: the hardware can be made to read and write other clients' buffers.
- Prefer librknnrt 2.3.2. Version 2.3.0, which Immich's `rknn` machine learning image has, froze the board with earlier builds of the driver. It works now, but has only passed a 41-minute soak.
- The RGA keeps buffers that a program names by fd mapped between jobs, which makes 4K scaling about twice as fast. A program that writes or reads those buffers with the CPU must sync them with `DMA_BUF_IOCTL_SYNC`, as FFmpeg does, or it may see stale pixels. If one doesn't, `echo 0 | sudo tee /sys/module/rga3/parameters/keep_mappings` turns keeping off (`options rga3 keep_mappings=0` in `/etc/modprobe.d/` to keep it off). This option is temporary.
- Don't suspend: Armbian 6.18 hangs on resume on this board, with or without these drivers.

## U-Boot

On about half of the boots, Armbian's U-Boot leaves Ethernet missing in Linux. Releases have a fixed `linux-u-boot-orangepi5pro-current`. This writes it to the card or eMMC Armbian boots from, as root, after saving what's there:

```sh
apt install ./linux-u-boot-orangepi5pro-current_*.deb
apt-mark hold linux-u-boot-orangepi5pro-current
dev=/dev/$(lsblk -ndo pkname "$(findmnt -no SOURCE /)")
dd if="$dev" of=/root/bootarea.img bs=512 count=32768
. /usr/lib/u-boot/platform_install.sh && write_uboot_platform "$DIR" "$dev"
```

To undo it: `dd if=/root/bootarea.img of="$dev" bs=32k skip=1 seek=1 count=511 conv=notrunc`.

## More

[Development](docs/development.md). GPL-2.0 ([LICENSE](LICENSE)); the drivers' files keep their own SPDX headers.
