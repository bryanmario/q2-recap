"""font.bin: the letters Recap draws, baked from two TrueType faces (Inter SemiBold and Regular) at the
sizes its screens use, an alpha byte a pixel. Run when a size, the faces or the letters change;
the build itself needs no Python.

    python3 tools/font.py Inter-SemiBold.ttf Inter-Regular.ttf

Layout, little-endian: u32 count of sets, then a 12-byte header a set (u8 weight: 0 semibold, 1
regular; u8 px; u8 ascent; u8 line height; u32 glyph count; u32 offset of its glyph table), the
glyph tables (12 bytes a glyph, sorted by code point: u16 code point, u8 advance, u8 width,
u8 height, s8 left, s8 top from the line's top, u8 the advance's 1/256 px, u32 offset of its pixels), the pixels."""
import pathlib
import struct
import sys
from PIL import Image, ImageDraw, ImageFont

HERE = pathlib.Path(__file__).parent
BIG = 8
BASIC = [chr(c) for c in range(32, 127)] + list('\u2019\u2018\u201c\u201d\u2013\u2014\u2026\u00b7\u2022')
FULL = (BASIC + [chr(c) for c in range(0xa1, 0x180)] + [chr(c) for c in range(0x386, 0x3cf)]
        + [chr(c) for c in range(0x400, 0x460)] + ['\u20ac', '\u2122'])
LATIN = BASIC + [chr(c) for c in range(0xa1, 0x180)]
DATES = sorted(set('0123456789 \u2013JanFebMarAprMayJunJulAugSepOctNovDec'))
# (weight, px, letters): names of songs, albums and artists take FULL; fixed words take BASIC
SETS = [(0, 15, FULL), (0, 17, FULL), (0, 19, FULL), (0, 21, FULL), (0, 24, LATIN), (0, 30, LATIN), (0, 36, LATIN), (0, 48, BASIC)]
SETS += [(0, px, DATES) for px in (38, 42, 46, 50, 54, 58)] + [(1, 15, BASIC), (1, 17, FULL)]


def has(face, ch):
    try:
        from fontTools.ttLib import TTFont
    except ImportError:
        return True
    cmap = has.cache.setdefault(face, TTFont(face).getBestCmap())
    return ord(ch) in cmap


has.cache = {}


def bake(face, px, letters):
    font = ImageFont.truetype(face, px * BIG, layout_engine=ImageFont.Layout.BASIC)  # drawn large, then reduced: no hinting
    ascent, descent = (round(v / BIG) for v in font.getmetrics())
    pad = px
    glyphs = []
    for ch in sorted(set(letters), key=ord):
        if not has(face, ch):
            continue
        im = Image.new('L', ((4 * px + 2 * pad) * BIG, (3 * px + 2 * pad) * BIG))
        ImageDraw.Draw(im).text((pad * BIG, (pad + ascent) * BIG), ch, font=font, fill=255, anchor='ls')
        im = im.reduce(BIG)
        box = im.getbbox()
        adv = round(font.getlength(ch) / BIG * 256)
        if box:
            x0, y0, x1, y1 = box
            glyphs.append((ord(ch), adv, x1 - x0, y1 - y0, x0 - pad, y0 - pad, im.crop(box).tobytes()))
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
            out += struct.pack('<HBBBbbBI', cp, adv >> 8, gw, gh, max(-128, min(127, left)),
                               max(-128, min(127, top)), adv & 255, table + len(pixels))
            pixels += bits
    out += pixels
    (HERE.parent / 'font.bin').write_bytes(out)
    print(f'font.bin: {len(baked)} sets, {len(out)} bytes')


if __name__ == '__main__':
    main()
