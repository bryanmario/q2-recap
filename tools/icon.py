"""Recap's icons, drawn with Pillow: icon.png (52 px) and icon-40.png for Q2 Pod's rows, and
pane.png (96 px, white on clear) for Home's pane. Five bars, the tallest lit, as the minutes screen."""
import pathlib
from PIL import Image, ImageDraw

HERE = pathlib.Path(__file__).parent.parent
S = 8  # drawn large, then reduced
BARS = (0.45, 0.62, 1.0, 0.55, 0.8)


def bars(d, x0, y0, w, h, lit, dim):
    n, gap = len(BARS), w * 0.09
    bw = (w - gap * (n - 1)) / n
    for i, f in enumerate(BARS):
        x = x0 + i * (bw + gap)
        d.rounded_rectangle((x, y0 + h * (1 - f), x + bw, y0 + h), radius=bw * 0.28, fill=lit if f == 1.0 else dim)


def tile(px):
    n = px * S
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    grad = Image.new('RGBA', (n, n))
    g = ImageDraw.Draw(grad)
    top, bottom = (0xb4, 0x6c, 0xf0), (0x7a, 0x2f, 0xc4)
    for y in range(n):
        t = y / (n - 1)
        g.line((0, y, n, y), fill=tuple(round(a + (b - a) * t) for a, b in zip(top, bottom)) + (255,))
    mask = Image.new('L', (n, n), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, n - 1, n - 1), radius=n * 0.22, fill=255)
    im.paste(grad, (0, 0), mask)
    bars(ImageDraw.Draw(im), n * 0.2, n * 0.24, n * 0.6, n * 0.52, (255, 255, 255, 255), (255, 255, 255, 150))
    return im.resize((px, px), Image.LANCZOS)


def pane(px):
    n = px * S
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    bars(ImageDraw.Draw(im), n * 0.08, n * 0.12, n * 0.84, n * 0.76, (255, 255, 255, 255), (255, 255, 255, 150))
    return im.resize((px, px), Image.LANCZOS)


tile(52).save(HERE / 'icon.png')
tile(40).save(HERE / 'icon-40.png')
pane(96).save(HERE / 'pane.png')
print('icon.png icon-40.png pane.png')
