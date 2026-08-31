#!/bin/sh
# Fetch the NASDAQ TotalView-ITCH 5.0 sample day the replay is measured
# against. ~3.5 GB compressed, ~8.4 GB unpacked; the data/ directory is
# gitignored — nothing this large belongs in a repo, so a fresh clone runs
# this once instead. The sha256 is printed so the README's recorded hash can
# be checked against what actually arrived.
set -e
DAY=12302019
URL="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/${DAY}.NASDAQ_ITCH50.gz"
DIR="$(cd "$(dirname "$0")/.." && pwd)/data"
GZ="$DIR/${DAY}.NASDAQ_ITCH50.gz"
RAW="$DIR/${DAY}.NASDAQ_ITCH50"

mkdir -p "$DIR"
if [ -f "$RAW" ]; then
  echo "already fetched: $RAW"
  exit 0
fi
echo "fetching ${DAY}.NASDAQ_ITCH50.gz (~3.5 GB — resumes if interrupted)"
curl -L --retry 3 -C - -o "$GZ" "$URL"
shasum -a 256 "$GZ"
gunzip "$GZ"
ls -lh "$RAW"
