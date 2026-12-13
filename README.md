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

Kernel updates rebuild the modules. If something is wrong at boot, the login message says what. `apt remove` undoes it all.

## Immich

Follow [Immich's hardware transcoding guide](https://docs.immich.app/features/hardware-transcoding) with `rkmpp`. H.264, HEVC and VP9 are decoded and encoded in hardware. AV1, MPEG-4 and 10-bit video of 720p or less are decoded in software, and HDR is tone mapped on the CPU.

## Limits

- Programs with access to these devices are trusted: the hardware can be made to read and write other clients' buffers.
- Use librknnrt 2.3.2. Version 2.3.0, which Immich's `rknn` machine learning image has, can freeze the board.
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
