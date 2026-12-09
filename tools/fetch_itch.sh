#!/usr/bin/env bash
# Download one day of NASDAQ TotalView-ITCH 5.0 sample data, verify it, and
# decompress it for mmap.
#
# usage: tools/fetch_itch.sh [DATE] [DIR] [--keep-gz]
#   DATE  MMDDYYYY as listed at https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/
#         (default 12302019 — the smallest file, 3.5 GB compressed)
#   DIR   output directory (default: <repo>/data, which is git-ignored)
#   --keep-gz  keep the .gz after decompressing (default: delete it)
#
# Needs roughly 4x the compressed size free while running (the .gz plus the
# raw file); afterwards only the raw file (~2-2.5x) remains.
set -euo pipefail

DATE="12302019"
DIR="$(cd "$(dirname "$0")/.." && pwd)/data"
KEEP_GZ=0
pos=0
for arg in "$@"; do
    case "$arg" in
        --keep-gz) KEEP_GZ=1 ;;
        -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
        *) if [ $pos -eq 0 ]; then DATE="$arg"; else DIR="$arg"; fi; pos=$((pos + 1)) ;;
    esac
done

BASE="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH"
NAME="${DATE}.NASDAQ_ITCH50"
GZ="$DIR/$NAME.gz"
RAW="$DIR/$NAME"
mkdir -p "$DIR"

if [ -f "$RAW" ]; then
    echo "$RAW already exists; nothing to do."
    exit 0
fi

# Size check before downloading anything large.
if ! headers=$(curl -fsSIL "$BASE/$NAME.gz"); then
    echo "error: $NAME.gz not found on the server (see the listing at $BASE/)" >&2
    exit 1
fi
size=$(printf '%s\n' "$headers" | awk 'tolower($1)=="content-length:" {print $2}' | tr -d '\r' | tail -1)
if [ -z "$size" ]; then
    echo "error: server did not report a size for $NAME.gz" >&2
    exit 1
fi
need_kb=$(( size / 1024 * 4 ))
free_kb=$(df -Pk "$DIR" | awk 'NR==2 {print $4}')
echo "$NAME.gz: $(( size / 1000000 )) MB; need ~$(( need_kb / 1000000 )) GB free, have $(( free_kb / 1000000 )) GB"
if [ "$free_kb" -lt "$need_kb" ]; then
    echo "error: not enough free space in $DIR" >&2
    exit 1
fi

echo "Downloading (resumable) ..."
curl -fL --retry 5 -C - -o "$GZ" "$BASE/$NAME.gz"
curl -fsSL -o "$GZ.md5sum" "$BASE/$NAME.gz.md5sum"

echo "Verifying md5 ..."
want=$(awk '{print $1}' "$GZ.md5sum" | tr 'A-F' 'a-f')
if command -v md5sum >/dev/null; then got=$(md5sum "$GZ" | awk '{print $1}'); else got=$(md5 -q "$GZ"); fi
if [ "$want" != "$got" ]; then
    echo "error: md5 mismatch (want $want, got $got); delete $GZ and retry" >&2
    exit 1
fi

echo "Decompressing to $RAW ..."
gunzip -c "$GZ" > "$RAW.partial"
mv "$RAW.partial" "$RAW"
if [ "$KEEP_GZ" -eq 0 ]; then rm -f "$GZ" "$GZ.md5sum"; fi

echo "Done: $RAW ($(du -h "$RAW" | cut -f1))"
echo "Next: ./build/itch_replay $RAW --verify"
