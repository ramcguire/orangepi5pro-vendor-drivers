# Mainline

Why this project keeps Rockchip's drivers, and what in mainline would retire them. Read on 2026-12-06, at Linux v6.18 to v7.4-rc5.

## Why the vendor drivers

Immich needs hardware encode and `.rknn` models, and mainline has neither:

| Use | Mainline kernel | Userspace |
| --- | --- | --- |
| H.264 / HEVC decode, 10-bit | rkvdec (VDPU381), one core, from v7.0 (Armbian backports it to 6.18) | GStreamer's `v4l2codecs`; FFmpeg only through the unmerged v4l2-request [PR](https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/20847); not Jellyfin |
| AV1 decode | Hantro (VPU981), up to 4K, 10-bit | GStreamer |
| H.264 / HEVC encode | None: no VEPU580 driver, and the stateless encode uAPI is still an RFC | — |
| Scale, colour conversion | RGA3 from v7.2, one core, 8-bit only | GStreamer's `v4l2convert`; no FFmpeg filter |
| NPU | `rocket` | Mesa's Teflon: TFLite only, no `.rknn` |

Each of these retires part of the project:
- rkvdec and RGA multi-core in mainline (series posted, not merged);
- a stateless encode uAPI, then a VEPU580 driver (none posted);
- FFmpeg merging v4l2-request;
- dma-buf import and per-task interrupt masks in `rocket`.

## Mainline's nodes

rknpu binds mainline's `rockchip,rk3588-rknn-core` nodes, which removed the vendor NPU node and its workarounds. MPP and RGA still bind vendor nodes from the overlay: mainline has no encoder or RKVDEC CCU node, and RGA3's nodes only came in v7.2, so a port would move the adaptation from the DT into the drivers without removing anything.

Armbian 6.18's `vdec` nodes use the deprecated register order, and its `vdec1_mmu` has interrupt 96, `vdec0_mmu`'s (mainline: 98). Mainline puts `vdec1` at `fdc40000`, the vendor DT at `fdc48000`, which works here.

## librknnrt on rocket

librknnrt 2.3.2 calls `open`, `ioctl` and `mmap` through libc, so a preloaded shim could translate it to `rocket`. Its uAPI gets in the way: no dma-buf import (no zero-copy), the interrupt mask fixed to the DPU (tasks ending on the PPU would hang until the reset), one task per kick, 500 ms per job, no core choice, and no error reporting. About 2k lines of C emulating an undocumented runtime: not a production path.

## Driver facts

- MPP looks clocks and resets up by name; a missing one only logs, and the core then hangs at its first job. RKVDEC2 and RKVENC2 pick their probe path from the node name (`ccu`, `core`).
- RKVDEC2 needs the CCU, and its clock, to use both cores.
- Multi-RGA takes clocks in bulk and no resets, and numbers cores by probe order, which mainline's node order matches.
- An NPU core's `srst_a`/`srst_h` also clears its IOMMU, which then passes addresses through untranslated until its group is detached and reattached.
- An NPU IOMMU fault only interrupts while bit 16 of the core's interrupt mask is set, and librknnrt sets `0x300`: without the driver adding it, faults end in the job timeout. rk_iommu's handler acks the fault first, so an interrupt with none of the core's bits is the fault.
- A driver matching mainline's compatible competes with mainline's own; only a blacklist decides, and only while both are modules.

## What userspace needs from the kernel

- MPP queries the commands it can use only if `/proc/mpp_service/supports-cmd` exists: keep `ROCKCHIP_MPP_PROC_FS` on.
- librga submits asynchronously with out-fences: keep `ROCKCHIP_RGA_ASYNC` on.
- Jellyfin's MPP, which Immich bundles, uses DMA heaps only if all four vendor heaps exist; mainline has only `system`, so it allocates dumb buffers from `/dev/dri/card0`, which must be rockchip-drm (the package loads panthor after it). Rockchip's own MPP and librknnrt use `/dev/dma_heap/system`.
- Dumb buffers ignore MPP's DMA32 flag, and RGA2 refuses buffers above 4 GB, so formats only RGA2 handles can fail on boards with more [inference]; `-afbc rga` keeps the work on RGA3.
