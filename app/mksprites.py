#!/usr/bin/env python3
"""Groove: the application's sprite files from groove-1024.png.

Strada's sprite maker (riscos-webkit package/minibrowser/icon/mksprites.py,
the owner's, BSD-2-Clause), for Groove's icon (the owner's, 26 Dec 2026).

  mksprites.py OUT_DIR    writes !Sprites,ff9 and !Sprites11,ff9

The sprite is as big as the artwork itself: the transparent border round
it is cropped off first. Each file holds !groove (the application's icon)
and sm!groove (its small icon), as 32 bits a pixel (&00BBGGRR words) with an
8-bit alpha mask (bit 31 of the mode word; RISC OS 5.2x and Select's
SpriteExtend), so that the outline blends into whatever is behind it:
!Sprites 40 and 20 pixels wide at 90 dpi, !Sprites11 80 and 40 at 180 dpi.
The Wimp picks the file for the screen; the icon bar icon asks for the
sprite's size (main.c), so either fits.

Copyright (c) 2026 Andrew Youll. BSD-2-Clause."""
import os, struct, sys
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = Image.open(os.path.join(HERE, 'groove-1024.png')).convert('RGBA')

ARTWORK = SOURCE.crop(SOURCE.getchannel('A').point(lambda v: 255 if v > 16 else 0).getbbox())

def sprite(name, width, mode):
    height = round(ARTWORK.height * width / ARTWORK.width)
    # premultiplied, so that the outline keeps its own colour at the edges
    im = ARTWORK.convert('RGBa').resize((width, height), Image.LANCZOS).convert('RGBA')
    words = width  # 32 bits a pixel: a word each
    mask_bytes = (width + 3) & ~3  # 8 bits a pixel, each row a whole number of words
    image = bytearray()
    mask = bytearray()
    for y in range(height):
        row = bytearray(mask_bytes)
        for x in range(width):
            r, g, b, a = im.getpixel((x, y))
            if not a:
                r = g = b = 0
            row[x] = a
            image += struct.pack('<I', r | g << 8 | b << 16)
        mask += row
    header_size = 44
    total = header_size + len(image) + len(mask)
    header = struct.pack('<I12s7I', total, name.encode().ljust(12, b'\0'),
                         words - 1, height - 1, 0, 31,
                         header_size, header_size + len(image), mode | 1 << 31)
    return header + bytes(image) + bytes(mask)

def area(sprites):
    body = b''.join(sprites)
    # The file is a sprite area without its first word (the area's size)
    return struct.pack('<3I', len(sprites), 16, 16 + len(body)) + body

out = sys.argv[1] if len(sys.argv) > 1 else '.'
with open(os.path.join(out, '!Sprites,ff9'), 'wb') as f:
    f.write(area([sprite('!groove', 40, 0x301680B5), sprite('sm!groove', 20, 0x301680B5)]))
with open(os.path.join(out, '!Sprites11,ff9'), 'wb') as f:
    f.write(area([sprite('!groove', 80, 0x302D0169), sprite('sm!groove', 40, 0x302D0169)]))
