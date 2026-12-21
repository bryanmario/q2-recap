#!/bin/sh
# Every screen as a PNG, drawn on this computer by the same code (recap.c -DHOST).
#   preview.sh CARD_FOLDER OUT_FOLDER [unix time]
# CARD_FOLDER is a card's root (or a copy of one): its .q2/data/scrobbler.log, and its .coverflow
# for the covers. TZ picks the time zone, as on the Q2.
set -e
card=$(cd "$1" && pwd)
mkdir -p "$2"
out=$(cd "$2" && pwd)
cd "$(dirname "$0")"
mkdir -p dist
cc -O2 -Wall -Wextra -DHOST recap.c -o dist/recap-host
[ -n "$3" ] && export RECAP_NOW="$3"
RECAP_ROOT="$card" dist/recap-host "$out"
