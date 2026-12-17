#!/usr/bin/env python3
"""Corrupt an AV1 IVF the ways that hang MPP's AV1 parser, keeping the first frame:

  av1-corrupt.py <in.ivf> <out dir>

writes noise.ivf (bit flips), half.ivf (each frame cut in half) and ff.ivf (0xff after 64
bytes). The same every time."""

import random
import struct
import sys
from pathlib import Path


def frames(data):
    pos = 32
    while pos + 12 <= len(data):
        size = struct.unpack_from("<I", data, pos)[0]
        yield data[pos + 4:pos + 12], data[pos + 12:pos + 12 + size]
        pos += 12 + size


def noise(rng, data):
    data = bytearray(data)
    for _ in range(max(1, len(data) // 200)):
        data[rng.randrange(len(data))] ^= 1 << rng.randrange(8)
    return bytes(data)


WAYS = {
    "noise": noise,
    "half": lambda rng, data: data[:max(1, len(data) // 2)],
    "ff": lambda rng, data: data[:64] + b"\xff" * (len(data) - 64) if len(data) > 64 else data,
}


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    source = Path(sys.argv[1]).read_bytes()
    for name, way in WAYS.items():
        rng, out = random.Random(1), [source[:32]]
        for i, (pts, data) in enumerate(frames(source)):
            data = data if i == 0 else way(rng, data)
            out.append(struct.pack("<I", len(data)) + pts + data)
        (Path(sys.argv[2]) / f"{name}.ivf").write_bytes(b"".join(out))


if __name__ == "__main__":
    main()
