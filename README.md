# notbook

OS minimalista hecho a medida para la HP Mini 110-1000 (Atom N270, 2 GB RAM, HDD): Alpine Linux `linux/386` + MuPDF + SDL2 sobre KMSDRM, con lector EPUB a pantalla completa, teclado únicamente y el disco dormido mientras se lee. Es un proyecto de sistema operativo propio y no una app sobre un Linux genérico: incluye su initramfs, rootfs SquashFS con overlay en tmpfs, servicios OpenRC mínimos, política de energía para el HDD mecánico, instalador en disco, ISO live híbrida BIOS/USB y modo debug/desarrollo con SSH.

## Contenido

- [Capturas](#capturas)
- [Estado](#estado)
- [Requisitos](#requisitos)
- [Instalación y build](#instalación-y-build)
- [Uso rápido](#uso-rápido)
- [Documentación](#documentación)
- [Estructura](#estructura)
- [Licencia](#licencia)

## Capturas

Splash de arranque (Plymouth):

![Splash de notbook](assets/notbook-splash.png)

Biblioteca:

![Biblioteca de notbook](assets/preview-library.png)

Lector:

![Lector de notbook](assets/preview-reader.png)

## Estado

Versión actual: `notbook 0.4` (build id UTC visible en la barra lateral y en `/var/log/notbook.log`). La ISO debug/desarrollo se identifica como `notbook 0.4d`.

- **Probado en la HP Mini real:** arranque live desde USB, biblioteca/lector, KMSDRM con renderer `opengles2` (modo real 1024×576 escalado desde 1024×600), WiFi `b43` con SSID/contraseña especiales, HDD `standby` con `-B 127 -S 12`, wake con lectura `O_DIRECT`, flush sin cambios sin despertar el disco, y la app ociosa con espera bloqueante (`poll()` sobre evdev) en ~0 jiffies/10 s.
- **Sistema instalado en disco interno:** `/dev/sda1` quedó actualizado con el rootfs debug/desarrollo (`notbook 0.4d`, app normal en tty1 + SSH + WiFi siempre activa) preservando `/dev/sda2` (`/data`). Falta confirmar físicamente el reinicio sin USB.
- **Pendiente de validación física final:** reinicio del sistema instalado en `/dev/sda1`, re-medición de initramfs sin montar el HDD antes de encontrar el USB, prueba de teclado/atajos sobre la app con el `poll()` de entrada, y spindown con la app normal (sin debug-net) junto a tapa/suspensión/batería baja.
- **Backlog:** lector RSS offline y compartir artículos/libros. Las notas se quitaron del código en `9390b22` y no están presentes.

El detalle de rendimiento, decisiones de HDD y validación real está en [PERFORMANCE.md](PERFORMANCE.md) y [REPORT_EN.md](REPORT_EN.md).

## Requisitos

- **Para construir:** Docker con soporte `linux/386`, `make`, `bash`. Para QEMU: `qemu-system-i386` y `nc`. Opcional: `rsync` para el daemon de sincronización del host.
- **Para bootear la ISO:** HP Mini con CPU x86/Atom N270, BIOS, 2 GB RAM y pantalla 1024×600 (el hardware real reporta modo LVDS 1024×576; la UI se escala). La WiFi integrada BCM4312 requiere el firmware incluido en `firmware/b43`.
- **Datos persistentes:** partición ext4 con label `notbook-data` montada en `/data` (`books/`, `state/`). El instalador la crea; en QEMU se usa `out/data.img`.

## Instalación y build

Todo el build corre dentro de Docker `linux/386` mediante el `Makefile`:

```bash
make iso            # compila app/evmon/seed y arma out/notbook-x86.iso (producción)
make data           # arma out/data.img (ext4, label notbook-data)
make all            # iso + data
make iso-debug      # ISO debug/desarrollo con red automática + sshd (no producción)
make preview        # capturas de UI en Docker -> out/preview/out/*.png
make run            # QEMU visible con ISO + data.img
make run-headless   # QEMU sin ventana; capturas con SHOT=/ruta.ppm SHOT_AFTER=60
make shell          # shell dentro de la imagen de build
make clean          # limpieza de artefactos en out/
```

La ISO es híbrida BIOS/USB. Para grabarla a un pendrive (reemplaza su tabla de particiones):

```bash
dd if=out/notbook-x86.iso of=/dev/rdiskX bs=4m
```

Al arrancar la ISO, el menú de `isolinux` ofrece **notbook (live USB)**, **Instalar notbook en el disco** (borra el disco interno y pide confirmar escribiendo `s`) y **notbook (logs)**. La instalación crea una partición de sistema de 1 GB (`notbook-boot`, extlinux + squashfs) y una partición de datos con el resto (`notbook-data`). Ver [Instalación y sistema](ARQUITECTURA.md#instalación-y-arranque) para el detalle.

### ISO de depuración / desarrollo

`make iso-debug` genera `out/notbook-x86-debug.iso` con la app normal, `openssh-server`, red automática (Ethernet DHCP y WiFi guardada/local) y `sshd` root autorizado con la clave pública de la máquina que construye (`~/.ssh/id_ed25519.pub`). Si existe el archivo local `localwifi` (línea 1 = SSID, línea 2 = contraseña), se incluye sólo en esa ISO en `/etc/notbook/debug-wifi.tsv` (modo 600). En modo debug la WiFi nunca se apaga automáticamente. No incluir esta variante en producción.

## Uso rápido

En la netbook todo se maneja por teclado, sin mouse ni cursor. Atajos principales:

| Contexto | Teclas | Acción |
|---|---|---|
| Biblioteca | `←` `→` `↑` `↓`, `PageUp`/`PageDown`, `Home`/`End` | Mover selección en la grilla 4×2 |
| Biblioteca | `Enter`, `/`, `S`, `W`, `R`, `T`, `A`, `[` `]`, `Q` | Abrir, buscar, sincronizar, WiFi, recargar, tema, ajustes, brillo, apagar |
| Lector | `→` `↓` `Espacio` `PageDown` `Enter` / `←` `↑` `PageUp` `Backspace` | Página siguiente / anterior |
| Lector | `Esc`, `-`/`+`, `L`, `T`, `G`, `C`, `W`, `Q` | Biblioteca, tamaño de texto, interlineado, tema, ir a página, capítulos, WiFi, apagar |
| Diálogos | `W` | Elegir red, guardar contraseña visible, **Borrar red guardada** o **Apagar WiFi** |
| Diálogos | `G` / `C` / `Q` | Ir a página / capítulos / confirmar apagado (`S` suspende) |

Prueba rápida del entorno de desarrollo sin netbook:

```bash
make preview
# salida esperada: out/preview/out/library-sepia.png, reader-sepia.png, chapters-sepia.png, ...
```

La tabla completa de atajos, flujos de diálogos, WiFi, rsync y persistencia está en [ARQUITECTURA.md](ARQUITECTURA.md).

## Documentación

- [ARQUITECTURA.md](ARQUITECTURA.md): arquitectura completa del OS, arranque, datos, app, WiFi, red, instalación y atajos.
- [PERFORMANCE.md](PERFORMANCE.md): auditoría de rendimiento, decisiones para HDD, mediciones y validación en hardware real.
- [REPORT_EN.md](REPORT_EN.md): informe de cambios y validación en inglés.
- [AGENTS.md](AGENTS.md): guía para agentes de IA que trabajen en este repositorio.
- [IDEAS.md](IDEAS.md): backlog e ideas.

## Estructura

```text
.
├── src/                  # main.c (lector), seed.c (índice/portadas), evmon.c, sha256.c/h
├── initramfs/init        # initramfs: busca medio, squashfs + overlay, switch_root
├── overlay/              # sistema: OpenRC, inittab, notbook-* scripts y configs
├── overlay-debug/        # sólo ISO debug: red automática, sshd, wifi siempre activa
├── boot/isolinux.cfg     # menú de arranque: instalar / live / logs
├── packages/rootfs.txt   # paquetes Alpine del rootfs
├── scripts/              # build-iso.sh, build-data.sh, preview, QEMU
├── books/                # 23 EPUB incluidos en el live
├── firmware/b43/         # firmware WiFi BCM4312
├── sync/rsyncd.conf      # daemon rsync de ejemplo del host
├── assets/ design/       # capturas, fuentes y exploraciones de UI
└── Makefile              # build, preview y QEMU
```

## Licencia

<!-- TODO: definir licencia y agregar archivo LICENSE en la raíz -->
<!-- TODO: definir licencia y agregar archivo LICENSE en la raíz -->
No hay archivo `LICENSE` en el repositorio ni una licencia pública declarada. Hasta que el autor defina una, el proyecto debe considerarse de uso personal/interno sin licencia pública.

## Créditos

Proyecto nuevo armado desde cero para la HP Mini 110-1000. Reutiliza conocimiento y piezas de Choripine (firmware `b43` y experiencia Alpine/live en la netbook). Tipografías: Merriweather (lectura), Inter y Source Sans 3 (interfaz), DejaVu (fallbacks).
