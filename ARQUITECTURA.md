# Arquitectura de notbook

notbook es un sistema operativo mínimo hecho a medida para la HP Mini 110-1000 (Atom N270, 2 GB de RAM, HDD mecánico, GPU Intel 945GM, pantalla 1024×600). No es una aplicación de escritorio sobre una distribución genérica: el kernel, el initramfs, el rootfs SquashFS, los servicios OpenRC, la política de energía, el instalador, la ISO de arranque y el lector forman un conjunto cerrado pensado para esa netbook.

- **Base:** Alpine Linux `edge` para `x86` (`linux/386`), sin Xorg, sin Wayland, sin D-Bus, sin audio y sin swap.
- **Interfaz:** SDL2 sobre KMSDRM con renderer OpenGL ES 2 (`opengles2`), MuPDF y SDL2_ttf.
- **Sistema de archivos raíz:** SquashFS de solo lectura con overlayfs efímero en tmpfs (60 % de la RAM).
- **Datos persistentes:** partición ext4 con label `notbook-data` montada en `/data` (`books/` y `state/`).
- **Entrada:** únicamente teclado, sin mouse ni cursor; toda la interfaz está en español.
- **Estado medido y pendientes:** ver [PERFORMANCE.md](PERFORMANCE.md) y [REPORT_EN.md](REPORT_EN.md).

## Visión general

```text
BIOS
 └─ isolinux (live USB) o extlinux (disco interno)
     └─ /boot/vmlinuz + /boot/initramfs
         └─ initramfs/init
             ├─ busca medio con /live/rootfs.squashfs (live_media=iso|hdd)
             ├─ monta SquashFS en /ro (solo lectura)
             ├─ monta tmpfs en /rw y overlayfs como raíz
             └─ switch_root → /sbin/init (OpenRC)
                 ├─ sysinit: devfs, dmesg, udev, notbook-splash (antes de udev-trigger), udev-trigger
                 ├─ boot: modules, sysctl, hostname, bootmisc, seedrng, localmount
                 ├─ default:
                 │   ├─ notbook-data → /data + restauración de estado en /run/notbook
                 │   ├─ notbook-evmon → tapa, botón de encendido, brillo
                 │   ├─ notbook-wifiled → LED WiFi por estado de conexión
                 │   ├─ notbook-net → sshd (clave pública) + Ethernet DHCP
                 └─ inittab:
                     ├─ tty1 → notbook-start → bucle de /usr/local/bin/notbook
                     └─ ttyS0 → consola serie de diagnóstico
```

| Capa | Componente | Responsabilidad | Ubicación |
|---|---|---|---|
| Arranque | `initramfs/init` | Encontrar el medio, montar SquashFS + overlay y cambiar de raíz | `initramfs/init` |
| Bootloader | isolinux / extlinux | Menú live, instalar, logs; arranque BIOS/USB | `boot/isolinux.cfg`, `notbook-install` |
| Sistema | OpenRC + scripts | Splash, montaje de datos, energía, WiFi, sync, sshd, importación USB | `overlay/` |
| Aplicación | `notbook` | Biblioteca, lector EPUB/PDF, temas, WiFi, sincronización, energía | `src/main.c`, `src/pdfjpx.c` |
| Monitor hardware | `notbook-evmon` | Tapa, botón de encendido y teclas de brillo por evdev | `src/evmon.c` |
| LED WiFi | `notbook-wifiled` | LED b43 event-driven según estado de conexión | `src/wifiled.c` |
| Web local | `notbook-web` | HTTP puerto 80: listar, subir, renombrar, borrar y descargar libros | `src/webd.c` |
| Precómputo | `seed` | Índice, portadas y cachés iniciales de layout/outline | `src/seed.c` |
| Empaquetado | Docker + Makefile | Rootfs, initramfs, SquashFS, ISO híbrida, disco de datos | `scripts/`, `packages/rootfs.txt` |

## Instalación y arranque

### ISO live e initramfs

La ISO es híbrida BIOS/USB (`isolinux` + MBR isohybrid). El menú de `boot/isolinux.cfg` expone:

- **notbook (live USB):** arranque normal con `live_media=iso quiet splash loglevel=3 nowatchdog mitigations=off console=tty1`.
- **Instalar notbook en el disco:** agrega `notbook.install=1`; `notbook-start` ejecuta `notbook-install` en lugar del lector.
- **notbook (logs):** mismo live pero con `console=ttyS0,115200` para diagnóstico.

El initramfs (`initramfs/init`) es mínimo y propio:

1. Monta `proc`, `sysfs`, `devtmpfs` y un `tmpfs` en `/run`.
2. Carga en un único `modprobe -q -a` sólo los módulos necesarios para block/USB/ISO/SquashFS/overlay (ata, scsi, usb-storage, squashfs, overlay, loop, isofs, ext4, etc.).
3. Busca un dispositivo con `/live/rootfs.squashfs`. Si la cmdline trae `live_media=iso`, durante los primeros 5 s ignora los dispositivos no removibles (evita montar el HDD interno mientras aparece el USB); a los 5 s habilita el fallback a todos. Además compara `/live/media.id` con el valor pedido (`iso` en live, `hdd` en instalado).
4. Monta el SquashFS en `/ro`, crea un tmpfs de hasta 60 % de RAM en `/rw` y arma overlayfs con `lowerdir=/ro`, `upperdir=/rw/upper`, `workdir=/rw/work`.
5. Mueve los montajes a `/mnt/live/{media,ro,rw}`, mueve `dev/sys/proc` al nuevo root y ejecuta `switch_root` sobre `/sbin/init`.

El rootfs es inmutable: los cambios de sistema viven en el overlay en RAM y se pierden al reiniciar. Sólo `/data` y lo que se vuelca explícitamente persiste.

### Instalador en disco interno

`notbook-install` se ejecuta desde el menú de arranque o con `/usr/local/bin/notbook-install [dispositivo]`:

- Detecta el primer disco interno no removible ni USB de más de 1 GB y se niega a instalar sobre el mismo dispositivo del que arranca.
- Pide confirmación escribiendo `s` o `S` (o acepta `notbook.install=force` en cmdline) y avisa que borra todo el disco.
- Crea tabla DOS y dos particiones: 1 GB para sistema con label `notbook-boot` (ext4) y el resto con label `notbook-data` (ext4).
- Instala `extlinux` en la partición de arranque con `/boot/vmlinuz`, `/boot/initramfs`, `/live/rootfs.squashfs`, `/live/media.id` (`hdd`) y un `extlinux.conf` con entradas `notbook` (consola tty1) y `debug` (consola serie). Escribe el MBR de syslinux.
- Copia los EPUB/PDF incluidos (y el índice/portadas precomputados) a `/data/books` y `/data/state`, marca `.firstboot` para que la app muestre el alta de WiFi o sincronice si ya hay red guardada, preserva WiFi/ajustes del live y reinicia.

El sistema instalado arranca con `live_media=hdd`; el initramfs encuentra el SquashFS en `/dev/sda1` y `/data` en `/dev/sda2`.

### SSH de diagnóstico y WiFi local en la ISO común

Hay una sola ISO común (`make iso`), sin variante debug:

- Incluye `openssh-server` sólo con autenticación por clave pública (`PermitRootLogin prohibit-password`, sin password, `PerSourcePenalties no`). La clave pública de la máquina de build se copia desde `~/.ssh/id_ed25519.pub` a `out/authorized_keys` y termina en `/root/.ssh/authorized_keys`.
- El servicio `notbook-net` arranca `sshd` (puerto 22) en el puerto 22 y levanta Ethernet por DHCP si hay interfaz. Si no hay red (por ejemplo arranque en batería con WiFi apagada) `sshd` queda escuchando y responde apenas se prenda la WiFi desde el botón o `W`.
- Si existe el archivo local `localwifi` (línea 1 SSID, línea 2 contraseña), se incluye sólo dentro de la ISO como `/etc/notbook/localwifi.tsv` (modo 600); `notbook-data-mount` lo antepone a `/run/notbook/wifi.tsv` al arrancar. `localwifi` está en `.gitignore` y nunca debe commitearse ni mostrarse en logs.
- La app se identifica como `notbook 0.4`.

## Sistema en ejecución

### OpenRC e inittab

`scripts/build-iso.sh` registra los servicios:

- `sysinit`: `devfs`, `dmesg`, `udev`, `notbook-splash` (depende de `devfs` y va antes de `udev-trigger`) y `udev-trigger`.
- `boot`: `modules`, `sysctl`, `hostname`, `notbook-powertune`, `bootmisc`, `seedrng`, `localmount`.
- `default`: `notbook-data`, `notbook-evmon`, `notbook-net`, `notbook-wifiled` y `notbook-web`.
- `shutdown`: `mount-ro`, `killprocs`, `savecache`.

No se usa `udev-settle`. El splash lo controla `overlay/usr/local/bin/notbook-splash-ctl` (servicio `notbook-splash`, en segundo plano): adelanta `modprobe -q i915` en `sysinit` (~5 s) para que `/dev/dri/card0` aparezca antes que con `udev-trigger` (~10 s en la HP Mini), espera el nodo hasta 30 s, reemplaza al `plymouthd` del plugin OpenRC y mantiene un watchdog que lo relanza si otro runlevel lo cierra. El plugin OpenRC (`plymouth-openrc-plugin`) sigue presente; el ctl mata su daemon y usa su propio PID file `--mode=boot --graphical-boot`. `notbook-start` espera `/dev/dri/card0` (hasta 5 s) y `/run/notbook-ready` (hasta 60 s) **sin cerrar el splash**; relanza el lector si sale y, si la app muere antes de `/run/notbook-display-ready`, vuelve a arrancar Plymouth. La app detiene Plymouth recién antes de `init_sdl`; el ctl pide `quit --retain-splash` y libera el DRM por `SIGKILL` en ~0,2 s si no responde. La app pre-carga `libLLVM` y `libgallium` (lectura secuencial al page cache) con el splash aún visible: la primera inicialización de Mesa/EGL fría tardaba ~4,4 s y provocaba un hueco negro; con la precarga `SDL_Init`+ventana+renderer tarda ~0,7 s en total. `/run/notbook-display-ready` se crea recién cuando el primer frame de contenido real (biblioteca o lector con página resuelta) se presenta; el primer `present` KMSDRM se hace doble. El arranque con `notbook.install=1` sí detiene el splash antes de `notbook-install`.

`overlay/etc/inittab` lanza en `tty1` `/usr/local/bin/notbook-start` con respawn y una consola serie root sin login en `ttyS0` para diagnóstico. `notbook-start` configura `SDL_VIDEODRIVER=kmsdrm`, `SDL_VIDEO_KMSDRM_DEVICE=/dev/dri/card0` y redirige todo a `/var/log/notbook.log` (nunca a la consola serie, donde un pipe lleno podría bloquear la UI).

### Lector (`src/main.c`)

La app ocupa pantalla completa con lienzo lógico 1024×600 y `SDL_RenderSetLogicalSize`; SDL escala al modo real del panel. En la HP Mini el driver `i915` reportó un modo LVDS 1024×576, que SDL escala. El renderer se fuerza a `opengles2` porque KMSDRM sólo presenta a través de EGL/GLES (el renderer software no llega a pantalla y el renderer OpenGL de escritorio queda negro con Mesa/GBM).

#### Modos y biblioteca

- **Biblioteca:** indexa `.epub` y `.pdf` (sin distinguir mayúsculas) en `/data/books`: grilla 4×2 de portadas 100×150, búsqueda por título/autor insensible a acentos (plegado UTF-8), orden por lectura reciente y luego alfabético. Metadatos de EPUB por OPF (`bookmeta.c`) y de PDF por MuPDF; si faltan, se derivan del nombre. Las portadas de PDF encajan la página 1 en 100×150 sobre blanco. Los libros detectados en caliente (sync/USB/recarga) se muestran primero (en orden alfabético) durante esa sesión y pasan al grupo de leídos al abrirlos; al iniciar la app no se marca ninguno como nuevo: primero los abiertos/leyendo y al final los nunca abiertos por orden alfabético. La barra lateral muestra estado de energía/WiFi, versión y build id, y atajos.
- **Lector:** MuPDF maqueta el EPUB con CSS propio que fuerza Merriweather, color de texto y de fondo con `!important` y `line-height` configurable. El área de lectura es de 700×528 px a 1024×600. Ajustes persistidos: tema (0 Sepia por defecto, 1 Claro, 2 Noche, 3 Ámbar), tamaño de fuente 10–28 (18 por defecto), interlineado 120–200 (175 por defecto) y visibilidad del reloj (`clock`, 0 oculta por defecto; compatible con `settings.json` sin esa clave).
- **PDF:** layout fijo del archivo, sin CSS, `fz_layout_document` ni acelerador de layout. Cada página se rasteriza encajada en 700×528 preservando relación de aspecto y centrada sobre fondo blanco; el tema tiñe fondo/marco y barra lateral (cambiar tema no reabre el PDF). `Z` cicla zoom 100% / 125% / 150% / 200% (rasteriza a mayor resolución y conserva el centro visible); por encima de 100%, `↑`/`↓` hacen scroll vertical de la página y `←`/`→` (junto con `Espacio`, `PageUp`/`PageDown`, `Enter`) cambian de página reiniciando el scroll. Con zoom no se pre-renderiza la página vecina. `,` `.` y `L` no modifican el PDF (avisan “PDF: tamaño fijo”). `G` va a página, `C` usa el outline de MuPDF si existe; el progreso guarda la página (independiente de fuente/interlineado/tema).
  - **JPX reducido (`src/pdfjpx.c`):** MuPDF 1.28.7 decodifica `/JPXDecode` con `opj_decode` a resolución completa e ignora `l2factor`. Un `fz_device` envoltorio intercepta `fill_image` y decodifica la JPX con OpenJPEG usando `cp_reduce` según el tamaño real en píxeles del destino (p. ej. 1/4 para una página 1740×2001 mostrada en 408×528); si la imagen es CMYK/SYCC/submuestreada, colores indexados, distinta profundidad/ventana o no cumple los supuestos, devuelve `NULL` y MuPDF la dibuja por el camino normal. Las máscaras JPX se decodifican igual; las no-JPX (JBIG2) piden a MuPDF el `l2factor` equivalente y se escalan al raster principal (el pixmap de máscara de MuPDF puede venir sin colorspace, con `n=1`; si trae colorspace debe ser gris). Todo recurso OpenJPEG se libera también ante excepciones MuPDF. Hay una caché LRU de 4 imágenes reducidas por `fz_context` (App y proceso auxiliar), con tope de memoria acotado.
  - **Apertura, navegación y zoom asíncronos:** `open_book()`, `reader_goto/next/prev` y `pdf_cycle_zoom()` no renderizan en el hilo de UI: piden la página/zoom al proceso auxiliar persistente (`notbook --pdf-prefetch`, `fork+exec`, contexto MuPDF propio de 32 MB, `memfd` de hasta 6 MB para zoom 200% + 100 KB de outline, pipes de comandos/resultado y `SIGKILL` para cancelar). Mientras hay un pedido pendiente se mantiene la página/raster anterior con un cartel liviano “Cargando página N…” (o el raster viejo escalado en transición de zoom) y la entrada sigue respondiendo; pedidos sucesivos reemplazan al anterior sin encolar renders obsoletos. Si la página pedida ya estaba siendo prefetcheada, el pedido explícito se promueve en vez de duplicarla. El zoom mantiene una caché acotada de texturas de la página actual (4 slots: 100/125/150/200) y las transiciones muestran el raster anterior escalado hasta recibir el nuevo. Al volver a la biblioteca, abrir otro libro, suspender, apagar o salir se mata al auxiliar y se descarta el pendiente.
  - **Outline PDF:** se cachea con firma fija `pdf-v1` (independiente de fuente/interlineado). En la primera apertura sin caché lo carga el proceso auxiliar (`outline\n` por el pipe) y el resultado se aplica en el loop principal; `C` lo pide síncrono si hace falta. El temporizador de respaldo (~250 ms en reposo) queda sólo para snapshots/entornos sin fds de entrada.
- **Reloj y huso:** la tecla `H` (biblioteca fuera de búsqueda y lector) muestra u oculta fecha (`dd/mm/aaaa`) y hora local (`HH:MM`) debajo de `Apagar` en la barra lateral, centrado entre `Apagar` y la versión; el estado se persiste en `settings.json` y la caché de sidebar compara visibilidad/fecha/hora. La hora usa el huso argentino UTC-3 sin `tzdata`: la app fija `TZ=ART3` con `setenv`/`tzset`, `/etc/TZ` también contiene `ART3` (en POSIX `ART3` equivale a UTC-3). Cuando el reloj está visible el `poll()` despierta al próximo minuto; oculto no agrega wakeups.
- **Sin notas:** el lector de notas se eliminó en `9390b22`; no hay UI, atajos ni `/data/notes`.

#### Bucle de eventos y ahorro de CPU

En KMSDRM, `SDL_WaitEventTimeout` de SDL2 no es bloqueante y cae en un bucle de espera de 1 ms (miles de wakeups por segundo). `src/main.c` mantiene `poll()` bloqueante sobre descriptores de `/dev/input/event*` que tengan teclas más `/dev/rfkill`, uevent de `power_supply`, netlink de enlaces/IP, inotify de `/data/books` y `/run/notbook` (sello USB) y el pipe del auxiliar PDF; timeout de 30 s para batería/red, 120 s para flush con AC y deadlines únicos de atenuación/apagado de pantalla. Ya no hay sondeo de USB/`/data/books` cada 5 s. Si un dispositivo de entrada desaparece (`POLLHUP/POLLERR`, p. ej. teclado USB o `uinput` destruido) el fd se cierra y se quita de la lista para no girar el loop al 100%. Las señales se instalan sin `SA_RESTART` para cortar `poll()` de inmediato. En reposo la app queda en ~0 jiffies de CPU.

Sólo se redibuja cuando hay cambios (`need_redraw`), con temporizadores para OSD, batería, atenuación/apagado de pantalla, importación USB y flush.

- **Pantalla inactiva:** tras 60 s sin teclas se atenúa al 35% del brillo configurado (mín. 5%) y tras 300 s se apaga la retroiluminación (`/sys/class/backlight/*/bl_power = 4`). Cualquier tecla despierta la pantalla y se consume sin ejecutar su acción (ni generar texto). La reanudación de tapa envía `SIGUSR1` a la app para restaurar brillo; `notbook-power` reanuda WiFi y pantalla. **Brillo inicial:** si no existe `/run/notbook/brightness` (usuario nunca lo ajustó), el default al arrancar es 15% enchufado y 5% en batería, sin persistirlo; una vez que el usuario lo ajusta se guarda `/run/notbook/brightness` y ese valor no se vuelve a tocar.
- **Suspensión por inactividad en biblioteca:** si el modo es biblioteca, no hay modal abierto, está en batería (`ac_state=0`) y pasaron 300 s sin teclas, llama a `suspend_now("Inactividad en biblioteca")` (flush, aviso "Suspender" y `mem`); al reanudar despierta pantalla y WiFi. En lector no suspende por inactividad.
- **Apagado más profundo:** `dpms` del conector LVDS es `0444` (no escribible) y `fb0/blank` no apaga el CRTC de KMSDRM; apagar el panel/CRTC requeriría manejar el master DRM de SDL o cerrar/recrear SDL (pérdida de texturas y despertar lento), por lo que se mantiene `bl_power=4` + suspensión a los 5 min en biblioteca.
- **CPU y audio:** `notbook-powertune` (servicio `boot`) cambia el gobernador `schedutil` a `ondemand` en ambos CPUs; en hardware bajó la residencia ociosa a 1.6 GHz de ~57% a ~0.2% (99% en 800 MHz) sin cambiar la latencia de teclas. `notbook-power.conf` no carga `snd_hda_intel`/`snd_hda_codec_idt` (el producto no usa audio), eliminando el códec/controlador HDA activo y su IRQ.

#### Motor EPUB, cachés y memoria

- **Contexto MuPDF:** store acotado a 128 MB y como máximo 2 documentos abiertos en una LRU que conserva también el outline resuelto.
- **Acelerador MuPDF:** `fz_open_accelerated_document`/`fz_save_accelerator` guarda el conteo de páginas por capítulo y el CRC32 del CSS. Se comparte un único archivo por `font_size`, `line_height` y `LAYOUT_VERSION` (`cache/<id>.<fs>-<lh>-v<ver>.accel`, sin tema): al abrirlo se ajusta en memoria el CRC32 del CSS al tema actual, ya que el tema sólo cambia colores y no modifica el layout. También se aceptan cachés viejas con sufijo `-t0-`. Si el acelerador es válido, abrir el libro o cambiar de tema no vuelve a maquetar todos los capítulos. La búsqueda de cachés prefiere `/run/notbook/cache`, luego `/usr/share/notbook/cache` (SquashFS, libros incluidos) y por último `/data/state/cache` para no leer el HDD de datos cuando existe caché de build.
- **Outline:** se cachea a disco (`*.outline`) con la firma de layout y se carga sin recorrer el documento.
- **Layout:** la firma incluye `font_size`, `line_height` y `LAYOUT_VERSION`; cambiar tamaño/interlineado o `LAYOUT_VERSION` invalida las cachés derivadas. `seed` precomputa acelerador y outline para los ajustes por defecto.
- **Texturas de página:** se renderiza con MuPDF a BGRA de 4 bytes y se sube como textura `ARGB8888` (coincide en x86). Se mantienen página actual, vecina siguiente, anterior y una textura de repuesto reutilizable; el prefetch de la página vecina se difiere ~250 ms si cruza de capítulo. La barra lateral se cachea en un render target si el renderer lo soporta.
- **Trabajo PDF asíncrono:** en modo lector con fds de entrada (`poll()`), `pdf_worker_request_page()` / `pdf_worker_request_outline()` envían comandos al proceso auxiliar y `pdf_worker_poll()` sube el pixmap desde el `memfd` o aplica el outline; `pdf_commit_pending()` instala la textura y guarda el progreso sólo cuando la página pedida queda realmente visible. Si el auxiliar muere, devuelve un encabezado inválido o no coincide página/zoom, se descarta el proceso y se reintenta con render síncrono de respaldo (o se mantiene la página anterior y se avisa); un fallo de outline cae a `load_outline()`. El hijo instala `PR_SET_PDEATHSIG(SIGKILL)` y el padre ignora `SIGPIPE` / escribe comandos con `pdf_write_cmd()`. `input_wait()` incluye el pipe de finalización del auxiliar (y se llama a `pdf_worker_poll()` antes de procesar teclas para reutilizar un prefetch que terminó junto con la tecla) y `reap_children()` reconoce su PID. Sin fds de entrada (snapshots/fallback) se usan los caminos síncronos. `seed.c` genera el outline PDF con la misma firma `pdf-v1`.
- **Cachés de texto:** hasta 512 entradas para ancho de texto y texturas de texto, con reset al superar ~420 entradas.
- **Precarga:** tras el primer frame se cargan las portadas embebidas en SquashFS y se pre-renderizan títulos/autores de la biblioteca.
- **Lectura secuencial:** `posix_fadvise(WILLNEED)` sobre el EPUB (tope 64 MB), diferido a después del primer frame para no competir con el layout inicial.

#### Orden de búsqueda de cachés y datos

Las cachés derivadas se buscan en `/run/notbook/cache`, `/usr/share/notbook/cache` (SquashFS) y `/data/state/cache`. Las portadas se buscan en `/run/notbook/covers`, `/usr/share/notbook/covers` y `/data/state/covers`. Una portada cacheada o renderizada que sea casi blanca/uniforme (página 0 vacía) se descarta; la app genera un placeholder BMP 100×150 con fondo blanco y la inicial del título en mayúscula (paleta fija de 6 colores rotada por letra), lo guarda en `/run/notbook/covers/<id>.bmp` y lo marca dirty para volcarlo a `/data/state/covers`; `seed` tampoco guarda portadas en blanco.

El índice (`index.tsv`) y las portadas pueden venir precomputados por `seed` en `/usr/share/notbook` (SquashFS). Si un libro de `/data/books` coincide en tamaño y mtime con su copia en `/mnt/live/ro/data/books`, la app lo lee directamente desde SquashFS (`src`); además acepta que el sha256 cacheado coincida con el id del índice de build `/usr/share/notbook/index.tsv` aunque el mtime difiera (caso típico del sistema instalado), y el log de inicio informa `biblioteca: N libros (M desde squashfs)`.

#### Persistencia y volcado atómico

El estado en ejecución vive en `/run/notbook` (tmpfs): `settings.json`, `brightness`, `last`, `wifi.tsv`, `sync_url`, `index.tsv`, `progress/<id>.json`, `covers/`, `cache/` y marcas en `.dirty/`.

- Toda escritura usa archivo temporal + `rename` atómico.
- Después de escribir un archivo en `/run/notbook`, se crea una marca atómica en `/run/notbook/.dirty/` (también con temporal oculto + `rename`; los nombres con `/` se codifican como `^`).
- `notbook-flush` toma un `flock`, mueve las marcas a un directorio de proceso, copia sólo esos archivos a `/data/state` usando temporal `.nbtmp` + `mv` atómico y termina con `sync -f /data/state`. Si un archivo falla, devuelve la marca. Si no hay marcas, no toca `/data` ni despierta el HDD.
- `notbook-data-mount` restaura al arrancar sólo archivos chicos de `/data/state` y `progress/*.json`, ignite cualquier `*.nbtmp`, y deja `covers/` y `cache/` para lectura bajo demanda.
- El brillo elegido por el usuario (teclas `[`/`]`/`-`/`+` de la app o `notbook-brightness` desde `notbook-evmon`) se guarda en `/run/notbook/brightness` y sólo se marca dirty si el nivel cambió; la app programa el volcado periódico con AC también cuando detecta una marca de `notbook-brightness`. Al arrancar se aplica el nivel restaurado en sysfs sin reescribir el archivo ni crear marcas (no despierta el HDD si no hubo cambios).
- La app vuelca cada 120 s si hay AC y cambios pendientes, y en suspensión, apagado, sincronización y salida. Los eventos de tapa, batería baja y apagado también pasan por `notbook-flush`.

### Energía y HDD mecánico

- `notbook-evmon` duerme en `poll()` sobre los evdev relevantes más un `inotify` de `/dev/input` (cero polling en reposo). Traduce tapa (`SW_LID`) a `notbook-power lid`, botón de encendido a `notbook-power poweroff`, y teclas de brillo a `notbook-brightness -10/+10`.
- `notbook-power lid|suspend` intenta `notbook-flush`; si falla hace `sync`, y escribe `mem` en `/sys/power/state` (`mem_sleep` es `deep`). Al reanudar ejecuta `notbook-wifi resume` y envía `SIGUSR1` a la app para despertar pantalla y refrescar estado; `poweroff` hace flush y apaga.
- La app consulta batería/AC cada 30 s. Con batería descargándose al ≤10 % suspende mostrando aviso y volcando estado. El modal de apagado (`Q`) permite `Enter`/`Y` apagar, `S` suspender, `Esc`/`N` cancelar.
- `notbook-disk` se ejecuta en segundo plano desde la app según alimentación:
  - Enchufado (`on`): `hdparm -B 254 -S 0 -W 1` (disco siempre activo, APM máximo).
  - Batería (`off`): `hdparm -B 127 -S 12` (spindown a los 60 s, sin el nivel APM 1 demasiado agresivo).
  - Despertar (`wake`): lectura aleatoria `O_DIRECT` de 4 KB (`dd iflag=direct`) sobre el disco completo, no sobre una partición cacheada ni con `hdparm --read-sector` (que podía servirse del caché interno del HDD). Validado en hardware: `standby → active/idle` sin escrituras.
- `/etc/sysctl.conf` reduce writeback (`vm.dirty_writeback_centisecs=6000`, `vm.dirty_expire_centisecs=6000`) y baja `vm.swappiness=10`. `/data` se monta con `noatime,commit=60,init_itable=0`.
- `notbook-powertune` aplica `ondemand` en ambos CPUs al arrancar; `notbook-power.conf` no carga el audio HDA (producto sin audio). La app vigila `/data/books` y `/run/notbook` con inotify y estado de red por netlink, sin sondeo cada 5 s.

### WiFi, red, sincronización y USB

- **WiFi (`b43`/BCM4312):** firmware incluido en `firmware/b43`; `b43` se carga al arrancar (sin blacklist). `notbook-wifi` y `notbook-sync` se serializan con `/run/notbook-wifi.lock` (timeout acotado) y usan `wifi_keep`/`wifi_wanted`. Los daemonizados (`wpa_supplicant`, `udhcpc`, `smbd`) cierran el fd 8 del lock. `udhcpc` corre persistente (`udhcpc -f -p /run/notbook/udhcpc.pid`) y renueva el lease, en lugar de `-n -q` de un solo uso. `rsyncd` fue eliminado del netbook (no hay script, config ni proceso); SMB sigue disponible.
- **Siempre encendida:** la WiFi permanece habilitada en batería y al desenchufar; no se apaga como ahorro de energía. Al arrancar (AC o batería) la app conecta las redes guardadas tras el primer frame; con `NOTBOOK_WIFI_PERSIST=1` si el AP no está disponible deja `wpa_supplicant`+`udhcpc` reintentando, muestra “WiFi sin conexión; reintentando…” sin abrir modal y abre `W` sólo si no hay redes guardadas. `notbook-sync` reutiliza la conexión existente y no apaga la WiFi al terminar en batería. El apagado explícito (`W → Apagar WiFi` o botón físico) sigue siendo soft-off: mata `wpa_supplicant`/`udhcpc`, limpia IP, deja `wlan0` arriba sin asociar y marca `/run/notbook/wifi_off`.
- **LED WiFi (`notbook-wifiled`):** demonio C independiente del lector, event-driven con netlink route (`RTMGRP_LINK|RTMGRP_IPV4_IFADDR`), `/dev/rfkill`, uevent e inotify sobre `/run/notbook` y `/sys/class/leds|net|rfkill`; toma siempre `trigger=none` para que otros triggers no lo pisen. Hardware real verificado: único LED `b43-phy0::radio` bicolor (manual HP: azul = radio encendida, ámbar = wireless apagado; sin estado oscuro independiente ni trigger de parpadeo). Mapeo implementado:
  - conectada (asociada + IPv4): azul fijo `brightness=255` (se preserva el estado “encendida” existente; ver limitación de hardware en PERFORMANCE.md);
  - conectando/reconectando/DHCP: parpadeo rápido alternando 255/0 cada 300 ms durante 8 s de gracia;
  - encendida sin conexión: parpadeo lento cada 900 ms;
  - apagada/deshabilitada o sin radio: ámbar fijo `brightness=0`.
  En estados fijos queda en `poll()` indefinido (cero wakeups); estado visible en `/run/notbook/wifiled.state`. `iw dev wlan0 set power_save on` no está soportado por `b43` (`-95 Not supported`); no se activa PSM.
- **Botón físico:** el slide apaga WLAD (GPIO `0x4b8` bit 6) y el EC deja `0x83 = 0x61` (`BUST=0`, `WLAN/BLUE=0`). La app escucha `/dev/rfkill`; al detectar el apagado re-habilita `EC 0x83 | 0x0C` y `WLAD` manteniendo `BUST=0`, espera `hard=0` y hace soft-off ámbar. Mientras `wifi_physical_off` sondea `EC 0x83 bit 4 (BUST)` cada 500 ms; al pasar a 1 reconecta y muestra **Buscando redes…**.
- **Suspensión/reanudación:** la WiFi no se desconecta antes de suspender. Al volver, `notbook-wifi resume` re-habilita la interfaz, reinicia `wpa_supplicant`/`udhcpc` sólo si faltan y notifica al LED; la app despierta pantalla/estado con `SIGUSR1` (probado con `rtcwake`, `suspend_stats success:1`).
- **Selector WiFi (`W`):** si la WiFi estaba apagada, primero intenta conectar automáticamente las redes guardadas (`NOTBOOK_WIFI_PERSIST=1`), y además escanea y abre la lista para poder **Desconectar WiFi**, conectarse a otra red, borrar guardadas o **Apagar WiFi**; después del auto-connect exitoso dispara NTP. `notbook-wifi scan` prende la radio y lista hasta 8 SSID por señal, mostrando el estado actual (`Conectado a «SSID» · IP`, encendido sin conexión o apagado). Al elegir una red se pide contraseña visible con cursor (vacío = red abierta; si ya estaba guardada se precarga); Enter guarda hasta 16 redes en `/run/notbook/wifi.tsv` (`SSID<TAB>PSK`) y conecta específicamente a esa red (`NOTBOOK_WIFI_SSID`) con `wpa_supplicant` + `udhcpc`, escribiendo el SSID activo en `/run/notbook/wifi-current`. `R` vuelve a escanear. El mismo modal permite **Desconectar WiFi** (corta asociación/IP y servicios pero deja la radio disponible para escanear o elegir otra red), **Borrar red guardada** (lista con scroll, Enter/Supr borra) y **Apagar WiFi** (explícito; limpia marcas y bloquea radio).
- **Sincronización de hora (NTP/RTC):** cada vez que arranca o se conecta la WiFi (con AC o batería, al obtener IP, desde `W`, botón físico o al conectar) la app lanza en segundo plano `/usr/local/bin/notbook-timesync` con stdio y fds cerrados. El script usa `flock` propio (`/run/notbook-timesync.lock`, distinto del lock de WiFi), throttle de 120 s entre intentos sin escribir en `/data`, y `timeout 12 ntpd -n -q` de BusyBox contra pares NTP; al tener éxito graba también el RTC con `hwclock -u -w` para que el próximo arranque no vuelva a una hora vieja. Registra en `/var/log/notbook-timesync.log`; si falla no afecta UI/red y se reintenta en la próxima conexión. La app dispara `timesync_try` también al obtener IP por netlink, no sólo con AC.
- **Sincronización (`S`):** `notbook-sync` lee la URL de `/run/notbook/sync_url` o de `/etc/notbook/sync.conf` (por defecto `rsync://10.0.2.2:8730/ebooks/`), reutiliza la WiFi conectada o conecta usando redes guardadas y/o `WIFI_SSID`/`WIFI_PSK` de `sync.conf`, y si no hay WiFi usa Ethernet por DHCP. Despierta el disco y ejecuta `rsync` hacia `/data/books`; mantiene la WiFi encendida y los servicios de red al terminar también en batería. Al cerrar el modal la app reindexa la biblioteca.
- **Compartir en red:** `notbook-smbd` (Samba, recurso `[books]` en `/data/books`, usuario `notbook`, SMB2, puerto 445) se levanta cuando hay red activa; `rsyncd` ya no existe en el netbook.
- **Servidor web (`notbook-web`, `src/webd.c`):** HTTP en puerto 80 (red local, sin autenticación, un cliente a la vez). `GET /` lista libros `.epub`/`.pdf` y muestra formulario de subida múltiple, renombrar y borrar (con confirmación) y descarga (`GET /download?name=`). `POST /upload` procesa `multipart/form-data` en streaming a `/data/books/.notbook-web-<pid>-<n>.nbtmp`, hace `fsync` + `rename` atómico y `fsync` del directorio; rechaza rutas (`../`), nombres inválidos, extensiones no soportadas y destinos existentes. `POST /rename` y `POST /delete` validan nombres y sólo operan sobre archivos regulares; los cambios disparan el inotify de la app y reindexan la biblioteca. Verificado en HP Mini (subida 8,58 MB en 22,7 s = ~0,38 MB/s; descarga 8,58 MB en 18,2 s = ~0,47 MB/s; b43 es el cuello de botella).`
- **Importación USB:** una regla udev (`99-notbook-usb.rules`) y un sello `/run/notbook/usb-imported` vigilado por inotify en la app llaman a `notbook-import-usb`. El script busca particiones removibles montables en ro, copia EPUB y PDF nuevos (hasta profundidad 4) y también los libros de un pendrive live de notbook (montando su SquashFS), sincroniza `/data/books` y deja `/run/notbook/usb-imported`; la app detecta el sello y recarga la biblioteca. Sin dispositivos removibles sale sin tocar `/data` ni despertar el HDD.

## Build, empaquetado y versionado

Todo el build principal corre en Docker `linux/386` (imagen `notbook-build-x86` desde `Dockerfile`), con `Makefile`:

- `make iso`: construye `out/notbook-x86-YYYYMMDD.iso` (symlink `out/notbook-x86.iso`), con SSH de diagnóstico y `localwifi` local si existe.
- `make data`: genera `out/data.img` ext4 con label `notbook-data` y los EPUB/PDF de `books/` (hoy 23 EPUB; `DATA_SIZE=1G` por defecto).
- `make all`: `iso` + `data`.
- `make preview`: compila la app en `Dockerfile.dev` y genera capturas con SDL dummy/software en `out/preview/out/*.png` sin armar ISO ni QEMU.
- `make run` / `make run-headless`: QEMU Atom N270, 2 GB RAM, VGA 1024×600, disco `data.img`, e1000. Con `SHOT`/`SHOT_AFTER` toma un `screendump` headless.
- `make shell` / `make clean`.

`scripts/build-iso.sh`:

1. Instala los paquetes de `packages/rootfs.txt`, copia `overlay/` y configura `sshd` (clave pública de `out/authorized_keys`) y `localwifi.tsv` si existe.
2. Copia libros a `/data/books` y firmware `b43` a `/lib/firmware`.
3. Compila `notbook`, `evmon` y `seed` con `cc -O2` contra MuPDF/SDL2/SDL2_ttf/OpenJPEG (`libopenjp2`, cabeceras `openjpeg-dev` en build/dev; el runtime ya viene por `mupdf-libs`); define `NOTBOOK_BUILD_ID="$(date -u +%y%m%d-%H%M)"`.
4. Ejecuta `seed` o reutiliza la caché de build `/cache/seed` (clave por versión de layout, nombres/tamaños/mtimes de libros, hash de `seed.c` y fuentes): índice, portadas y caché de layout/outline.
5. Genera el initramfs con `mkinitfs` usando `initramfs/init` y el set de features `base ata scsi usb cdrom ext4 squashfs overlay nvme mmc virtio live`.
6. Limpia el rootfs y arma `rootfs.squashfs` con zstd nivel 12 y bloques de 256 KB.
7. Arma la ISO híbrida con syslinux e `xorriso`.

El identificador de build UTC (`YYMMDD-HHMM`) se muestra en la barra lateral y en `/var/log/notbook.log` junto a la versión (`notbook 0.4`), para distinguir exactamente qué ISO está corriendo.

## Seguridad y alcance actual

- La contraseña de root de producción está bloqueada (`passwd -l root`). La ISO de producción no incluye SSH; la ISO debug sí agrega SSH por clave pública y WiFi local, por lo que no debe distribuirse como producción.
- `ttyS0` tiene una shell root de diagnóstico en `inittab`; requiere acceso físico/serie o QEMU. Si se quiere cerrar esa vía en una imagen de producción, debe comentarse esa línea.
- El proyecto se distribuye bajo licencia MIT ([LICENSE](LICENSE)).
- Fuera de alcance por ahora: RSS offline, compartir artículos, notas (removidas) y una suite automática de tests de hardware. El backlog está en [IDEAS.md](IDEAS.md) y las validaciones reales/pendientes en [PERFORMANCE.md](PERFORMANCE.md).

## Atajos de teclado

| Contexto | Teclas | Acción |
|---|---|---|
| Biblioteca | `←` `→` `↑` `↓` | Mover selección (grilla 4×2) |
| Biblioteca | `PageUp` `PageDown` | Mover selección ±8 |
| Biblioteca | `Home` `End` | Primera / última |
| Biblioteca | `Enter` | Abrir libro seleccionado |
| Biblioteca | `B` | Iniciar búsqueda por título/autor |
| Biblioteca | `Esc` | Limpiar búsqueda activa |
| Biblioteca | `S` | Sincronizar biblioteca |
| Biblioteca | `W` | Selector WiFi / escaneo |
| Biblioteca | `R` | Recargar biblioteca |
| Biblioteca | `T` | Cambiar tema |
| Biblioteca | `A` | Editar URL del servidor rsync |
| Biblioteca | `[` `-` / `]` `=` `+` | Bajar / subir brillo 10 % |
| Biblioteca | `H` | Mostrar/ocultar fecha y hora |
| Biblioteca | `Q` | Confirmar apagado |
| Búsqueda activa | texto, `Backspace` | Escribir / borrar consulta |
| Búsqueda activa | `Enter` | Abrir resultado seleccionado |
| Búsqueda activa | flechas, `PageUp` `PageDown`, `Home` `End` | Navegar resultados |
| Búsqueda activa | `Esc` | Salir y limpiar búsqueda |
| Lector | `→` `↓` `Espacio` `PageDown` `Enter` | Página siguiente |
| Lector | `←` `↑` `Backspace` `PageUp` | Página anterior |
| Lector PDF | `Z` | Ciclar zoom 100% / 125% / 150% / 200% |
| Lector PDF (zoom > 100%) | `↑` / `↓` | Scroll vertical de la página |
| Lector | `Esc` | Volver a la biblioteca |
| Lector | `,` / `.` | Achicar / agrandar fuente |
| Lector | `L` | Ciclar interlineado |
| Lector | `T` | Cambiar tema |
| Lector | `G` | Ir a página |
| Lector | `C` | Lista de capítulos |
| Lector | `W` | Selector WiFi / escaneo |
| Lector | `[` / `]` | Bajar / subir brillo 10 % |
| Lector | `H` | Mostrar/ocultar fecha y hora |
| Lector | `Q` | Confirmar apagado |
| Lista WiFi | `↑` `↓`, `Enter`, `R`, `Esc` | Elegir red u opción, aceptar, buscar de nuevo, cerrar |
| Contraseña WiFi | texto visible, `Backspace`, `Enter`, `Esc` | Escribir, borrar, guardar y conectar, volver a la lista |
| Redes guardadas | `↑` `↓` `PageUp` `PageDown`, `Enter` `Supr`, `Esc` | Elegir, borrar red, volver |
| Capítulos | `↑` `↓` `PageUp` `PageDown`, `Enter`, `Esc` | Elegir, ir al capítulo, cerrar |
| Ir a página | dígitos (máx. 6), `Backspace`, `Enter`, `Esc` | Escribir, borrar, ir, cancelar |
| URL de sync | texto, `Backspace`, `Enter`, `Esc` | Escribir, borrar, guardar, cancelar |
| Aviso | `Enter` `Esc` `Espacio` | Cerrar |
| Confirmar apagado | `Enter` `Y` / `R` / `S` / `Esc` `N` | Apagar / reiniciar / suspender / cancelar |

## Documentación relacionada

- [README.md](README.md): presentación, requisitos, build y uso rápido.
- [PERFORMANCE.md](PERFORMANCE.md): auditoría de rendimiento, decisiones de HDD y resultados de validación en hardware real.
- [REPORT_EN.md](REPORT_EN.md): informe equivalente en inglés.
- [AGENTS.md](AGENTS.md): reglas y contexto para agentes que trabajen en el repositorio.
- [IDEAS.md](IDEAS.md): backlog.
