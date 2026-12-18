#!/bin/sh
# Corre DENTRO del contenedor de preview (Dockerfile.dev). Compila la app y
# genera capturas BMP en /preview/out sin armar la ISO ni arrancar QEMU.
set -e
mkdir -p /tmp/build /data /run/notbook/covers /run/notbook/progress
cp /notbook/src/*.c /notbook/src/*.h /tmp/build/
cd /tmp/build
cc -O2 -o notbook main.c sha256.c bookmeta.c pdfjpx.c $(pkg-config --cflags --libs mupdf sdl2 SDL2_ttf libopenjp2) -lm

if [ ! -f /preview/seed/index.tsv ] || [ ! -d /preview/seed/cache ]; then
  cc -O2 -o seed seed.c sha256.c bookmeta.c $(pkg-config --cflags --libs mupdf) -lm
  mkdir -p /preview/seed
  rm -rf /preview/seed/covers /preview/seed/cache
  ./seed /notbook/books /preview/seed
fi

rm -f /data/books
ln -s /notbook/books /data/books

run_shot() {
  state=$1; theme=$2; page=$3; book=$4; name=$5
  rm -rf /run/notbook/progress /run/notbook/covers /run/notbook/cache /run/notbook/last
  rm -f /run/notbook/settings.json /run/notbook/wifi.tsv
  mkdir -p /run/notbook/progress /run/notbook/covers /run/notbook/cache
  cp /preview/seed/index.tsv /run/notbook/index.tsv
  cp -a /preview/seed/covers/. /run/notbook/covers/
  [ -d /preview/seed/cache ] && cp -a /preview/seed/cache/. /run/notbook/cache/
  SDL_VIDEODRIVER=dummy SDL_RENDER_DRIVER=software \
    ./notbook --shot "/preview/out/$name.bmp" --state "$state" \
    --theme "$theme" --page "$page" --book "$book" 2>&1 | tail -4
}

if [ "${STATE:-all}" = "all" ]; then
  run_shot library 0 0 0 "library-sepia"
  run_shot reader 0 25 0 "reader-sepia"
  run_shot chapters 0 25 0 "chapters-sepia"
  run_shot wifi 0 0 0 "wifi-sepia"
  run_shot goto 0 25 0 "goto-sepia"
  run_shot library 1 0 0 "library-claro"
  run_shot reader 2 25 0 "reader-noche"
  run_shot library 3 0 0 "library-ambar"
else
  THEME=${THEME:-0}; PAGE=${PAGE:-25}; BOOK=${BOOK:-0}
  run_shot "$STATE" "$THEME" "$PAGE" "$BOOK" "${STATE}-theme${THEME}"
fi
