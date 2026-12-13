# Development

## Layout

- `drivers/`: `rk-vcodec` (MPP), `rga3` and `rknpu`, each a kernel module's sources. Its `Kbuild` defines its config values, and is the only place they're set. [`drivers/origins.txt`](../drivers/origins.txt) pins the vendor commit MPP and RGA were imported from (rknpu is a fork, no longer tracked); each change since is a commit.
- `dkms/`, `Makefile`: the package around them (`make deb`, `make install`): maintainer scripts, the boot check, the udev rule, the blacklist, and `overlays/`, the codec and RGA3 nodes.
- `tests/`: `dkms-check.sh` (the package against Armbian's kernels), `kunit/` (in QEMU), `board/` (on the board) and `abuse/` (bad requests, which `board/` runs).
- `uboot/`: Armbian's U-Boot with our patches.
- `tools/`: the version and the report of new vendor commits.

## Build

With Docker and [mise](https://mise.jdx.dev), on any OS (`mise tasks`):

- `deb`: the package (`make deb`) into `out/`. Its version and file times come from git and the builder image is pinned, so a commit always builds the same file.
- `dkms-check`: installs it against Armbian's headers packages (`package[=version]`, default the newest `current`), checks the build, that the modules it blacklists aren't built in, the overlay on the matching DTB, and its removal.
- `kunit`: the test kernel, the drivers against it, and their KUnit suites in QEMU; results in `out/kunit/`.
- `uboot`: Armbian's U-Boot with our patches, in Armbian's builder image, into `out/`. Arguments after `--` go to `compile.sh`.
- `board-test`: installs the package on the board over ssh, reloads the modules, and tests the NPU, codecs, RGA and bad requests, with the command to roll back. `OPI5_SSH` is the ssh command (default `ssh root@orangepi5pro.lan`; set your own in `mise.local.toml`). `-- --no-install` tests what's installed, for after a reboot.
- `abuse-tests` (static arm64), `vendor-report`, `lint`, `shell`, `clean`.

**CI.** `check.yml` runs on every push and every third day: lint; `kunit`; the U-Boot build; and `dkms-check` against Armbian's newest `current` and `edge` on apt and `current` on beta.armbian.com, where kernels land first. `current` on apt must pass; `edge`, and beta outside the schedule, only warn. A scheduled failure opens an issue, closed by the next pass, and the schedule also reports new vendor commits to the files `drivers/` imports (`tools/vendor-report.sh`). To release, push a tag `vX.Y.Z` on `main`: `build.yml` builds both packages and publishes them, with notes GitHub writes from the merged pull requests. Commits follow [Conventional Commits](https://www.conventionalcommits.org), checked by hk (`hk install` sets up the local hooks).

**Updates.** On Tuesdays, Renovate opens one pull request moving Armbian's tag and the builder image together, and one for everything else (tooling, and the test kernel on 6.18.y).

**Vendor code.** The `vendor` branch has Rockchip's MPP and RGA files untouched. To update: commit a newer version of them there, naming its commit, then `git merge vendor` on a branch, move the pins in `drivers/origins.txt`, and test. Merge that pull request with a merge commit: a squash loses the base the next merge needs.
