#!/bin/sh
# The Q2's binary and the App Store's zip: dist/recap.zip holds .recap/q2app, .recap/q2-recap and
# its icons. Needs clang and ld.lld (no MIPS sysroot: the program makes its own syscalls), and zip
# or python3 to pack it.
set -e
cd "$(dirname "$0")"
rm -rf dist && mkdir -p dist/.recap
clang --target=mipsel-linux-gnu -march=mips32r2 -mabi=32 -mfp64 -mnan=2008 -mabs=2008 \
    -mno-abicalls -fno-pic -G0 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-math-errno -O2 -Wall -Wextra -Werror \
    -c recap.c -o dist/recap.o
ld.lld -m elf32ltsmip -static -e __start --gc-sections -s -z noexecstack dist/recap.o -o dist/.recap/q2-recap
cp q2app dist/.recap/
cp icon.png icon-40.png pane.png dist/.recap/
rm dist/recap.o
(cd dist && { command -v zip >/dev/null && zip -qr recap.zip .recap || python3 -m zipfile -c recap.zip .recap; })
ls -l dist/.recap dist/recap.zip
