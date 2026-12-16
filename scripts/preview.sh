#!/bin/bash
# Preview rápido de la UI en Docker (sin QEMU ni regenerar ISO):
#   scripts/preview.sh                  -> todas las vistas (out/preview/out/*.png)
#   scripts/preview.sh reader 2         -> solo vista reader con theme 2 (Noche)
#   STATE=chapters THEME=0 scripts/preview.sh
# Variables: STATE (all|library|reader|chapters|notes|goto|wifi|power),
#            THEME (0 Sepia, 1 Claro, 2 Noche, 3 Ámbar), PAGE, BOOK.
set -euo pipefail
DIR=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=notbook-dev
STATE=${1:-${STATE:-all}}
THEME=${2:-${THEME:-0}}
PAGE=${PAGE:-25}
BOOK=${BOOK:-0}

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "== Construyendo imagen de preview ($IMAGE, una sola vez) =="
  docker build -f "$DIR/Dockerfile.dev" -t "$IMAGE" "$DIR"
fi

mkdir -p "$DIR/out/preview/out" "$DIR/out/preview/seed"
rm -f "$DIR/out/preview/out/"*.bmp "$DIR/out/preview/out/"*.png

docker run --rm \
  -v "$DIR":/notbook:ro \
  -v "$DIR/out/preview":/preview \
  -e STATE="$STATE" -e THEME="$THEME" -e PAGE="$PAGE" -e BOOK="$BOOK" \
  "$IMAGE" sh /notbook/scripts/preview-inner.sh

shopt -s nullglob
for b in "$DIR/out/preview/out/"*.bmp; do
  sips -s format png "$b" --out "${b%.bmp}.png" >/dev/null
  rm -f "$b"
done
ls -1 "$DIR/out/preview/out/"*.png
