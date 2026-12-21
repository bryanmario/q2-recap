"""font.bin: the letters Recap draws, baked from two TrueType faces (a bold and a regular) at the
sizes its screens use, an alpha byte a pixel. Run when a size, the faces or the letters change;
the build itself needs no Python.

    python3 tools/font.py BOLD.ttf REGULAR.ttf

Layout, little-endian: u32 count of sets, then a 12-byte header a set (u8 weight: 0 bold, 1
regular; u8 px; u8 ascent; u8 line height; u32 glyph count; u32 offset of its glyph table), the
glyph tables (12 bytes a glyph, sorted by code point: u16 code point, u8 advance, u8 width,
u8 height, s8 left, s8 top from the line's top, u8 zero, u32 offset of its pixels), the pixels."""
import pathlib
import struct
import sys
from PIL import Image, ImageDraw, ImageFont

HERE = pathlib.Path(__file__).parent
BASIC = [chr(c) for c in range(32, 127)] + list('\u2019\u2018\u201c\u201d\u2013\u2014\u2026\u00b7\u2022')
FULL = (BASIC + [chr(c) for c in range(0xa1, 0x180)] + [chr(c) for c in range(0x386, 0x3cf)]
        + [chr(c) for c in range(0x400, 0x460)] + ['\u20ac', '\u2122'])
# (weight, px, letters): names of songs, albums and artists take FULL; fixed words take BASIC
SETS = [(0, 13, FULL), (0, 14, FULL), (0, 15, FULL), (0, 16, FULL), (0, 17, FULL), (0, 20, FULL), (0, 22, FULL),
        (0, 30, BASIC), (0, 32, BASIC), (0, 34, BASIC),
        (1, 11, BASIC), (1, 12, FULL), (1, 13, FULL), (1, 14, FULL), (1, 15, FULL),
        (1, 38, BASIC), (1, 50, BASIC), (1, 76, BASIC)]


def has(face, ch):
    try:
        from fontTools.ttLib import TTFont
    except ImportError:
        return True
    cmap = has.cache.setdefault(face, TTFont(face).getBestCmap())
    return ord(ch) in cmap


has.cache = {}


def bake(face, px, letters):
    font = ImageFont.truetype(face, px)
    ascent, descent = font.getmetrics()
    pad = px
    glyphs = []
    for ch in sorted(set(letters), key=ord):
        if not has(face, ch):
            continue
        im = Image.new('L', (4 * px + 2 * pad, 3 * px + 2 * pad))
        ImageDraw.Draw(im).text((pad, pad + ascent), ch, font=font, fill=255, anchor='ls')
        box = im.getbbox()
        adv = max(1, round(font.getlength(ch)))
        if box:
            x0, y0, x1, y1 = box
            bits = im.crop(box).tobytes()
            glyphs.append((ord(ch), adv, x1 - x0, y1 - y0, x0 - pad, y0 - pad, bits))
        else:
            glyphs.append((ord(ch), adv, 0, 0, 0, 0, b''))
    return ascent, ascent + descent, glyphs


def main():
    faces = sys.argv[1:3]
    baked = [(w, px) + bake(faces[w], px, letters) for w, px, letters in SETS]
    head = 4 + 12 * len(baked)
    table = head
    offs = []
    for _, _, _, _, glyphs in baked:
        offs.append(table)
        table += 12 * len(glyphs)
    out = bytearray(struct.pack('<I', len(baked)))
    for (w, px, ascent, line, glyphs), off in zip(baked, offs):
        out += struct.pack('<BBBBII', w, px, ascent, line, len(glyphs), off)
    pixels = bytearray()
    for _, _, _, _, glyphs in baked:
        for cp, adv, gw, gh, left, top, bits in glyphs:
            out += struct.pack('<HBBBbbBI', cp, min(adv, 255), gw, gh, max(-128, min(127, left)),
                               max(-128, min(127, top)), 0, table + len(pixels))
            pixels += bits
    out += pixels
    (HERE.parent / 'font.bin').write_bytes(out)
    print(f'font.bin: {len(baked)} sets, {len(out)} bytes')


if __name__ == '__main__':
    main()
