# notbook

OS minimalista hecho a medida para la HP Mini 110-1000 (Atom N270, 2 GB RAM, HDD): Alpine Linux `linux/386` + MuPDF + SDL2 sobre KMSDRM, con lector EPUB y PDF a pantalla completa, teclado únicamente y el disco dormido mientras se lee. Es un proyecto de sistema operativo propio y no una app sobre un Linux genérico: incluye su initramfs, rootfs SquashFS con overlay en tmpfs, servicios OpenRC mínimos, política de energía para el HDD mecánico, instalador en disco, ISO live híbrida BIOS/USB y modo debug/desarrollo con SSH.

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

- **Probado en la HP Mini real:** arranque instalado sin USB, biblioteca/lector, KMSDRM con renderer `opengles2` (modo real 1024×576 escalado desde 1024×600), WiFi `b43` siempre encendida con reconexión y LED por estado, HDD `standby` con `-B 127 -S 12`, wake con lectura `O_DIRECT`, flush sin cambios sin despertar el disco, gobernador `ondemand` (99% ocioso a 800 MHz), atenuación/apagado de pantalla por inactividad, suspensión/reanudación con `success:1`, y la app ociosa con `poll()` bloqueante en ~0 jiffies.
- **Build final desplegado en la HP Mini:** `notbook 0.4` build `261218-2110` (ver [PERFORMANCE.md](PERFORMANCE.md) para mediciones reales en batería y pendientes).
- **Autonomía estimada (medida en la HP Mini real, build `261218-1631`):** **~2,4–2,5 h** de lectura continua con WiFi conectada y pantalla al 5% o apagada por inactividad (consumo medio ~0,80 A / ~9,5 W; 100% → 45% en ~79 min, ~0,70%/min). Con la WiFi en soft-off el consumo baja a ~8,9 W (~1 W menos). La batería actual tiene ~78% de salud (1993/2550 mAh), así que en una batería nueva la autonomía escalaría proporcionalmente (~3 h estimadas).
- **Servidor web local:** con la WiFi activa, abrí `http://192.168.1.121/` desde la red local para subir `.epub`/`.pdf`, renombrar, borrar o descargar libros (más liviano que SMB; probado en la HP Mini).
- **Pendiente de validación física final:** confirmación visual del LED, pérdida/retorno real de AP, teclado físico/tapa, suspensión automática en biblioteca sobre batería y autonomía con PDF escaneado/JPX o transferencia WiFi activa.
- **Backlog:** lector RSS offline y compartir artículos/libros. Las notas se quitaron del código en `9390b22` y no están presentes.

El detalle de rendimiento, decisiones de HDD y validación real está en [PERFORMANCE.md](PERFORMANCE.md) y [REPORT_EN.md](REPORT_EN.md).

## Requisitos

- **Para construir:** Docker con soporte `linux/386`, `make`, `bash`. Para QEMU: `qemu-system-i386` y `nc`. Opcional: `rsync` para el daemon de sincronización del host.
- **Para bootear la ISO:** HP Mini con CPU x86/Atom N270, BIOS, 2 GB RAM y pantalla 1024×600 (el hardware real reporta modo LVDS 1024×576; la UI se escala). La WiFi integrada BCM4312 requiere el firmware incluido en `firmware/b43`.
- **Datos persistentes:** partición ext4 con label `notbook-data` montada en `/data` (`books/`, `state/`). El instalador la crea; en QEMU se usa `out/data.img`.

## Instalación y build

Todo el build corre dentro de Docker `linux/386` mediante el `Makefile`:

```bash
make iso            # compila app/evmon/seed y arma out/notbook-x86.iso (común, con SSH)
make data           # arma out/data.img (ext4, label notbook-data)
make all            # iso + data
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

### SSH de diagnóstico y WiFi local

Hay una sola ISO común (`make iso`). Incluye `openssh-server` sólo con clave pública: la clave de la máquina que construye (`~/.ssh/id_ed25519.pub`) se copia a `out/authorized_keys` y queda autorizada para root (sin password). Si existe el archivo local `localwifi` (línea 1 = SSID, línea 2 = contraseña), se incluye sólo dentro de la ISO como `/etc/notbook/localwifi.tsv` (modo 600). Al arrancar, con AC o batería, intenta conectar la WiFi y la mantiene encendida; si no hay redes guardadas abre el selector `W`.

## Uso rápido

En la netbook todo se maneja por teclado, sin mouse ni cursor. Atajos principales:

| Contexto | Teclas | Acción |
|---|---|---|
| Biblioteca | `←` `→` `↑` `↓`, `PageUp`/`PageDown`, `Home`/`End` | Mover selección en la grilla 4×2 |
| Biblioteca | `Enter`, `B`, `S`, `W`, `R`, `T`, `A`, `[` `]`, `H`, `Q` | Abrir, buscar, sincronizar, WiFi, recargar, tema, ajustes, brillo, reloj, apagar |
| Lector | `→` `↓` `Espacio` `PageDown` `Enter` / `←` `↑` `PageUp` `Backspace` | Página siguiente / anterior |
| Lector PDF | `Z`; con zoom `↑`/`↓` | Ciclar zoom 100–200%; scroll vertical de la página |
| Lector | `Esc`, `,`/`.`, `L`, `T`, `G`, `C`, `W`, `H`, `Q` | Biblioteca, tamaño de texto, interlineado, tema, ir a página, capítulos, WiFi, reloj, apagar |
| Diálogos | `W` | Elegir red, guardar contraseña visible, **Borrar red guardada** o **Apagar WiFi** |
| Diálogos | `G` / `C` / `Q` | Ir a página / capítulos / confirmar apagado (`Enter` apaga, `R` reinicia, `S` suspende) |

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
├── overlay/              # sistema: OpenRC, inittab, notbook-* scripts, sshd y configs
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

Licencia [MIT](LICENSE): uso, modificación y redistribución permitidos manteniendo el aviso de copyright.

## Créditos

Proyecto nuevo armado desde cero para la HP Mini 110-1000. Reutiliza conocimiento y piezas de Choripine (firmware `b43` y experiencia Alpine/live en la netbook). Tipografías: Merriweather (lectura), Inter y Source Sans 3 (interfaz), DejaVu (fallbacks).
