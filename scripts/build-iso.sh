#!/bin/bash
# Corre DENTRO del contenedor de build (ver Makefile). Construye app, rootfs,
# initramfs, squashfs e ISO híbrida x86 (BIOS).
set -euo pipefail

ARCH=$(apk --print-arch)           # x86
LIVE=/ereader
OUT=/out
R=/work/rootfs
ISO=/work/iso
BRANCH=${ALPINE_BRANCH:-edge}
MIRROR=${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}
VOLID=EREADER
ZSTD_LEVEL=${ZSTD_LEVEL:-12}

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
# shellcheck disable=SC2046
apk add --root "$R" --initdb --update-cache --cache-dir /cache --no-progress \
  $(pkgs) || warn "apk add terminó con errores; revisar el log"

say "Configuración base"
echo ereader > "$R/etc/hostname"
: > "$R/etc/fstab"
mkdir -p "$R"/{data,proc,sys,dev,run,root,mnt/live/media,mnt/live/ro,mnt/live/rw,var/log}
in_root passwd -l root >/dev/null 2>&1 || true

say "Overlay"
cp -a "$LIVE/overlay/." "$R/"
chmod 755 "$R"/usr/local/bin/* "$R"/etc/init.d/ereader-* 2>/dev/null || true
chmod 755 "$R"/etc/ereader 2>/dev/null || true

say "Servicios OpenRC"
for s in devfs dmesg udev udev-trigger udev-settle; do svc $s sysinit; done
for s in modules sysctl hostname bootmisc seedrng localmount; do svc $s boot; done
for s in ereader-data ereader-evmon; do svc $s default; done
for s in mount-ro killprocs savecache; do svc $s shutdown; done
# el módulo bochs (QEMU stdvga) y e1000 se autocargan por modalias; nada extra.

say "Compilando lector (MuPDF + SDL2) y evmon"
mkdir -p /work/build
cp "$LIVE"/src/*.c "$LIVE"/src/*.h /work/build/
( cd /work/build
  cc -O2 -Wall -o ereader main.c sha256.c $(pkg-config --cflags --libs mupdf sdl2 SDL2_ttf) -lm
  cc -O2 -Wall -o evmon evmon.c
)
install -m 755 /work/build/ereader "$R/usr/local/bin/ereader"
install -m 755 /work/build/evmon "$R/usr/local/bin/ereader-evmon"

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
cp "$LIVE/initramfs/init" "$R/tmp/ereader-init"
in_root mkinitfs -q -i /tmp/ereader-init -F "base ata scsi usb cdrom ext4 squashfs overlay nvme mmc virtio live" -o /tmp/initramfs "$KVER"
mkdir -p "$ISO/boot/syslinux" "$ISO/live"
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
NAME=ereader-$ARCH-$(date +%Y%m%d).iso
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -volid "$VOLID" \
  -isohybrid-mbr $SL/isohdpfx.bin \
  -c boot/syslinux/boot.cat -b boot/syslinux/isolinux.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
  -o "$OUT/$NAME" "$ISO"
ln -sf "$NAME" "$OUT/ereader-$ARCH.iso"
ls -lh "$OUT/$NAME" "$ISO/live/rootfs.squashfs"
