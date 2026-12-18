# Development

With Docker and [mise](https://mise.jdx.dev), on any OS. `mise tasks` lists everything.

| Directory | What | Task |
| --- | --- | --- |
| `drivers/` | The modules' sources; `drivers/mali` is a submodule, the GPU package's | `kunit`, `hw` (both in QEMU) |
| `dkms/` | The package around them | `deb`, `dkms-check` (against Armbian's kernels) |
| `dkms/gpu/` | The optional GPU package around kbase | `deb`, `dkms-check` |
| `tests/board/` | Tests on the board, over ssh | `board-test` |
| `tests/compat/` | FFmpeg and Immich on the board | `compat`, which writes `docs/compatibility.md` |
| `tests/soak/` | Immich's realtime HLS playback on the board; and hours of Immich, for big driver changes only | `hls`, `hls-report`; `soak`, `soak-status`, `soak-report` |
| `userspace/mpp/` | A workaround for MPP's AV1 parser hang on malformed AV1, not yet upstream | none |
| `uboot/` | Armbian's U-Boot with two patches | `uboot` |

Clone with `--recurse-submodules`, or run `git submodule update --init`, for the GPU package. The board's tests use `ssh root@orangepi5pro.lan`; set `OPI5_SSH` in `mise.local.toml` for another.

**The drivers are ours.** MPP and RGA come from Rockchip's `develop-6.1`, and RKNPU from [w568w/rknpu-module](https://github.com/w568w/rknpu-module) and [mack42/OrangePi5Pro](https://github.com/mack42/OrangePi5Pro). They're hardened, as any process with the devices could corrupt kernel memory, and have no code for other chips. `mise run vendor-log` lists Rockchip's new commits, to pick from by hand.

**kbase is ours too**, in [our fork](https://github.com/ramcguire/mali-dkms) of [ginkage/mali-dkms](https://github.com/ginkage/mali-dkms): fix it there, then move the submodule to the fix. Renovate leaves it alone.

**Releasing.** Push a tag `vX.Y.Z` on `main`. Commits follow [Conventional Commits](https://www.conventionalcommits.org); `hk install` sets up the hooks.

Why Rockchip's drivers and not mainline's, and what would change that: [mainline.md](mainline.md).
