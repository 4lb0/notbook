#!/bin/bash
# Corre DENTRO del contenedor de build. Crea out/data.img (ext4, label
# notbook-data) con books/ copiados del proyecto y state/ vacío.
set -euo pipefail
LIVE=/notbook
OUT=/out
DATA=/work/data
IMG=$OUT/data.img
SIZE=${DATA_SIZE:-1G}

rm -rf "$DATA"
mkdir -p "$DATA/books" "$DATA/state"
find "$LIVE/books" -maxdepth 1 -type f \( -iname '*.epub' -o -iname '*.pdf' \) -exec cp -a {} "$DATA/books/" \;
echo "libros en el disco: $(find "$DATA/books" -type f | wc -l)"

rm -f "$IMG"
truncate -s "$SIZE" "$IMG"
mke2fs -q -t ext4 -L notbook-data -m 0 -b 4096 -O ^64bit -d "$DATA" "$IMG"
ls -lh "$IMG"
