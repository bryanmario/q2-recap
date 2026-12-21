# Recap

Your listening on the Shanling Q2, played back as a story. An app for [Q2 Pod](https://github.com/DiamondBond/q2-pod).

<p align="center">
  <img src="docs/recap.png" width="720" alt="Recap's screens: the year, minutes listened, top song, top songs, top artists, when you listen, top albums, new finds and streak, and the summary">
</p>

Pick a time and Recap counts it for you, then shows it one screen at a time.

- **Four Times:** Last 7 Days, Last 30 Days, Last 3 Months, and the Year
- **Minutes Listened,** with your biggest day, week or month
- **Top Song, Top Songs, Top Artists and Top Albums**
- **When You Listen:** Early Bird, Midday Hawk, Sunset Dove, Night Owl or Free Bird
- **New Finds and Longest Streak**
- **A Summary** of it all on one screen
- **Saved Pictures:** every screen is saved to the card as a PNG, ready to share

## How It Works

Q2 Pod already keeps a log of the songs you hear, with the time of each. Recap reads that log. There is nothing to set up and no account to link, and it works with the listening you already have.

Nothing leaves the Q2. Recap has no network code.

## Install

**From the Q2:** add this line to `.q2/custom-sources.list` on the card, then open **Library → App Store**.

```text
bryanmario/q2-recap Recap
```

**By hand:** download `recap.zip` from the [latest release](https://github.com/bryanmario/q2-recap/releases/latest) and unzip it to the root of the card, so the card has a `.recap` folder. The folder starts with a dot, so your computer may hide it. The next time the Q2 reads the card, Q2 Pod moves the folder to `.q2/apps/recap`.

Open it from **Library → Apps → Recap**.

## Controls

| Control | Does |
| --- | --- |
| Wheel | Moves through the times and the screens |
| Center | Opens a time, then goes to the next screen |
| Return | Goes back to the list of times, then leaves |
| Touch | Tap a row to open it. On a screen, tap to go on, or tap the left third to go back |

## What It Reads and Writes

- **Reads** Q2 Pod's listening log on the card (`.q2/data/scrobbler.log` and `scrobbler.log.sent`, or the older `.scrobbler.log`), and the covers in Q2 Pod's Cover Flow cache (`.coverflow`).
- **Writes** only its saved pictures, in its own folder on the card (`.q2/apps/recap/userdata/`). Each Recap is nine PNG files, about 3 MB together. Watching the same time again replaces them.
- **Sends** nothing.
- **Remove** in the App Store deletes Recap's folder, saved pictures included. Copy them off first if you want to keep them.

It runs as an ordinary app, not as root.

## Good to Know

- **Needs Q2 Pod 2.0 or later.** It was checked with 2.0.6.
- **Minutes are song lengths.** The log holds each song's length, not the seconds you heard, so a song counts in full once Q2 Pod has logged it.
- **Some plays are not in the log.** Q2 Pod does not log a song with no artist tag, anything played with the date unset, or anything played in a Private Session.
- **Covers come from Cover Flow.** An album shows its cover once Cover Flow has made one. Until then it shows a colored tile.
- **The year is the calendar year.** For the first 14 days of a new year, the Year shows the year that just ended, so you have time to watch it.
- **Letters:** Latin, Greek and Cyrillic names are drawn. Other scripts show as `?`.
- **Its look is its own.** Recap draws the whole screen itself, so it looks the same in every theme.

## Build

You need `clang` and `ld.lld`. No MIPS toolchain is needed: the program makes its own system calls.

```sh
./build.sh                                  # dist/recap.zip
./preview.sh CARD_FOLDER OUT_FOLDER         # every screen as a PNG, drawn on your computer
python3 tools/demo_card.py OUT_FOLDER       # a made-up year of listening to try it with
```

`preview.sh` runs the same code as the Q2 does, against a card or a copy of one. `tools/font.py` bakes the letters and `tools/icon.py` draws the icons; both need Pillow and run only when you change them.

## Credits and License

Recap is MIT licensed. See [LICENSE](LICENSE).

It follows the pattern of DiamondBond's [Buddy](https://github.com/DiamondBond/q2-fidget) (MIT): one C file, its own system calls, drawn straight to the screen. The letters are baked from Liberation Sans Bold and Regular (SIL Open Font License 1.1).

The pictures above use a made-up listening history. No one's real listening is shown. The album covers belong to their owners.
