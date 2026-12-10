#!/bin/sh
# Upload the 3DS build to the path the Homebrew Launcher runs, through ftpd on the 3DS.
#
#   tools/upload3ds.sh [file.3dsx]      (default: platform/3ds/dotr-headless.3dsx)
#
# The launcher entry is /3ds/dotr-headless.3dsx. /3ds/dotr/ holds the game data (ISO, ELF,
# logs, screenshots) and must never hold a .3dsx: a copy there shows up as a second launcher
# entry that looks the same. The script checks that ftpd answers, deletes the old file (ftpd
# appends rather than truncates), uploads, downloads the file again and compares checksums,
# then fails if any .3dsx is left under /3ds/dotr/.
#
# Set DOTR_FTP=host:port to use another address.
set -eu

HOST=${DOTR_FTP:-192.0.2.1:5000}
REMOTE=/3ds/dotr-headless.3dsx
LOCAL=${1:-$(cd "$(dirname "$0")/.." && pwd)/platform/3ds/dotr-headless.3dsx}
URL=ftp://$HOST

[ -f "$LOCAL" ] || { echo "upload3ds: no file $LOCAL" >&2; exit 1; }

if ! curl -s --max-time 5 "$URL/3ds/" -l >/dev/null; then
    echo "upload3ds: ftpd does not answer at $HOST (is ftpd open on the 3DS?)" >&2
    exit 1
fi

# "*" tells curl to ignore a failure, so a missing old file is fine.
curl -s --max-time 20 -Q "*DELE $REMOTE" "$URL/" -o /dev/null
curl -s --max-time 300 -T "$LOCAL" "$URL$REMOTE"

TMP=$(mktemp -t upload3ds)
trap 'rm -f "$TMP"' EXIT
curl -s --max-time 300 "$URL$REMOTE" -o "$TMP"
want=$(shasum "$LOCAL" | cut -d' ' -f1)
got=$(shasum "$TMP" | cut -d' ' -f1)
if [ "$want" != "$got" ]; then
    echo "upload3ds: checksum mismatch at $REMOTE: local $want, on SD $got" >&2
    exit 1
fi

stray=$(curl -s --max-time 10 "$URL/3ds/dotr/" -l | grep -i '\.3dsx$' || true)
if [ -n "$stray" ]; then
    echo "upload3ds: stray .3dsx under /3ds/dotr/ (delete it so the launcher shows one entry):" >&2
    echo "$stray" >&2
    exit 1
fi

echo "upload3ds: $REMOTE = $want ($(wc -c <"$LOCAL" | tr -d ' ') bytes), verified"
