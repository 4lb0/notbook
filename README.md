# notbook 0.4

Lector de EPUB minimalista para la HP Mini (Atom N270, 2 GB RAM, pantalla 1024×600, HDD), pensado para leer sin distracciones y con teclado únicamente (sin mouse ni cursor).

- **Base:** Alpine Linux (`x86`, `linux/386`), MuPDF (`libmupdf`) + SDL2 + SDL2_ttf.
- **Video:** KMSDRM directo (sin Xorg, sin dbus, sin audio).
- **Arranque:** live ISO híbrida BIOS/USB con rootfs `squashfs` + overlay en `tmpfs`, o instalación en disco con `extlinux`.
- **Datos:** partición ext4 con label `notbook-data` montada en `/data` (`books/`, `state/`).



## Capturas

Splash de arranque (Plymouth):

![Splash de notbook](assets/notbook-splash.png)

Biblioteca:

![Biblioteca de notbook](assets/preview-library.png)

Lector:

![Lector de notbook](assets/preview-reader.png)

## Estado y alcance

### v1 (implementado)

- Biblioteca con grilla 4×2 y búsqueda por título/autor (insensible a acentos), ordenada por lectura reciente primero y luego alfabéticamente.
- Lector EPUB con Merriweather y paginado a 1024×600.
- Temas: **Sepia** (por defecto), **Claro**, **Noche** y **Ámbar**.
- Progreso por libro con bookmark layout-independiente de MuPDF (`fz_make_bookmark`).
- Brillo por sysfs (`[` / `]`), persistido.
- Barra lateral derecha con batería/AC, estado WiFi, IP de red, atajos con iconos y `notbook 0.3` al pie.
- Pie del lector: título a la izquierda, página en el centro y capítulo actual (según outline del EPUB) a la derecha.
- Estado en `/run/notbook` (tmpfs) con volcado a `/data/state`.
- Sincronización de biblioteca por `rsync` on-demand (`S`), con WiFi encendido solo durante la operación.
- WiFi b43 (BCM4312) apagado por defecto, redes guardadas desde la app (`W`).
- Energía: cierre de tapa = flush + sync + suspender; apagado seguro desde `Q`.
- Live ISO híbrida (BIOS/USB) con libros incrustados e índice/portadas precargados.
- Instalación en el disco interno desde el menú de arranque (partición de sistema + partición de datos).

### v2 / mejoras ya incorporadas

- **Tamaño de texto** (`-`/`+`, 10–28 px, por defecto 18) e **interlineado** (`L`, 1.30/1.45/1.60/1.75, por defecto 1.75), persistidos y con re-layout al vuelo (muestran un diálogo de progreso mientras re-layouta).
- **Ir a página** (`G`) y **lista de capítulos** (`C`, outline del EPUB resuelto con `fz_resolve_link`).
- Recarga manual de la biblioteca (`R`).
- Ajustes (`A` en biblioteca): URL del servidor rsync (`SYNC_URL`), guardada en `/run/notbook/sync_url` y persistida a `/data/state/sync_url`.

### Pendiente / backlog

- Lector **RSS offline** (feeds descargados con la misma política de red on-demand y cacheados en `/data`, idealmente en formato legible por MuPDF).
- **Compartir** artículos/libros.

### Verificado en la HP Mini real

Probado por el usuario en la netbook con fotos y sesiones reales:

- Arranque BIOS desde el pendrive live con pantalla KMSDRM 1024×600 y teclado funcionando.
- Biblioteca, lector, temas y barra de estado con batería %
- Diálogo y apagado funcionando (`Q` → `Enter` (en el diálogo: `S` suspende)); al quitar el pendrive tras la carga inicial la experiencia mejora notablemente (rootfs en caché de RAM).
- La falla intermitente de pantalla (ruido/líneas) es un problema físico del flex/panel de esa unidad, no de software.

## Arquitectura

```
                 ┌─────────────────────────────────────────────┐
                 │                HP Mini (BIOS)               │
                 └──────────────────────┬──────────────────────┘
                                        │
        ┌───────────────────────────────┴───────────────────────────────┐
        │                         Arranque                              │
        │  Live ISO/USB (isolinux)          Disco instalado (extlinux)  │
        │  └─ initramfs/init                └─ /boot/vmlinuz            │
        │     ├─ squashfs ro (/ro)             /boot/initramfs          │
        │     └─ overlay tmpfs (/rw)  ─────── /live/rootfs.squashfs     │
        └───────────────────────────────┬───────────────────────────────┘
                                        │
                     root efímero (overlay) + /data persistente
                                        │
        ┌───────────────────────────────┼───────────────────────────────┐
        │                               │                               │
   /usr/local/bin/notbook        notbook-data-mount             /data (ext4)
   (MuPDF + SDL2 + TTF)          ├─ monta label notbook-data   ├─ books/*.epub
   ├─ biblioteca / lector        ├─ restaura /run/notbook       ├─ state/
   ├─ notas / capítulos / goto   │    desde /data/state         │   ├─ progress/<id>.json
   ├─ brillo / temas / ajustes   ├─ siembra índice/portadas    │   ├─ last
   └─ KMSDRM (sin Xorg)          │    de /usr/share/notbook     │   ├─ settings.json
                                 └─ apaga WiFi por defecto      │   ├─ brightness
                                                                │   ├─ wifi.tsv
   notbook-evmon (evdev) ── tapa → notbook-power lid            │   └─ covers/
                        ├── teclas brillo → notbook-brightness
                        └── botón encendido → notbook-power poweroff

   Red on-demand (solo sync/escaneo): b43 + wpa_supplicant + udhcpc
   → rsync desde rsync://<host>:8730/ebooks/ al terminar: WiFi off
```

### Componentes principales

- `src/main.c`: app SDL2 + MuPDF (biblioteca, lector, temas, notas, capítulos, WiFi, sync, energía).
- `src/seed.c`: herramienta de build que genera índice y portadas BMP en `/usr/share/notbook`.
- `src/evmon.c`: monitor evdev para tapa, botón de encendido y teclas de brillo.
- `initramfs/init`: busca el medio con `/live/rootfs.squashfs`, monta squashfs + overlay tmpfs y hace `switch_root`.
- `overlay/`: scripts y configuración del sistema (OpenRC, inittab, `notbook-*`).
- `sync/rsyncd.conf`: daemon rsync de ejemplo para el host.

### Estado y persistencia

- `/run/notbook` (tmpfs): estado vivo (`progress/`, `covers/`, `cache/`, `.dirty/`, `last`, `settings.json`, `brightness`, `wifi.tsv`, `index.tsv`).
- `/data/state`: copia persistente del estado; se vuelca con `notbook-flush` (tapa, apagado, sync, batería baja y cada 120 s con AC, de forma asíncrona e incremental). Cada escritura atómica deja una marca en `/run/notbook/.dirty/`; el flush copia sólo esos archivos (sin depender de mtime/RTC), escribe cada destino con temporal + `mv` atómico y sincroniza `/data` con `sync -f`; si no hay cambios no toca el HDD.
- Progreso: `progress/<id>.json` con `bookmark` (MuPDF), `page`, `total` y firma de layout (`fs`, `lh`, `lv`).
- Caché de layout: `/usr/share/notbook/cache` (precomputada en build para los libros incluidos) y `/data/state/cache` (libros nuevos/sincronizados); contiene el acelerador EPUB de MuPDF (conteo de páginas por capítulo) y el outline con páginas resueltas. Se lee directo de esas ubicaciones, sin copiarse a tmpfs en el arranque.
- Libros incluidos: si la copia en SquashFS (`/mnt/live/ro/data/books`) coincide en tamaño/mtime con `/data/books`, la app lee el EPUB desde SquashFS (en live USB no toca el HDD de datos). Al abrir un libro se calienta en page cache del kernel el EPUB completo (hasta 64 MB) y se precargan portadas/textos de la biblioteca y el outline junto al documento en la LRU, para que la lectura y el cambio entre libros recientes no despierten el HDD.
- Al arrancar sin estado previo, `notbook-data-mount` copia el índice precomputado desde `/usr/share/notbook`; las portadas se leen bajo demanda y luego se precargan en RAM tras el primer frame. La importación USB de arranque y el apagado de WiFi corren en segundo plano después de marcar `/run/notbook-ready`.
- Ver [PERFORMANCE.md](PERFORMANCE.md) para la auditoría de rendimiento, decisiones específicas de HDD, mediciones antes/después y lista de validación en hardware real; [REPORT_EN.md](REPORT_EN.md) contiene el informe completo de cambios en inglés.

## Requisitos

### Build (host)

- Docker Desktop (con soporte `linux/386`; los targets usan `--platform linux/386`).
- `make`, `bash`.
- Para probar: `qemu-system-i386` y `nc` (el script de QEMU usa `nc -U` para el monitor).
- Opcional: `rsync` del host para el daemon de sincronización.

### Ejecución (netbook)

- CPU x86/Atom N270, 2 GB RAM, pantalla 1024×600, BIOS.
- **Firmware WiFi b43**: el driver BCM4312 usa `/lib/firmware/b43`; el repo lo incluye en `firmware/b43` y `build-iso.sh` lo copia al rootfs. Sin firmware, `b43` no levanta y solo funciona el fallback por ethernet (QEMU).
- Disco/partición de datos ext4 con label `notbook-data` (el instalador la crea; en QEMU se usa `out/data.img`).

## Build

Todo el build corre dentro de Docker (`linux/386`) mediante el `Makefile`:

```sh
make iso           # ISO + app + initramfs
make iso-debug     # ISO de depuración/desarrollo: red + sshd (NO producción)
make data          # disco de datos ext4 (out/data.img)
make all           # iso + data
make preview       # capturas de UI en Docker (ver más abajo)
make dev-image     # construye la imagen de preview (Dockerfile.dev)
make run           # QEMU visible (ISO + data.img)
make run-headless  # QEMU sin ventana (tests/capturas; serial en out/serial.log)
make shell         # shell dentro de la imagen de build
make clean         # limpia ISO, data.img, logs y capturas de out/
```

### ISO de depuración / desarrollo (`make iso-debug`)

Genera `out/notbook-x86-debug.iso` (separada de la ISO de producción, versión
visible `notbook 0.4d` + build id) con `openssh-server`, un servicio OpenRC
propio y la clave pública de esta máquina (`~/.ssh/id_ed25519.pub`) en
`/root/.ssh/authorized_keys`. Si existe el archivo local `localwifi` (línea 1 =
SSID, línea 2 = contraseña), se incluye SÓLO en esta ISO debug en
`/etc/notbook/debug-wifi.tsv` (modo 600) y se usa automáticamente al arrancar.
En modo debug la WiFi nunca se apaga automáticamente (ni por `notbook-wifi-off`
ni por sync/apagado). Al arrancar levanta Ethernet por DHCP, intenta conectar
WiFi local/guardada, inicia `sshd` en el puerto 22 (root sólo por clave pública,
sin password) y registra el estado en `/var/log/notbook-debug-net.log`. Sirve
para validar hardware real por SSH; no se incluye en la ISO normal.

Variables útiles:

- `ARCH=x86` (por defecto)
- `ZSTD_LEVEL=12` (compresión del squashfs)
- `ALPINE_BRANCH=edge` (por defecto)

Salida:

- `out/notbook-x86-<fecha>.iso` y symlink `out/notbook-x86.iso`
- `out/data.img`

> La ISO no se regenera automáticamente al cambiar el repo: hay que pedir/ejecutar `make iso` explícitamente cuando se necesite una imagen nueva.

## Preview rápido con Docker

Renderiza capturas de la interfaz sin regenerar la ISO ni arrancar QEMU. Usa `Dockerfile.dev` (imagen `notbook-dev`, se compila una sola vez con `make dev-image` o automáticamente), `scripts/preview.sh` / `scripts/preview-inner.sh` y el modo `--shot` de la app con SDL dummy (`SDL_VIDEODRIVER=dummy`, renderer software). Genera BMP dentro del contenedor y los convierte a PNG con `sips` en macOS.

```sh
make preview                    # todas las vistas en out/preview/out/*.png
make preview STATE=reader THEME=2
make dev-image                  # fuerza la construcción de la imagen notbook-dev
```

- `STATE`: `all` (por defecto), `library`, `reader`, `chapters`, `goto`, `wifi`, `power`, `settings`.
- `THEME`: `0` Sepia, `1` Claro, `2` Noche, `3` Ámbar.
- También se pueden pasar `PAGE` y `BOOK` (índice), o los argumentos posicionales: `scripts/preview.sh reader 2`.

Con `STATE=all` se generan `library-sepia`, `reader-sepia`, `chapters-sepia`, `wifi-sepia`, `goto-sepia`, `library-claro`, `reader-noche` y `library-ambar`. Con un `STATE` puntual se genera `<state>-theme<N>.png`. Salida: `out/preview/out/`.

## QEMU

`scripts/run-qemu.sh` emula la netbook: `-cpu n270 -smp 1 -m 2048`, pantalla 1024×600, teclado USB, disco de datos IDE (`out/data.img`), red `user` con `e1000` (el host es `10.0.2.2`).

```sh
make run            # ventana (cocoa en macOS)
make run-headless   # sin ventana; monitor en /tmp/notbook-mon.sock, serial en out/serial.log
```

Se pueden sobreescribir `ISO=...` y `DATA=...` para usar otras imágenes. En headless, `SHOT=/ruta.ppm SHOT_AFTER=60` toma una captura al tiempo indicado y sale.

## Instalación en HDD desde el live

1. Arrancar la ISO/USB (BIOS). En el menú de `isolinux` hay tres opciones:
   - **Instalar notbook en el disco (borra el disco interno)** → pasa `notbook.install=1` al kernel.
   - **notbook (live USB)** → arranque live normal.
   - **notbook (logs)** → consola de diagnóstico.
2. La opción de instalación ejecuta `/usr/local/bin/notbook-install`:
   - Detecta el disco interno no removible (descarta USB y el medio de arranque).
   - Pide escribir `s` para confirmar (o `--yes` / `notbook.install=force`).
   - Reparticiona con `sfdisk` en DOS: partición 1 de 1 GB (`notbook-boot`, ext4, `extlinux` + `/boot/vmlinuz`, `/boot/initramfs`, `/live/rootfs.squashfs`, `extlinux.conf`) y partición 2 con el resto (`notbook-data`, ext4, `books/` y `state/`).
   - Copia los EPUB del live a `/data/books` y la caché inicial de índice/portadas, además de `wifi.tsv`/`settings.json` si ya existían en `/run/notbook`.
3. Al terminar, sacar el pendrive/ISO y reiniciar.

> La instalación **borra todo** el disco interno elegido.

En el **primer arranque tras instalar** (marcador `/data/state/.firstboot`), o si una instalación queda sin libros, la app levanta WiFi automáticamente: con redes guardadas intenta conectar y sincronizar, y sin ninguna configurada abre el selector de redes (`W`). Además importa EPUBs desde pendrives USB: al arrancar (`notbook-data-mount` llama a `notbook-import-usb`) y en caliente por regla udev (`99-notbook-usb.rules`); soporta particiones vfat/ext4/etc. y el pendrive live de notbook montando su `rootfs.squashfs` y copiando `/data/books/*.epub`.

## Uso y atajos de teclado

### Biblioteca

| Tecla | Acción |
|---|---|
| `←` `→` `↑` `↓` | Mover selección en la grilla 4×2 |
| `PageUp` / `PageDown` | Mover de a 8 |
| `Home` / `End` | Primera / última |
| `Enter` | Abrir libro |
| `/` | Buscar por título o autor (sin acentos) |
| `Esc` | Limpiar búsqueda / salir de búsqueda |
| `S` | Sincronizar biblioteca por rsync |
| `W` | Escanear/guardar redes WiFi, borrar red guardada o apagar WiFi |
| `R` | Recargar biblioteca |
| `T` | Cambiar tema |
| `[` `]` (o `-` `+`) | Bajar / subir brillo (10%) |
| `Q` | Apagar (con confirmación) |

### Lector

| Tecla | Acción |
|---|---|
| `→` `↓` `Espacio` `PageDown` `Enter` | Página siguiente |
| `←` `↑` `PageUp` `Backspace` | Página anterior |
| `Esc` | Volver a la biblioteca |
| `-` / `+` | Achicar / agrandar texto (persistido) |
| `L` | Ciclar interlineado (persistido) |
| `T` | Cambiar tema (persistido) |
| `[` `]` | Brillo |
| `N` | Abrir/cerrar notas de texto plano a media pantalla |
| `G` | Ir a número de página |
| `C` | Lista de capítulos (outline del EPUB) |
| `Q` | Apagar (con confirmación) |

### Notas (con `N` activo)

| Tecla | Acción |
|---|---|
| Texto normal | Escribir (se guarda automáticamente en `/data/notes/<id>.txt`) |
| `Enter` | Nueva línea |
| `←` `→` | Mover cursor |
| `Backspace` | Borrar |
| `Esc` o `N` | Cerrar notas |
| `[` `]` | Brillo |

### Diálogos

- `G`: ingresar dígitos y `Enter` para ir a la página; `Backspace` borra; `Esc` cancela.
- `C`: `↑`/`↓`, `PageUp`/`PageDown` y `Enter` para saltar; `Esc` cierra.
- `W`: elegir red con `↑`/`↓` y `Enter`; ingresar contraseña (vacía para red abierta) y `Enter` guarda; `Esc` cancela.
- `W`: la lista incluye las redes escaneadas, **Borrar red guardada** (abre la
  lista de redes guardadas; `↑`/`↓` elige, `Enter`/`Supr` borra, `Esc` vuelve) y
  **Apagar WiFi**. En el campo de contraseña se muestra el texto en claro para
  poder revisarlo/editarlo.
- `Q`: `Enter`/`Y` confirma apagado, `Esc`/`N` cancela; `S` suspende.

## Sincronización de libros (rsync)

En el host, levantar el daemon con la configuración incluida:

```sh
rsync --daemon --config=sync/rsyncd.conf --port=8730
```

(`sync/rsyncd.conf` sirve `books/` en el módulo `ebooks`; en QEMU el host se ve como `10.0.2.2`.)

URL por defecto en `/etc/notbook/sync.conf`:

```
rsync://10.0.2.2:8730/ebooks/
```

Desde la biblioteca, `S` ejecuta `/usr/local/bin/notbook-sync`: prende WiFi (o usa ethernet en QEMU), sincroniza con `rsync` hacia `/data/books/`, recarga la biblioteca y apaga/descarga el WiFi al terminar. El resultado se muestra en un diálogo; el log queda en `/run/notbook/sync.log`.

## WiFi (b43)

- Chip BCM4312 con driver `b43`, **apagado por defecto**: `overlay/etc/modprobe.d/notbook-wifi.conf` blacklistea `b43`/`b43legacy`/`brcmsmac`, `rfkill` bloquea la radio y `notbook-wifi-off` apaga el LED azul al arrancar.
- `notbook-wifi-off` carga `b43` al arrancar, bloquea la radio por `rfkill` y apaga el LED azul. El módulo **queda cargado** (con la radio bloqueada): en la HP Mini, descargarlo (`rmmod b43`) hace que el LED azul vuelva a prenderse. La interfaz se considera apagada según `rfkill`.
- Conexión con `wpa_supplicant` + `udhcpc`.
- Redes guardadas por la app en `/run/notbook/wifi.tsv`: una línea por red con `SSID<TAB>PSK` (PSK vacío = red abierta). Se persiste a `/data/state/wifi.tsv` con el flush (`wifi.tsv` queda marcado en `.dirty`); `/run/notbook/wifi.tsv` es la copia viva que usan la app, `notbook-wifi` y `notbook-sync`. Al sincronizar se prueban automáticamente. `WIFI_SSID`/`WIFI_PSK` en `/etc/notbook/sync.conf` son un fallback opcional.
- Las operaciones WiFi (`notbook-wifi`, `notbook-sync`) y el apagado de arranque (`notbook-wifi-off`) se serializan con `flock` sobre `/run/notbook-wifi.lock` y la marca `/run/notbook/wifi_wanted`: si la app/usuario ya pidió WiFi, el apagado de arranque no lo pisa. El apagado explícito desde la app (`W` → Apagar WiFi) sí limpia las marcas y apaga la radio.
- Al guardar una red con `W`, la app corre `notbook-wifi connect`, verifica asociación + IP y muestra si conectó; si conecta, **deja el WiFi encendido y marca `/run/notbook/wifi_keep`**, con batería o enchufado. **W enciende el WiFi y lo deja encendido** (también desde el lector); para apagarlo manualmente: `W` y elegir **Apagar WiFi** al final de la lista.
- Después de sincronizar (`S`): si el WiFi fue prendido manualmente (`wifi_keep`) o el equipo está enchufado (AC/cargando), queda conectado; si el sync lo levantó solo y está con batería, lo apaga al terminar.
- La barra lateral muestra la **IP de red** del equipo cuando hay WiFi/conexión, y los diálogos de WiFi/sync muestran la IP y la URL de rsync externo.
- **rsync desde afuera**: el notbook levanta un rsync daemon propio en el puerto `8730` (`/etc/notbook/rsyncd.conf`, módulo `/books` -> `/data/books`) cuando el WiFi queda conectado. Desde la Mac:
  ```sh
  rsync -av libros/ rsync://IP_DEL_NOTBOOK:8730/books/
  ```
  La app detecta cambios en `/data/books` y reindexa la biblioteca automáticamente.
- **Firmware**: `firmware/b43` del repo se instala en `/lib/firmware/b43` durante `make iso` (tarball de Choripine). Sin firmware, `b43` no crea la interfaz `wlan*` y `W`/`S` no pueden levantar la radio.
- Fallback: si no hay WiFi disponible, `notbook-sync` usa `eth0`/`en*` (en QEMU `eth0` con `e1000` y DHCP).

## Energía y estado

- `notbook-flush`: copia sólo los archivos marcados en `/run/notbook/.dirty/` hacia `/data/state` y sincroniza `/data` (`sync -f`), serializado con `flock`; sin cambios no escribe en el HDD.
- `notbook-data-mount start|stop`: monta el disco `notbook-data` (o el legacy `ereader-data`) en `/data`, restaura estado a `/run/notbook`, siembra índice/portadas, importa EPUBs de pendrives USB, apaga WiFi y marca `/run/notbook-ready`; al parar hace flush y desmonta.
- `notbook-disk`: política del HDD con `hdparm`. Con AC (`auto` → `on`): disco siempre activo (`-B 254 -S 0 -W 1`). Con batería (`off`): APM moderado que permite spindown y standby a los 60 s (`-B 127 -S 12`). `wake` despierta el disco con una lectura mínima (sin escribir metadata).
- `notbook-power lid|suspend`: despierta disco, flush + sync y suspende (`echo mem > /sys/power/state`). `poweroff`: flush + sync + apagado.
- `notbook-evmon`: lee `/dev/input/event*`; tapa cerrada → `notbook-power lid`; teclas de brillo → `notbook-brightness ±10`; botón de encendido → `notbook-power poweroff`.
- Batería baja (≤10% descargando): la app guarda estado y suspende.
- Con AC, la app vuelca cambios periódicamente (cada 30 s si hay cambios).

## Solución de problemas

### Pantalla

- La app usa `SDL_VIDEODRIVER=kmsdrm` sobre `/dev/dri/card0` con renderer `opengles2`; no hay Xorg.
- Si la pantalla queda negra al arrancar, revisar `/var/log/notbook.log` y `out/serial.log` en QEMU. La app ya fuerza un segundo frame completo por el problema conocido de KMSDRM/GBM + llvmpipe.
- En la netbook real hay una falla intermitente de pantalla atribuida al flex/panel (pendiente de reemplazo); no confundir con un problema de software.

### Firmware WiFi b43

- Si `W` no lista redes o `S` no encuentra interfaz: verificar que exista `/lib/firmware/b43/` y que `dmesg | grep b43` no reporte firmware faltante.
- En QEMU no hay radio WiFi real: el sync usa `eth0` automáticamente.

### Libros / sincronización

- Si `S` falla: confirmar que el daemon rsync del host está corriendo en el puerto 8730, que la URL en `/etc/notbook/sync.conf` es correcta y que hay red (WiFi guardada o ethernet).
- Ver logs en `/tmp/notbook-sync.log` (app) y `/run/notbook/sync.log` (script).
- Conectar un pendrive con EPUBs (FAT/ext4 o el propio pendrive live) dispara `notbook-import-usb`; en caliente la app reindexa sola al detectar `/run/notbook/usb-imported`.
- Si se copiaron EPUB a mano al disco de datos, usar `R` en la biblioteca o reiniciar para reindexar.

### USB / arranque

- La ISO es híbrida BIOS: grabar a pendrive con `dd` (o herramienta equivalente) y arrancar en modo BIOS/Legacy.
- El instalador ignora dispositivos removibles/USB y se niega a instalar sobre el medio de arranque; sacar el pendrive/ISO al finalizar.
- Si el menú de arranque no aparece, revisar orden de arranque/BIOS. La opción **notbook (logs)** muestra los logs por consola serie (`ttyS0`, 115200).

## Estructura de directorios

```
.
├── Makefile                  # targets de build/QEMU
├── Dockerfile                # imagen de build linux/386 (Alpine + toolchain)
├── Dockerfile.dev            # imagen de preview rápido (notbook-dev)
├── books/                    # 23 EPUB de ejemplo incrustados en el live
├── boot/isolinux.cfg         # menú de arranque: instalar / live / logs
├── initramfs/init            # initramfs: squashfs + overlay tmpfs
├── packages/rootfs.txt       # paquetes Alpine del rootfs
├── overlay/
│   ├── etc/                  # inittab, OpenRC, modprobe.d, sync.conf, sysctl
│   └── usr/local/bin/        # notbook-* (flush, data-mount, disk, power, wifi, sync, install, start, brightness)
├── src/
│   ├── main.c                # lector (MuPDF + SDL2 + SDL2_ttf)
│   ├── seed.c                # índice y portadas precomputados
│   ├── evmon.c               # monitor evdev (tapa/botón/brillo)
│   └── sha256.c/.h           # hash de libros
├── scripts/
│   ├── build-iso.sh          # compila app/evmon/seed, arma rootfs, squashfs e ISO
│   ├── build-data.sh         # arma out/data.img (ext4, label notbook-data)
│   ├── preview.sh            # wrapper Docker del preview (make preview)
│   ├── preview-inner.sh      # corre dentro del contenedor y genera capturas
│   ├── run-qemu.sh           # VM HP Mini (visible/headless/captura)
│   └── qemu-type.py          # helper para tipear en el monitor de QEMU
├── sync/rsyncd.conf          # daemon rsync del host (módulo ebooks)
├── PERFORMANCE.md            # auditoría de rendimiento, benchmarks y validación HDD
├── design/
│   ├── theme-picker.html     # selector de 10 temas y 3 tipografías (exploración)
│   ├── font-tournament.html  # torneo temporal de fuentes
│   └── fonts/                # fuentes usadas en el diseño
├── IDEAS.md                  # backlog (algunas ideas ya implementadas)
└── out/                      # artefactos de build (ignorado por git)
```

## Créditos

Proyecto nuevo, armado desde cero para la HP Mini. Reutiliza conocimiento y piezas de **Choripine** (en especial el firmware `b43` en tarball y la experiencia con Alpine/live en la netbook). Tipografías: Merriweather (lectura), Inter y Source Sans 3 (interfaz), DejaVu (fallbacks).

## Pendientes

- Ver la lista detallada de validación de rendimiento y HDD en [PERFORMANCE.md](PERFORMANCE.md).
- A verificar en hardware real con la próxima ISO:
  - escaneo WiFi (`W`) y auto-conexión/setup en primer arranque (el firmware b43 ya quedó incluido),
  - importación de EPUBs desde pendrive USB (en boot y en caliente),
  - instalador a HDD (extlinux + partición de datos),
  - iconos/atajos nuevos de la barra lateral y ajustes de buscador/ir a página,
  - suspensión manual (`Q` dentro del diálogo) y suspensión por tapa,
  - control de brillo por sysfs.
- Reemplazo físico del flex/panel por la falla intermitente de pantalla de la unidad actual.
- Implementar RSS offline y compartir.
- Actualizar `IDEAS.md` para reflejar lo ya implementado (notas, tamaño/interlineado, `G`/`C`, instalación en HDD, barra lateral con iconos, importación USB).
