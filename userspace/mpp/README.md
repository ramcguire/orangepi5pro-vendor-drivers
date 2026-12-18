# MPP: a workaround for malformed AV1

Rockchip's userspace MPP (`librockchip_mpp`) hangs on malformed AV1, such as a corrupt or
truncated upload. Its parser retries the same bytes forever at 100% CPU, ignoring SIGTERM,
so only SIGKILL ends it. The loop never reaches the driver, so the kernel can't stop it.

With AV1 decoded in hardware, one such file hangs its Immich transcode job until the
container restarts. That's why the package leaves AV1 off by default
([README](../../README.md#av1)). If you turn it on, these patches are the workaround until a
fixed MPP ships: the parser gives up on an OBU it can't parse, so the decode ends in
seconds instead of hanging.

The patches fix it the same way on two bases:

| Patch | Base | For |
| --- | --- | --- |
| `jellyfin-mpp-next.patch` | nyanmisaka/rk-mirrors `jellyfin-mpp-next` (`a9380ef`, `848b885f`) | Immich, whose Jellyfin FFmpeg bundles this MPP |
| `develop.patch` | rockchip-linux/mpp `develop` (1.1.0 to `9b56348c`) | upstream, and FFmpeg built against Rockchip's MPP |

Neither is upstream or packaged yet.

## Immich

Build the library at the commit Immich bundles. v4.0.0's `librockchip_mpp` (jellyfin-ffmpeg
8.1.3-2) reports `848b885`, v3.4.2's `a9380ef`; Jellyfin doesn't pin it, so check each Immich
release:

```sh
git init mpp && cd mpp
git fetch --depth=1 https://github.com/nyanmisaka/rk-mirrors.git 848b885f95587994a53216e435f650041a894e31
git checkout FETCH_HEAD && git apply ../jellyfin-mpp-next.patch
cmake -B b -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DBUILD_TEST=OFF
make -C b -j8 rockchip_mpp
```

Then mount it over the container's copy in `immich-server`'s `volumes` (`.so.1` is a link to `.so.0`):

```yaml
volumes:
  - /path/to/librockchip_mpp.so.0:/usr/lib/jellyfin-ffmpeg/lib/librockchip_mpp.so.0:ro
```

Built on the board (Debian trixie, like the container), it matches Immich's copy's soname,
dependencies (libc, libm) and exports. Tested in `immich-server:v3.4.2`: corrupt clips end
in seconds instead of hanging; AV1, HEVC and H.264 still decode bit-exact. Rebuild it when
Immich moves to another MPP commit, and drop the mount once Immich's own MPP has the fix.
