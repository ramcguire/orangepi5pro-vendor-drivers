# Development

## Layout

- `drivers/`: `rk-vcodec` (MPP), `rga3` and `rknpu`, each a kernel module's sources. All three started as vendor code and are ours now.
- `dkms/`, `Makefile`: the package around them (`make deb`, `make install`): maintainer scripts, the boot check, the udev rule, the blacklist, and `overlays/`, the codec and RGA3 nodes.
- `tests/`: `dkms-check.sh` (the package against Armbian's kernels), `kunit/` (in QEMU), `board/` (on the board), `abuse/` (bad requests, which `board/` runs) and `compat/` (FFmpeg's builds and Immich, on the board).
- `uboot/`: Armbian's U-Boot with our patches.
- `tools/`: the version and the list of Rockchip's new commits.

## Build

With Docker and [mise](https://mise.jdx.dev), on any OS (`mise tasks`):

- `deb`: the package (`make deb`) into `out/`. Its version and file times come from git and the builder image is pinned, so a commit always builds the same file.
- `dkms-check`: installs it against Armbian's headers packages (`package[=version]`, default the newest `current`), checks the build, that the modules it blacklists aren't built in, the overlay on the matching DTB, and its removal.
- `kunit`: the test kernel, the drivers against it, and their KUnit suites in QEMU; results in `out/kunit/`.
- `uboot`: Armbian's U-Boot with our patches, in Armbian's builder image, into `out/`. Arguments after `--` go to `compile.sh`.
- `board-test`: installs the package on the board over ssh, reloads the modules, and tests the NPU, codecs, RGA and bad requests, with the command to roll back. `OPI5_SSH` is the ssh command (default `ssh root@orangepi5pro.lan`; set your own in `mise.local.toml`). `-- --no-install` tests what's installed, for after a reboot.
- `compat`: tests FFmpeg, ffmpeg-rockchip, Jellyfin's FFmpeg and Immich on the board's installed package, and writes `compatibility.md`, unless a result isn't the one `tests/compat/` expects. It needs Docker and its compose plugin there (`apt install docker.io docker-compose` on Debian), starts Docker for the run if it's stopped, and runs its own Immich beside any other. The versions are in `tests/compat/versions`; run it after Renovate bumps them, and before a release.
- `vendor-log`, `lint`, `shell`, `clean`.

**CI.** `check.yml` runs on every push and every third day: lint; `kunit`; the U-Boot build; and `dkms-check` against Armbian's newest `current` and `edge` on apt and `current` on beta.armbian.com, where kernels land first. `current` on apt must pass; `edge`, and beta outside the schedule, only warn. A scheduled failure opens an issue, closed by the next pass. To release, push a tag `vX.Y.Z` on `main`: `build.yml` builds both packages and publishes them, with notes GitHub writes from the merged pull requests. Commits follow [Conventional Commits](https://www.conventionalcommits.org), checked by hk (`hk install` sets up the local hooks).

**Updates.** On Tuesdays, Renovate opens one pull request moving Armbian's tag and the builder image together, and one for everything else (tooling, and the test kernel on 6.18.y).

**Rockchip's commits.** MPP and RGA aren't merged with Rockchip's tree. Now and then, `mise run vendor-log` lists its commits since our last review, to pick from by hand.
