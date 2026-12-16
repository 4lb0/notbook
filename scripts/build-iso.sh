#!/bin/bash
# Corre DENTRO del contenedor de build (ver Makefile). Construye app, rootfs,
# initramfs, squashfs e ISO híbrida x86 (BIOS).
set -euo pipefail

ARCH=$(apk --print-arch)           # x86
LIVE=/notbook
OUT=/out
R=/work/rootfs
ISO=/work/iso
BRANCH=${ALPINE_BRANCH:-edge}
MIRROR=${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}
VOLID=NOTBOOK
ZSTD_LEVEL=${ZSTD_LEVEL:-12}
DEBUG_SSH=${DEBUG_SSH:-0}

say()  { printf '\n\033[1;35m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[1;33mWARN: %s\033[0m\n' "$*" >&2; }
in_root() { chroot "$R" "$@"; }
svc() {
  if [ -e "$R/etc/init.d/$1" ]; then
    mkdir -p "$R/etc/runlevels/$2"; ln -sf "/etc/init.d/$1" "$R/etc/runlevels/$2/$1"
  else
    warn "no existe el init script '$1' (runlevel $2)"
  fi
}
pkgs() { grep -hvE '^\s*(#|$)' "$LIVE/packages/rootfs.txt" | sed 's/\s*#.*//'; }

rm -rf /work; mkdir -p "$R" "$ISO" "$OUT" /cache

say "Rootfs base ($ARCH, alpine $BRANCH)"
mkdir -p "$R"/{etc/apk,dev,proc,sys,tmp,run}; chmod 1777 "$R/tmp"
cp -r /etc/apk/keys "$R/etc/apk/"
{ echo "$MIRROR/$BRANCH/main"; echo "$MIRROR/$BRANCH/community"; echo "$MIRROR/$BRANCH/testing"; } > "$R/etc/apk/repositories"
mknod -m 666 "$R/dev/null" c 1 3; mknod -m 666 "$R/dev/zero" c 1 5
mknod -m 666 "$R/dev/random" c 1 8; mknod -m 666 "$R/dev/urandom" c 1 9
mknod -m 666 "$R/dev/tty" c 5 0; mknod -m 600 "$R/dev/console" c 5 1
cp /etc/resolv.conf "$R/etc/resolv.conf"

say "Instalando paquetes del sistema"
EXTRA_PKGS=""
if [ "$DEBUG_SSH" = 1 ]; then
  EXTRA_PKGS="openssh-server"
fi
# shellcheck disable=SC2046
apk add --root "$R" --initdb --update-cache --cache-dir /cache --no-progress \
  $(pkgs) $EXTRA_PKGS || warn "apk add terminó con errores; revisar el log"

say "Configuración base"
echo notbook > "$R/etc/hostname"
: > "$R/etc/fstab"
mkdir -p "$R"/{data,proc,sys,dev,run,root,mnt/live/media,mnt/live/ro,mnt/live/rw,var/log}
in_root passwd -l root >/dev/null 2>&1 || true
in_root adduser -D -H -s /sbin/nologin notbook >/dev/null 2>&1 || true
if [ -f "$R/etc/rc.conf" ]; then
  sed -i 's/^#*rc_interactive=.*/rc_interactive="NO"/' "$R/etc/rc.conf"
else
  echo 'rc_interactive="NO"' > "$R/etc/rc.conf"
fi

say "Overlay"
cp -a "$LIVE/overlay/." "$R/"
chmod 755 "$R"/usr/local/bin/* "$R"/etc/init.d/notbook-* 2>/dev/null || true
chmod 755 "$R"/etc/notbook 2>/dev/null || true

if [ "$DEBUG_SSH" = 1 ]; then
  say "Overlay de depuración (red + SSH solo para debug/desarrollo)"
  cp -a "$LIVE/overlay-debug/." "$R/"
  chmod 755 "$R/usr/local/bin/notbook-debug-net" "$R/etc/init.d/notbook-debug-net"
  mkdir -p "$R/root/.ssh"
  chmod 700 "$R/root" "$R/root/.ssh"
  if [ -f /out/debug_authorized_keys ]; then
    cp /out/debug_authorized_keys "$R/root/.ssh/authorized_keys"
    chmod 600 "$R/root/.ssh/authorized_keys"
  else
    warn "falta /out/debug_authorized_keys; no habrá clave SSH autorizada"
  fi
  # root con password deshabilitada por '*' (no bloqueada para pubkey)
  sed -i 's/^root:[^:]*:/root:*:/' "$R/etc/shadow"
  in_root ssh-keygen -A >/dev/null 2>&1 || true
  # Modo debug: la WiFi nunca se apaga automáticamente
  mkdir -p "$R/etc/notbook"
  : > "$R/etc/notbook/debug-mode"
  # Credenciales locales de WiFi (localwifi: línea 1 SSID, línea 2 PSK),
  # sólo en la ISO debug; nunca se imprime la contraseña en el log.
  if [ -f "$LIVE/localwifi" ]; then
    ssid=$(sed -n '1p' "$LIVE/localwifi" | tr -d '\r')
    psk=$(sed -n '2p' "$LIVE/localwifi" | tr -d '\r')
    if [ -n "$ssid" ]; then
      printf '%s\t%s\n' "$ssid" "$psk" > "$R/etc/notbook/debug-wifi.tsv"
      chmod 600 "$R/etc/notbook/debug-wifi.tsv"
      echo "localwifi incluido en ISO debug"
    else
      warn "localwifi vacío (sin SSID)"
    fi
  else
    warn "falta $LIVE/localwifi; ISO debug sin red WiFi local"
  fi
  chmod 755 "$R"/usr/local/bin/*
fi

say "Incluyendo libros en el live (/data/books)"
mkdir -p "$R/data/books" "$R/data/state"
cp -a "$LIVE/books/"*.epub "$R/data/books/"
echo "libros incluidos: $(find "$R/data/books" -maxdepth 1 -type f -name '*.epub' | wc -l)"

say "Firmware b43 (BCM4312)"
if [ -d "$LIVE/firmware/b43" ]; then
  mkdir -p "$R/lib/firmware"
  cp -a "$LIVE/firmware/b43" "$R/lib/firmware/"
  echo "firmware b43: $(find "$R/lib/firmware/b43" -type f | wc -l) archivos"
else
  warn "falta $LIVE/firmware/b43 (WiFi b43 no va a funcionar)"
fi

say "Servicios OpenRC"
for s in devfs dmesg udev udev-trigger; do svc $s sysinit; done
if [ "$DEBUG_SSH" != 1 ]; then svc notbook-splash sysinit; fi
for s in modules sysctl hostname bootmisc seedrng localmount; do svc $s boot; done
for s in notbook-data notbook-evmon; do svc $s default; done
if [ "$DEBUG_SSH" = 1 ]; then svc notbook-debug-net default; fi
for s in mount-ro killprocs savecache; do svc $s shutdown; done
# el módulo bochs (QEMU stdvga) y e1000 se autocargan por modalias; nada extra.

say "Compilando lector (MuPDF + SDL2) y evmon"
mkdir -p /work/build
cp "$LIVE"/src/*.c "$LIVE"/src/*.h /work/build/
BUILD_ID=$(date -u +%y%m%d-%H%M)
echo "build id: $BUILD_ID"
BUILD_FLAGS=""
if [ "$DEBUG_SSH" = 1 ]; then BUILD_FLAGS="-DNOTBOOK_DEBUG_BUILD"; fi
( cd /work/build
  cc -O2 -Wall $BUILD_FLAGS -DNOTBOOK_BUILD_ID="\"$BUILD_ID\"" -o notbook main.c sha256.c $(pkg-config --cflags --libs mupdf sdl2 SDL2_ttf) -lm
  cc -O2 -Wall -o evmon evmon.c
  cc -O2 -Wall -o seed seed.c sha256.c $(pkg-config --cflags --libs mupdf) -lm
)
install -m 755 /work/build/notbook "$R/usr/local/bin/notbook"
install -m 755 /work/build/evmon "$R/usr/local/bin/notbook-evmon"

say "Precomputando índice y portadas"
mkdir -p "$R/usr/share/notbook"
SEED_CACHE=/cache/seed
SEED_KEY=$( { echo "layout-v1"; \
  find "$LIVE/books" -maxdepth 1 -type f -name '*.epub' -printf '%f %s %T@\n'; \
  md5sum "$LIVE/src/seed.c"; \
  find "$R/usr/share/fonts" -type f -printf '%P %s\n' 2>/dev/null; \
} | sort | md5sum | cut -d' ' -f1)
if [ -f "$SEED_CACHE/index.tsv" ] && [ -d "$SEED_CACHE/cache" ] && \
   [ "$(cat "$SEED_CACHE/key" 2>/dev/null)" = "$SEED_KEY" ]; then
  echo "seed cacheado: reutilizando índice/portadas/caché de layout"
  cp -a "$SEED_CACHE/index.tsv" "$R/usr/share/notbook/"
  cp -a "$SEED_CACHE/covers" "$R/usr/share/notbook/"
  cp -a "$SEED_CACHE/cache" "$R/usr/share/notbook/"
else
  /work/build/seed "$R/data/books" "$R/usr/share/notbook" "$R"
  mkdir -p "$SEED_CACHE"
  rm -rf "$SEED_CACHE/covers" "$SEED_CACHE/cache" "$SEED_CACHE/index.tsv"
  cp -a "$R/usr/share/notbook/covers" "$R/usr/share/notbook/cache" "$R/usr/share/notbook/index.tsv" "$SEED_CACHE/"
  echo "$SEED_KEY" > "$SEED_CACHE/key"
fi

say "Chequeo de fuentes"
for f in /usr/share/fonts/inter/InterVariable.ttf \
         /usr/share/fonts/merriweather/Merriweather-Regular.otf \
         /usr/share/fonts/merriweather/Merriweather-Bold.otf \
         /usr/share/fonts/merriweather/Merriweather-Italic.otf \
         /usr/share/fonts/dejavu/DejaVuSans.ttf; do
  [ -f "$R$f" ] || warn "falta fuente $f"
done

say "initramfs"
KVER=$(ls "$R/lib/modules" | head -1)
cp "$LIVE/initramfs/init" "$R/tmp/notbook-init"
in_root mkinitfs -q -i /tmp/notbook-init -F "base ata scsi usb cdrom ext4 squashfs overlay nvme mmc virtio live" -o /tmp/initramfs "$KVER"
mkdir -p "$ISO/boot/syslinux" "$ISO/live"
printf 'iso\n' > "$ISO/live/media.id"
cp "$R/tmp/initramfs" "$ISO/boot/initramfs"
cp "$R/boot/vmlinuz-lts" "$ISO/boot/vmlinuz"

say "Limpieza del rootfs"
rm -rf "${R:?}"/boot/* "${R:?}"/tmp/* "${R:?}"/var/cache/apk/* \
       "${R:?}"/usr/share/man "${R:?}"/usr/share/doc "${R:?}"/usr/share/info
: > "$R/etc/resolv.conf"

say "squashfs (zstd nivel $ZSTD_LEVEL)"
mksquashfs "$R" "$ISO/live/rootfs.squashfs" -comp zstd -Xcompression-level "$ZSTD_LEVEL" -b 256K -noappend -no-progress

say "Bootloader"
SL=/usr/share/syslinux
cp $SL/isolinux.bin $SL/ldlinux.c32 $SL/libutil.c32 $SL/libcom32.c32 $SL/menu.c32 $SL/vesamenu.c32 "$ISO/boot/syslinux/"
cp "$LIVE/boot/isolinux.cfg" "$ISO/boot/syslinux/isolinux.cfg"

say "ISO"
if [ "$DEBUG_SSH" = 1 ]; then
  NAME=notbook-$ARCH-debug-$(date +%Y%m%d).iso
  LINK=notbook-$ARCH-debug.iso
else
  NAME=notbook-$ARCH-$(date +%Y%m%d).iso
  LINK=notbook-$ARCH.iso
fi
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -volid "$VOLID" \
  -isohybrid-mbr $SL/isohdpfx.bin \
  -c boot/syslinux/boot.cat -b boot/syslinux/isolinux.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
  -o "$OUT/$NAME" "$ISO"
ln -sf "$NAME" "$OUT/$LINK"
ls -lh "$OUT/$NAME" "$ISO/live/rootfs.squashfs"
