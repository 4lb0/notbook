#!/bin/bash
# Levanta la VM de la netbook: Atom N270, 2 GB, pantalla 1024x600, disco de datos.
# HEADLESS=1  -> sin ventana, monitor unix en /tmp/ereader-mon.sock, serial en out/serial.log
# SHOT=/ruta.ppm SHOT_AFTER=60  -> headless: captura y sale
set -euo pipefail
DIR=$(cd "$(dirname "$0")/.." && pwd)
ISO=${ISO:-$(ls -t "$DIR"/out/ereader-x86-*.iso 2>/dev/null | head -1)}
DATA=${DATA:-$DIR/out/data.img}
if [ -z "$ISO" ] || [ ! -f "$ISO" ]; then echo "falta la ISO (make iso)"; exit 1; fi
if [ ! -f "$DATA" ]; then echo "falta $DATA (make data)"; exit 1; fi

ARGS=(-cpu n270 -smp 1 -m 2048
      -cdrom "$ISO" -boot d
      -vga none -device VGA,edid=on,xres=1024,yres=600
      -device qemu-xhci -device usb-kbd
      -drive "file=$DATA,format=raw,if=ide"
      -nic user,model=e1000
      -rtc base=localtime)

SOCK=${MON_SOCK:-/tmp/ereader-mon.sock}
rm -f "$SOCK"
if [ -n "${SHOT:-}" ]; then
  "$(command -v qemu-system-i386 || echo /opt/homebrew/bin/qemu-system-i386)" "${ARGS[@]}" \
    -display none -monitor "unix:$SOCK,server,nowait" \
    -serial "file:$DIR/out/serial.log" &
  PID=$!
  sleep "${SHOT_AFTER:-60}"
  printf 'screendump %s\n' "$SHOT" | nc -U "$SOCK" >/dev/null 2>&1 || true
  sleep 2
  kill "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
  echo "captura: $SHOT"
elif [ "${HEADLESS:-0}" = 1 ]; then
  exec "$(command -v qemu-system-i386 || echo /opt/homebrew/bin/qemu-system-i386)" "${ARGS[@]}" \
    -display none -monitor "unix:$SOCK,server,nowait" \
    -serial "file:$DIR/out/serial.log"
else
  exec "$(command -v qemu-system-i386 || echo /opt/homebrew/bin/qemu-system-i386)" "${ARGS[@]}" \
    -display cocoa,zoom-to-fit=on -monitor "unix:$SOCK,server,nowait" \
    -serial "file:$DIR/out/serial.log"
fi
