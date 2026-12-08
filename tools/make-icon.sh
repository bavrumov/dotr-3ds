#!/bin/sh
# Turn any image into the 48x48 Homebrew Launcher icon at platform/3ds/icon/local.png (gitignored).
#   tools/make-icon.sh <image> [crop geometry, e.g. 300x300+120+40]
# Without a geometry it takes the centered square. The Makefile uses local.png when it exists,
# otherwise the original placeholder icon/default.png.
set -e
[ -n "$1" ] || { echo "usage: $0 <image> [WxH+X+Y]" >&2; exit 1; }
out="$(dirname "$0")/../platform/3ds/icon/local.png"
if [ -n "$2" ]; then
    magick "$1" -crop "$2" +repage -resize 48x48^ -gravity center -extent 48x48 "$out"
else
    magick "$1" -resize 48x48^ -gravity center -extent 48x48 "$out"
fi
echo "wrote $out"
