# notbook

Sistema operativo minimalista para una netbook HP Mini reconvertida a lector de libros digitales (ereader).

## Contenido

- [Capturas](#capturas)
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

Servidor web local:

![Servidor web local de notbook](assets/preview-web.png)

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

- [ARQUITECTURA.md](ARQUITECTURA.md): especificaciones técnicas del OS, arranque, datos, app, WiFi, red, instalación y atajos.

## Estructura

```text
.
├── src/                  # main.c (lector), seed.c (índice/portadas), evmon.c, sha256.c/h
├── initramfs/init        # initramfs: busca medio, squashfs + overlay, switch_root
├── overlay/              # sistema: OpenRC, inittab, notbook-* scripts, sshd y configs
├── boot/isolinux.cfg     # menú de arranque: instalar / live / logs
├── packages/rootfs.txt   # paquetes Alpine del rootfs
├── scripts/              # build-iso.sh, build-data.sh, preview, QEMU
├── firmware/b43/         # firmware WiFi BCM4312
├── sync/rsyncd.conf      # daemon rsync de ejemplo del host
├── assets/ design/       # capturas, fuentes y exploraciones de UI
└── Makefile              # build, preview y QEMU
```

## Licencia

Licencia [MIT](LICENSE): uso, modificación y redistribución permitidos manteniendo el aviso de copyright.

## Créditos

Proyecto nuevo armado desde cero para la HP Mini 110-1000. Reutiliza conocimiento y piezas de Choripine (firmware `b43` y experiencia Alpine/live en la netbook). Tipografías: Merriweather (lectura), Inter y Source Sans 3 (interfaz), DejaVu (fallbacks).
