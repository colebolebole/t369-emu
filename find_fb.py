"""Find 240x320 RGB565 frame buffers in a PSRAM dump and save the best candidates as PNG.

usage: python find_fb.py <ram.bin> <out_prefix> [base_hex=30000000] [width=240] [height=320]
A row counts as "image-like" when it has several distinct colours and neighbouring pixels are
mostly similar. The longest runs of such rows (at 4-byte alignments) are reported and rendered.
"""
import sys
import numpy as np
from PIL import Image


def rgb565(a):
    r = ((a >> 11) & 0x1F) * 255 // 31
    g = ((a >> 5) & 0x3F) * 255 // 63
    b = (a & 0x1F) * 255 // 31
    return np.stack([r, g, b], axis=-1).astype(np.uint8)


def main(path, prefix, base="30000000", w="240", h="320"):
    base, w, h = int(base, 16), int(w), int(h)
    raw = np.fromfile(path, dtype=np.uint8)
    raw = raw[: len(raw) // 2 * 2]
    stride = w * 2
    found = []
    for align in range(0, stride, 4):
        n = (len(raw) - align) // stride
        rows = raw[align: align + n * stride].view("<u2").reshape(n, w).astype(np.int32)
        distinct = (np.diff(np.sort(rows, axis=1), axis=1) != 0).sum(axis=1)
        g = (rows >> 5) & 0x3F
        smooth = np.abs(np.diff(g, axis=1)).mean(axis=1)
        good = (distinct >= 3) & (smooth < 6)
        # longest runs of good rows
        run = 0
        for i, ok in enumerate(good):
            if ok:
                run += 1
            else:
                if run >= h // 2:
                    found.append((run, base + align + (i - run) * stride))
                run = 0
        if run >= h // 2:
            found.append((run, base + align + (n - run) * stride))
    found.sort(reverse=True)
    seen = []
    for run, addr in found:
        if any(abs(addr - s) < stride * 8 for s in seen):
            continue
        seen.append(addr)
        if len(seen) > 8:
            break
        off = addr - base
        rows = min(h, run)
        px = raw[off: off + rows * stride].view("<u2").reshape(rows, w)
        out = f"{prefix}_{addr:08x}.png"
        Image.fromarray(rgb565(px.astype(np.int32))).resize((w * 2, rows * 2), Image.NEAREST).save(out)
        print(f"{addr:08x}: {run} image-like rows -> {out}")


if __name__ == "__main__":
    main(*sys.argv[1:])
