#!/usr/bin/env bash
# Despliega la ISO construida a una HP Mini con notbook instalado vía SSH:
#  - reemplaza rootfs/kernel/initramfs en /dev/sda1 sin tocar /data
#  - sincroniza los EPUB/PDF de EBOOKS_DIR (~/Documents/ebooks) a /data/books
#  - reinicia el equipo (salvo --no-reboot o REBOOT=0)
#
# Uso: scripts/deploy.sh <ip> [--no-reboot]
# Config local en .env (ver .env en la raíz del repo).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ -f "$ROOT/.env" ]; then
  # Las variables pasadas por entorno pisan al .env (útil para pruebas).
  _env_NOTBOOK_IP="${NOTBOOK_IP-__unset__}"
  _env_EBOOKS_DIR="${EBOOKS_DIR-__unset__}"
  _env_ISO_PATH="${ISO_PATH-__unset__}"
  _env_REBOOT="${REBOOT-__unset__}"
  _env_BUILD="${BUILD-__unset__}"
  set -a
  # shellcheck disable=SC1091
  . "$ROOT/.env"
  set +a
  [ "$_env_NOTBOOK_IP" = "__unset__" ] || NOTBOOK_IP="$_env_NOTBOOK_IP"
  [ "$_env_EBOOKS_DIR" = "__unset__" ] || EBOOKS_DIR="$_env_EBOOKS_DIR"
  [ "$_env_ISO_PATH" = "__unset__" ] || ISO_PATH="$_env_ISO_PATH"
  [ "$_env_REBOOT" = "__unset__" ] || REBOOT="$_env_REBOOT"
  [ "$_env_BUILD" = "__unset__" ] || BUILD="$_env_BUILD"
fi

die() { echo "ERROR: $*" >&2; exit 1; }
say() { printf '\n==> %s\n' "$*"; }

usage() {
  cat <<'EOF'
Uso: scripts/deploy.sh <ip> [opciones]

Opciones:
  --no-reboot     No reiniciar la HP Mini al terminar
  --no-build      No ejecutar `make iso` aunque falte la ISO o esté vieja
  -h, --help      Mostrar esta ayuda

Configuración (.env en la raíz del repo):
  NOTBOOK_IP=192.168.1.121
  EBOOKS_DIR=~/Documents/ebooks
  ISO_PATH=out/notbook-x86.iso
  REBOOT=1
EOF
}

REBOOT="${REBOOT:-1}"
BUILD="${BUILD:-1}"
SSH_USER="${SSH_USER:-root}"
IP=""
DO_REBOOT=1
DO_BUILD="$BUILD"

while [ $# -gt 0 ]; do
  case "$1" in
    -h|--help) usage; exit 0 ;;
    --no-reboot) DO_REBOOT=0 ;;
    --no-build) DO_BUILD=0 ;;
    -*) die "opción desconocida: $1" ;;
    *)
      if [ -n "$IP" ]; then die "sobra el argumento: $1"; fi
      IP="$1"
      ;;
  esac
  shift
done

if [ -z "$IP" ]; then
  IP="${NOTBOOK_IP:-}"
fi
[ -n "$IP" ] || { usage >&2; die "falta la IP de la HP Mini (parámetro o NOTBOOK_IP en .env)"; }

EBOOKS_DIR="${EBOOKS_DIR:-$HOME/Documents/ebooks}"
ISO_PATH="${ISO_PATH:-out/notbook-x86.iso}"
case "$ISO_PATH" in
  /*) ;;
  *) ISO_PATH="$ROOT/$ISO_PATH" ;;
esac
[ -d "$EBOOKS_DIR" ] || die "no existe EBOOKS_DIR: $EBOOKS_DIR (configuralo en .env)"
if [ "$DO_REBOOT" = 1 ] && [ "$REBOOT" = 0 ]; then DO_REBOOT=0; fi

command -v ssh >/dev/null 2>&1 || die "falta ssh"
command -v rsync >/dev/null 2>&1 || die "falta rsync"

SSH=(ssh -o ConnectTimeout=8 -o ServerAliveInterval=15 "$SSH_USER@$IP")

say "Verificando acceso SSH a $SSH_USER@$IP"
"${SSH[@]}" true || die "no pude entrar por SSH a $SSH_USER@$IP"

# Construir la ISO si falta o si hay fuentes más nuevas.
if [ "$DO_BUILD" = 1 ]; then
  needs_build=0
  [ -f "$ISO_PATH" ] || needs_build=1
  if [ "$needs_build" = 0 ] && [ -n "$(find \
      "$ROOT/src" "$ROOT/overlay" "$ROOT/initramfs" "$ROOT/books" \
      "$ROOT/scripts/build-iso.sh" "$ROOT/packages" "$ROOT/Makefile" \
      -newer "$ISO_PATH" -print -quit 2>/dev/null)" ]; then
    needs_build=1
  fi
  if [ "$needs_build" = 1 ]; then
    say "Construyendo ISO actualizada (make iso)"
    (cd "$ROOT" && make iso)
  fi
fi
[ -f "$ISO_PATH" ] || die "no existe la ISO: $ISO_PATH"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/notbook-deploy.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

say "Extrayendo rootfs, kernel e initramfs de $(basename "$ISO_PATH")"
if command -v bsdtar >/dev/null 2>&1; then
  bsdtar -xf "$ISO_PATH" -C "$TMP" live/rootfs.squashfs boot/vmlinuz boot/initramfs
  mv "$TMP/live/rootfs.squashfs" "$TMP/rootfs.squashfs"
  mv "$TMP/boot/vmlinuz" "$TMP/vmlinuz"
  mv "$TMP/boot/initramfs" "$TMP/initramfs"
  rmdir "$TMP/live" "$TMP/boot"
elif command -v xorriso >/dev/null 2>&1; then
  xorriso -osirrox on -indev "$ISO_PATH" \
    -extract /live/rootfs.squashfs "$TMP/rootfs.squashfs" \
    -extract /boot/vmlinuz "$TMP/vmlinuz" \
    -extract /boot/initramfs "$TMP/initramfs" >/dev/null 2>&1
else
  die "falta bsdtar o xorriso para extraer la ISO"
fi
[ -f "$TMP/rootfs.squashfs" ] && [ -f "$TMP/vmlinuz" ] && [ -f "$TMP/initramfs" ] \
  || die "no pude extraer los archivos de arranque de la ISO"

sha_file() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

ROOTFS_SHA="$(sha_file "$TMP/rootfs.squashfs")"
VMLINUX_SHA="$(sha_file "$TMP/vmlinuz")"
INITRAMFS_SHA="$(sha_file "$TMP/initramfs")"

STAGE="/data/.notbook-deploy"
say "Preparando staging en $IP:$STAGE"
"${SSH[@]}" "mkdir -p '$STAGE'"

upload_if_changed() {
  local src="$1" name="$2" sha="$3" rsha=""
  rsha="$("${SSH[@]}" "sha256sum '$STAGE/$name' 2>/dev/null | cut -d' ' -f1" || true)"
  if [ "$rsha" = "$sha" ]; then
    echo "    $name: ya actualizado"
    return
  fi
  echo "    subiendo $name ($(du -h "$src" | cut -f1))"
  rsync -a --partial --progress "$src" "$SSH_USER@$IP:$STAGE/$name"
  rsha="$("${SSH[@]}" "sha256sum '$STAGE/$name' | cut -d' ' -f1")"
  [ "$rsha" = "$sha" ] || die "checksum remoto de $name no coincide"
  echo "    $name: OK ($sha)"
}

upload_if_changed "$TMP/rootfs.squashfs" rootfs.squashfs "$ROOTFS_SHA"
upload_if_changed "$TMP/vmlinuz" vmlinuz "$VMLINUX_SHA"
upload_if_changed "$TMP/initramfs" initramfs "$INITRAMFS_SHA"

say "Instalando sistema en /dev/sda1 (preservando /data)"
"${SSH[@]}" "sh -s" <<EOF
set -e
STAGE='$STAGE'
BOOT='/mnt/live/media'
ROOTFS_SHA='$ROOTFS_SHA'
VMLINUX_SHA='$VMLINUX_SHA'
INITRAMFS_SHA='$INITRAMFS_SHA'

[ -f "\$STAGE/rootfs.squashfs" ] || { echo "falta \$STAGE/rootfs.squashfs"; exit 1; }
[ "\$(sha256sum "\$STAGE/rootfs.squashfs" | cut -d' ' -f1)" = "\$ROOTFS_SHA" ] || { echo "sha256 rootfs no coincide"; exit 1; }
[ "\$(sha256sum "\$STAGE/vmlinuz" | cut -d' ' -f1)" = "\$VMLINUX_SHA" ] || { echo "sha256 vmlinuz no coincide"; exit 1; }
[ "\$(sha256sum "\$STAGE/initramfs" | cut -d' ' -f1)" = "\$INITRAMFS_SHA" ] || { echo "sha256 initramfs no coincide"; exit 1; }

grep -q " \$BOOT " /proc/mounts || { echo "\$BOOT no está montado"; exit 1; }
mount -o remount,rw "\$BOOT"

need=\$(( (\$(wc -c < "\$STAGE/rootfs.squashfs") + 1024*1024 - 1) / 1024 + 32768 ))
avail=\$(df -k "\$BOOT" | awk 'NR==2 {print \$4}')
if [ "\$avail" -lt "\$need" ]; then
  echo "sin espacio en \$BOOT: libre \${avail}K, necesario \${need}K"
  mount -o remount,ro "\$BOOT" || true
  exit 1
fi

cp "\$STAGE/vmlinuz" "\$BOOT/boot/vmlinuz.new"
cp "\$STAGE/initramfs" "\$BOOT/boot/initramfs.new"
cp "\$STAGE/rootfs.squashfs" "\$BOOT/live/rootfs.squashfs.new"
sync
mv -f "\$BOOT/boot/vmlinuz.new" "\$BOOT/boot/vmlinuz"
mv -f "\$BOOT/boot/initramfs.new" "\$BOOT/boot/initramfs"
mv -f "\$BOOT/live/rootfs.squashfs.new" "\$BOOT/live/rootfs.squashfs"
sync
mount -o remount,ro "\$BOOT" || true
echo "sistema actualizado en \$BOOT"
EOF

say "Sincronizando EPUB/PDF desde $EBOOKS_DIR -> $IP:/data/books"
"${SSH[@]}" "mkdir -p /data/books; rm -f /data/books/._* /data/books/.DS_Store"
rsync -av --progress \
  --exclude='._*' --exclude='.*' --exclude='.Trashes' \
  --include='*.epub' --include='*.pdf' --exclude='*' \
  "$EBOOKS_DIR"/ "$SSH_USER@$IP:/data/books/"

if [ "$DO_REBOOT" = 1 ]; then
  say "Reiniciando $IP"
  "${SSH[@]}" "sync; (sleep 1; reboot) >/dev/null 2>&1 &" || true
  echo "Listo. La HP Mini está reiniciando con la nueva imagen."
else
  echo "Listo. Sistema y libros desplegados (sin reiniciar; reiniciá para aplicar)."
fi
