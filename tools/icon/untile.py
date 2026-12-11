# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
# Usage: python3 -I tools/icon/untile.py ICON.bin OUT.png row ps5   (the game layout; needs Pillow)
# untile.py IN OUT.png [order]: game icon bytes (BC7, 256x256, 16 tiles of 64x64, tiles row by row,
# blocks row by row inside a tile) -> PNG, decoded by Pillow through a DX10 DDS header.
import io, struct, sys
from PIL import Image
data = open(sys.argv[1], 'rb').read()
order = sys.argv[3] if len(sys.argv) > 3 else 'row'
inner = sys.argv[4] if len(sys.argv) > 4 else 'row'
W = H = 256
BW = W // 4
lin = bytearray(len(data))
for t in range(16):
    if order == 'row':
        tx, ty = t % 4, t // 4
    else:
        tx, ty = (t & 1) | ((t >> 1) & 2), ((t >> 1) & 1) | ((t >> 2) & 2)
    for b in range(256):
        if inner == 'row':
            ix, iy = b % 16, b // 16
        elif inner == 'ps5':  # found by findswz.py: bits y0 y1 x0 x1 y2 x2 y3 x3
            xb, yb = (2, 3, 5, 7), (0, 1, 4, 6)
            ix = sum(((b >> xb[k]) & 1) << k for k in range(4))
            iy = sum(((b >> yb[k]) & 1) << k for k in range(4))
        else:  # Morton / Z order: even bits = x, odd bits = y
            ix = sum(((b >> (2 * k)) & 1) << k for k in range(4))
            iy = sum(((b >> (2 * k + 1)) & 1) << k for k in range(4))
        bx, by = tx * 16 + ix, ty * 16 + iy
        src = t * 4096 + b * 16
        dst = (by * BW + bx) * 16
        lin[dst:dst + 16] = data[src:src + 16]
hdr = struct.pack('<4s7I44s', b'DDS ', 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000, H, W, len(lin), 0, 1, b'\0' * 44)
hdr += struct.pack('<II4s5I', 32, 0x4, b'DX10', 0, 0, 0, 0, 0)   # DDS_PIXELFORMAT: FourCC DX10
hdr += struct.pack('<5I', 0x1000, 0, 0, 0, 0)                     # caps, caps2..4, reserved2
hdr += struct.pack('<IIIII', 98, 3, 0, 1, 0)  # DXGI_FORMAT_BC7_UNORM, TEXTURE2D
img = Image.open(io.BytesIO(hdr + bytes(lin)))
img.load()
img.convert('RGBA').save(sys.argv[2])
print(img.size, img.mode)
