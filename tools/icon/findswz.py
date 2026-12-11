# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# findswz.py IN: find the bit interleave of the 16x16-block tile swizzle (and the tile order)
# that makes neighbouring 4x4 blocks fit best. Blocks are decoded once by Pillow (as a 4-px
# wide strip), then placements are scored by edge differences.
import io, itertools, struct, sys
from PIL import Image
data = open(sys.argv[1], 'rb').read()
n = len(data) // 16
hdr = struct.pack('<4s7I44s', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000, 4 * n, 4, len(data), 0, 1, b'\0' * 44)
hdr += struct.pack('<II4s5I', 32, 0x4, b'DX10', 0, 0, 0, 0, 0) + struct.pack('<5I', 0x1000, 0, 0, 0, 0)
hdr += struct.pack('<IIIII', 98, 3, 0, 1, 0)
img = Image.open(io.BytesIO(hdr + data)).convert('RGB')
px = img.load()
def blk(i):  # 4x4 pixels of block i (rows)
    return [[px[x, 4 * i + y] for x in range(4)] for y in range(4)]
B = [blk(i) for i in range(n)]
def d(a, b): return sum(abs(p - q) for u, v in zip(a, b) for p, q in zip(u, v))
R = [[b[y][3] for y in range(4)] for b in B]; Lf = [[b[y][0] for y in range(4)] for b in B]
Bo = [b[3] for b in B]; T = [b[0] for b in B]
def score(place):  # place[i] = (bx, by)
    pos = {place[i]: i for i in range(n)}
    s = 0
    for (x, y), i in pos.items():
        j = pos.get((x + 1, y))
        if j is not None: s += d(R[i], Lf[j])
        j = pos.get((x, y + 1))
        if j is not None: s += d(Bo[i], T[j])
    return s
results = []
for xpos in itertools.combinations(range(8), 4):  # which of the 8 index bits are x bits
    ypos = [k for k in range(8) if k not in xpos]
    def inner(b):
        return (sum(((b >> xpos[k]) & 1) << k for k in range(4)), sum(((b >> ypos[k]) & 1) << k for k in range(4)))
    # score inside tiles only (tile placement unknown yet): tile t at (16*t, 0) side by side, far apart
    place = []
    for i in range(n):
        t, b = divmod(i, 256)
        ix, iy = inner(b)
        place.append((t * 100 + ix, iy))
    results.append((score(place), xpos))
results.sort()
for sc, xp in results[:5]: print('x bits at', xp, 'score', sc)
best = results[0][1]
ypos = [k for k in range(8) if k not in best]
print('best: x bits', best, 'y bits', tuple(ypos))
