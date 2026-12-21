"""A demo card for the preview pictures: a made-up year of listening to well-known songs, written
as Q2 Pod writes its scrobble log, and (with --covers) a cover for each album where Recap looks
for one. Nobody's real history is in it.

    python3 tools/demo_card.py OUT_FOLDER [--now UNIX_TIME] [--covers FOLDER_OF_JPGS]

A cover file is named "Artist - Album.jpg". It is cut square, sized to 160 px and saved as a
baseline JPEG under OUT/.coverflow/<key>.jpg, the key Q2 Pod's Cover Flow gives the album."""
import argparse
import pathlib
import random
import time

SONGS = [  # artist, album, title, seconds
    ('The Beatles', 'Abbey Road', 'Come Together', 259), ('The Beatles', 'Abbey Road', 'Something', 182),
    ('The Beatles', 'Abbey Road', 'Here Comes the Sun', 185), ('The Beatles', 'Let It Be', 'Let It Be', 243),
    ('The Beatles', 'Let It Be', 'Get Back', 189), ('The Beatles', 'Help!', 'Yesterday', 125),
    ('The Beatles', 'Rubber Soul', 'In My Life', 146), ('The Beatles', 'Revolver', 'Eleanor Rigby', 127),
    ('Michael Jackson', 'Thriller', 'Billie Jean', 294), ('Michael Jackson', 'Thriller', 'Beat It', 258),
    ('Michael Jackson', 'Thriller', 'Human Nature', 246), ('Michael Jackson', 'Bad', 'Man in the Mirror', 319),
    ('Michael Jackson', 'Bad', 'The Way You Make Me Feel', 298),
    ('Prince', 'Purple Rain', 'Purple Rain', 521), ('Prince', 'Purple Rain', 'When Doves Cry', 352),
    ('Prince', 'Purple Rain', 'Let\u2019s Go Crazy', 280),
    ('Whitney Houston', 'Whitney', 'I Wanna Dance with Somebody', 291),
    ('Whitney Houston', 'Whitney Houston', 'How Will I Know', 275),
    ('Madonna', 'Like a Prayer', 'Like a Prayer', 341), ('Madonna', 'True Blue', 'Papa Don\u2019t Preach', 269),
    ('a-ha', 'Hunting High and Low', 'Take On Me', 225), ('Tears for Fears', 'Songs from the Big Chair', 'Everybody Wants to Rule the World', 251),
    ('Tears for Fears', 'Songs from the Big Chair', 'Shout', 393),
    ('Toto', 'Toto IV', 'Africa', 295), ('Toto', 'Toto IV', 'Rosanna', 331),
    ('Daryl Hall & John Oates', 'Private Eyes', 'I Can\u2019t Go for That (No Can Do)', 307),
    ('The Police', 'Synchronicity', 'Every Breath You Take', 253),
    ('Phil Collins', 'Face Value', 'In the Air Tonight', 336),
    ('Journey', 'Escape', 'Don\u2019t Stop Believin\u2019', 251),
    ('Cyndi Lauper', 'She\u2019s So Unusual', 'Time After Time', 241),
    ('Sade', 'Diamond Life', 'Smooth Operator', 298), ('Sade', 'Love Deluxe', 'No Ordinary Love', 440),
    ('TLC', 'CrazySexyCool', 'Waterfalls', 279), ('TLC', 'CrazySexyCool', 'Creep', 268),
    ('TLC', 'FanMail', 'No Scrubs', 214),
    ('Boyz II Men', 'II', 'I\u2019ll Make Love to You', 247), ('Boyz II Men', 'Cooleyhighharmony', 'End of the Road', 350),
    ('Aaliyah', 'One in a Million', 'One in a Million', 270), ('Aaliyah', 'Aaliyah', 'Rock the Boat', 275),
    ('Mary J. Blige', 'My Life', 'Be Happy', 349), ('Mary J. Blige', 'My Life', 'I\u2019m Goin\u2019 Down', 222),
    ('Lauryn Hill', 'The Miseducation of Lauryn Hill', 'Doo Wop (That Thing)', 320),
    ('Lauryn Hill', 'The Miseducation of Lauryn Hill', 'Ex-Factor', 326),
    ('Brandy', 'Never Say Never', 'The Boy Is Mine', 295), ('Monica', 'The Boy Is Mine', 'Angel of Mine', 250),
    ('En Vogue', 'Funky Divas', 'My Lovin\u2019 (You\u2019re Never Gonna Get It)', 282),
    ('Toni Braxton', 'Secrets', 'Un-Break My Heart', 270), ('SWV', 'It\u2019s About Time', 'Weak', 293),
    ('Janet Jackson', 'janet.', 'That\u2019s the Way Love Goes', 265), ('Janet Jackson', 'Rhythm Nation 1814', 'Escapade', 284),
    ('Stevie Wonder', 'Songs in the Key of Life', 'Sir Duke', 234), ('Stevie Wonder', 'Songs in the Key of Life', 'Isn\u2019t She Lovely', 394),
    ('Earth, Wind & Fire', 'The Best of Earth, Wind & Fire, Vol. 1', 'September', 215),
    ('Fleetwood Mac', 'Rumours', 'Dreams', 257), ('Fleetwood Mac', 'Rumours', 'Go Your Own Way', 218),
    ('Queen', 'A Night at the Opera', 'Bohemian Rhapsody', 354), ('Queen', 'The Game', 'Another One Bites the Dust', 215),
    ('David Bowie', 'Let\u2019s Dance', 'Let\u2019s Dance', 458), ('Marvin Gaye', 'What\u2019s Going On', 'What\u2019s Going On', 233),
    ('Bill Withers', 'Still Bill', 'Lovely Day', 255),
]


def fnv(h, s):
    for b in s.encode('utf-8'):
        h = ((h ^ b) * 16777619) & 0xffffffff
    return (h * 16777619) & 0xffffffff


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('out')
    ap.add_argument('--now', type=int, default=int(time.time()))
    ap.add_argument('--covers')
    a = ap.parse_args()
    out = pathlib.Path(a.out)
    (out / '.q2' / 'data').mkdir(parents=True, exist_ok=True)
    random.seed(11)
    order = SONGS[:]
    random.shuffle(order)
    # the most played, in order, so the pictures lead with songs everyone knows; the rest fall as shuffled
    lead = ['Here Comes the Sun', 'Billie Jean', 'Waterfalls', 'Purple Rain', 'I Wanna Dance with Somebody',
            'Sir Duke', 'Dreams', 'Come Together', 'No Scrubs', 'Beat It', 'When Doves Cry', 'Like a Prayer']
    order.sort(key=lambda s: lead.index(s[2]) if s[2] in lead else len(lead))
    # a few far ahead; the Beatles on top
    weights = [1.0 / (i + 2) ** 0.8 * (2.2 if s[0] == 'The Beatles' else 1) for i, s in enumerate(order)]
    lines = ['#AUDIOSCROBBLER/1.1', '#TZ/UTC', '#CLIENT/Q2 Pod']
    plays = []
    for day in range(800, -1, -1):
        base = a.now - day * 86400
        month = time.gmtime(base).tm_mon
        if day > 45 and random.random() < 0.3:
            continue  # days off, so a streak is a real one
        pool = order if day < 150 else order[:len(order) * 2 // 3]  # some songs are new finds
        w = weights[:len(pool)]
        for _ in range(random.randint(5, 16) + (9 if month == 8 else 0) + (3 if day < 30 else 0)):
            hour = random.choices(range(24), [1, 1, 0, 0, 0, 1, 2, 3, 3, 2, 2, 3, 3, 3, 3, 3, 4, 5, 6, 6, 8, 10, 10, 6])[0]
            t = base - base % 86400 + hour * 3600 + random.randint(0, 3599)
            if t <= a.now:
                plays.append((t, random.choices(pool, w)[0]))
    plays.sort(key=lambda p: p[0])
    for t, (artist, album, title, secs) in plays:
        lines.append(f'{artist}\t{album}\t{title}\t\t{secs}\tL\t{t}\t')
    (out / '.q2' / 'data' / 'scrobbler.log').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print(f'{len(plays)} listens of {len(SONGS)} songs')
    if a.covers:
        from PIL import Image
        (out / '.coverflow').mkdir(exist_ok=True)
        made = 0
        for artist, album in sorted({(s[0], s[1]) for s in SONGS}):
            plain = f'{artist} - {album}'.replace('\u2019', "'").replace('?', '').replace(':', '')
            src = next((p for p in pathlib.Path(a.covers).glob('*') if p.stem.lower() == plain.lower()), None)
            if not src:
                continue
            im = Image.open(src).convert('RGB')
            side = min(im.size)
            im = im.crop(((im.width - side) // 2, (im.height - side) // 2, (im.width + side) // 2, (im.height + side) // 2))
            im.resize((160, 160), Image.LANCZOS).save(out / '.coverflow' / f'{fnv(fnv(2166136261, artist), album):08x}.jpg',
                                                      quality=88, progressive=False)
            made += 1
        print(f'{made} covers')


if __name__ == '__main__':
    main()
