"""art.bin: the pictures Recap draws, packed from art/. Run when one changes; the build itself needs
no Python for it. Five 52 px squares in RGBA, in this order, then the streak's bolt, its alpha only."""
import pathlib
from PIL import Image

HERE = pathlib.Path(__file__).parent.parent
out = b''
for name in ('last-7', 'last-30', 'last-90', 'year', 'saved'):
    im = Image.open(HERE / 'art' / f'{name}.png').convert('RGBA')
    assert im.size == (52, 52), name
    out += im.tobytes()
im = Image.open(HERE / 'art' / 'bolt.png').convert('RGBA')
assert im.size == (19, 28)
out += im.getchannel('A').tobytes()
(HERE / 'art.bin').write_bytes(out)
print(f'art.bin: {len(out)} bytes')
