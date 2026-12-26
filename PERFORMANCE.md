# notbook — auditoría y optimización de rendimiento

Objetivo: que notbook se sienta inmediato en la HP Mini 110-1000 (Atom N270
1.6 GHz, 2 GB RAM, HDD mecánico, Intel 945GM, 1024×600, Alpine `linux/386`),
minimizando CPU, memoria y sobre todo I/O aleatorio del HDD.

## Metodología y límites

No hubo acceso a la HP Mini real durante esta auditoría. Las mediciones de la
aplicación se hicieron en un entorno equivalente: contenedor Docker
`linux/386` (imagen `notbook-build-x86`, emulación de CPU x86 sobre host arm64),
renderer SDL `dummy` + `software`, los 23 EPUB incluidos, estado limpio en
`/run/notbook` y caché de índice/portadas del build. Los tiempos son relativos
y sirven para comparar antes/después en el mismo entorno; no son tiempos
absolutos de la netbook. Las pruebas de arranque completo, HDD real y GPU
Intel 945GM quedan listadas en "Validación pendiente en hardware real".

Herramientas usadas: cronómetros `clock_gettime(CLOCK_MONOTONIC)` dentro de un
harness que llama a las mismas funciones que `src/main.c`, `/proc/self/status`
(RSS/HWM), `strace`/inspección de código para syscalls y accesos a disco,
pruebas de shell con BusyBox de Alpine, y preview/snapshot de la UI.

Nota sobre notas: el lector de notas fue eliminado en el commit `9390b22`
("quitar notas"); el árbol actual no tiene código de notas ni autoguardado de
notas y no se reintrodujo. El README ya no menciona atajos ni rutas de notas
(la referencia histórica quedó en [ARQUITECTURA.md](ARQUITECTURA.md)).

## Cuellos de botella encontrados

1. **Apertura de EPUB: reflow completo del libro en el hilo de UI.**
   `open_book()` llamaba a `fz_count_pages()`, que en MuPDF EPUB recorre y
   maqueta todos los capítulos del spine, y luego `flatten_outline()` resolvía
   todos los links del índice (fuerza maquetar cada capítulo). En un libro de
   1.137 páginas costaba ~24,7 s en el entorno de prueba; un libro de 538
   páginas ~5,7 s. Ocurría en cada apertura, cambio de libro y vuelta desde la
   biblioteca.
2. **`fz_lookup_bookmark()` en cada apertura** volvía a maquetar capítulos
   hasta encontrar el bookmark, aunque el layout no hubiera cambiado.
   Además, `save_progress()` escribía `progress/<id>.json` y `last` con
   `fsync` en cada cambio de página (~1,5 ms de CPU/syscalls por página).
3. **Render completo de UI en cada tecla.** `fill_round_rect()` dibujaba una
   recta horizontal por cada fila (cientos de llamadas SDL por frame), la barra
   lateral se redibujaba entera aunque estuviera estática, y `text_width()`
   llamaba a `TTF_SizeUTF8()` (shaping) en cada frame para textos ya cacheados.
   Frame tibio de biblioteca: ~160 ms en el entorno de prueba.
4. **Página anterior sin caché.** Sólo se pre-renderizaba la página siguiente;
   retroceder re-renderizaba la página sincrónicamente (~43 ms) y destruía la
   página siguiente ya pre-renderizada. Además se creaba/destruía una textura
   SDL y un pixmap MuPDF (~1 MB) en cada página.
5. **Persistencia periódica bloqueante y reescritura completa.** Con AC,
   cada 30 s `flush_now()` ejecutaba sincrónicamente `notbook-flush`, que hacía
   `cp -a /run/notbook/. /data/state/` (reescribiendo también portadas e
   índice sin cambios) y `sync` global, congelando la UI y despertando el HDD.
   En `/run` se hacía `fsync` inútil (tmpfs).
6. **Arranque bloqueado por tareas opcionales y lecturas de HDD evitables.**
   `notbook-data-mount` copiaba todo `/data/state` (incluidas 23 portadas y
   `cache/`) a tmpfs antes de marcar ready, ejecutaba `notbook-import-usb`
   (que hacía `sync` siempre, aunque no hubiera pendrive) y
   `notbook-wifi-off` (espera de interfaz b43 + sleeps) de forma síncrona.
   `inittab` esperaba a `openrc default` antes de lanzar la app.
   En initramfs se recorría todo `/sys` por `modalias` y se hacía `modprobe -a`
   de todos los dispositivos (GPU, red, etc.) en cada arranque.
7. **Polling y despertadores innecesarios en reposo.** El loop principal
   hacía `stat()` de `/run/notbook/usb-imported` y de `/data/books` (partición
   ext4/HDD) en cada iteración, con timeout máximo de 1 s. `update_power_state()`
   forzaba `need_redraw=1` cada 15 s (redibujando la UI aunque nada cambiara).
   `notbook-evmon` despertaba cada 2 s y escaneaba 64 nodos `/dev/input/event*`
   cada 4 s. `notbook-disk`/`hdparm` se lanzaba con `system()` bloqueante.
8. **Caché MuPDF sin límite.** `FZ_STORE_UNLIMITED` con 2 GB de RAM podía
   acumular capítulos/imágenes sin techo.

## Cambios implementados

### Apertura de EPUB y navegación (MuPDF)

- **Acelerador nativo de EPUB de MuPDF** (`fz_open_accelerated_document` /
  `fz_save_accelerator`): persiste el conteo de páginas por capítulo junto con
  layout y checksum del CSS. Con el acelerador válido, `fz_count_pages()` es
  instantáneo y no maqueta el libro entero. Archivos
  `cache/<id>.<fs>-<lh>-v1.accel` (un único acelerador de layout compartido
  entre temas; al abrir se ajusta en memoria el CRC32 del CSS al tema actual,
  porque los colores del tema no afectan el layout). Se siguen aceptando como
  fallback nombres viejos `-t0-`.
- **Caché de outline resuelto** (`cache/<id>.<fs>-<lh>-v1.outline`): títulos,
  profundidad y página de cada capítulo/entrada, para no resolver todos los
  links con `fz_resolve_link()` en cada apertura.
- **Caché de layout generada en build** (`seed.c`): durante `make iso` se
  precomputan acelerador + outline para los 23 libros incluidos con los ajustes
  por defecto (tema Sepia, 18 px, interlineado 1.75), usando las mismas fuentes
  del rootfs y el mismo CSS que la app. Se verifica que el total de páginas,
  outline y píxeles de la página 0 coincidan exactamente con el reflow normal.
  Se guarda en `/usr/share/notbook/cache` y se invalida por hash de libros,
  `seed.c` y fuentes en `scripts/build-iso.sh`.
- **Progreso con firma de layout**: `progress/<id>.json` agrega `fs`, `lh` y
  `lv`. Si el layout actual coincide con el guardado, se restaura la página
  directamente sin `fz_lookup_bookmark()`; si el layout cambió (tamaño de
  texto/interlineado), se sigue usando el bookmark layout-independiente de
  MuPDF como antes y luego se reescribe el progreso con la nueva firma. El
  layout registrado es el del documento realmente abierto (`doc_fs`, `doc_lh`),
  no el setting nuevo, para no invalidar bookmarks al hacer re-layout.
- **Caché LRU de 2 documentos abiertos** en memoria: al volver a la biblioteca
  el documento se guarda (vistas/texturas se liberan) y al reabrir el mismo
  libro con igual tema/tamaño/interlineado se reutiliza sin reabrir el EPUB ni
  re-maquetar el capítulo actual. `fz_context` con store acotado a 128 MB.
- **Outline fallback**: si no hay caché de outline, se calcula una vez y se
  guarda en `/run/notbook/cache` (persistido por flush a `/data/state/cache`).

### Renderizado y texturas

- `fill_round_rect()` dibuja las esquinas fila por fila y el cuerpo central en
  un solo rectángulo (en vez de una llamada por fila).
- **Caché de ancho de texto** (`TTF_SizeUTF8` evitado en frames sucesivos).
- **Barra lateral cacheada en textura** (render target SDL; se regenera sólo
  si cambian modo, tema, batería, AC, WiFi o IP). Se copia como una sola
  operación por frame, con fallback a dibujo directo si el renderer no soporta
  render targets.
- **Pixmap MuPDF reutilizable** para renderizar páginas (evita malloc/free de
  ~1 MB por página) y **reutilización de texturas SDL**.
- **Vecinos pre-renderizados en ambos sentidos**: se mantienen texturas para
  página actual, anterior y siguiente (máx. 3 texturas, ~3 MB), con un slot
  spare para reciclar texturas. Avanzar y retroceder son instantáneos una vez
  renderizada la página; el prefetch se hace después de presentar el frame, en
  la dirección de lectura, sin bloquear la tecla siguiente.

### Persistencia y HDD

- `write_atomic()` ya no hace `fsync` en `/run/notbook` (tmpfs); sí lo mantiene
  fuera de tmpfs. `save_progress()` dejó de reescribir `last` en cada página
  (se escribe al abrir el libro) e incluye la firma de layout.
- **Flush periódico asíncrono** cada 120 s con AC (antes 30 s síncrono): se
  lanza `notbook-flush` en segundo plano con `fork/exec` y `/dev/null`; los
  flujos críticos (tapa, suspensión, batería baja, apagado, salida, sync)
  siguen esperando el flush completo. Se reapean hijos con `waitpid`.
- `notbook-flush` usa `flock` para serializar, `cp -au` para copiar sólo
  archivos nuevos/modificados (portadas e índice sin cambios no se reescriben)
  y `sync -f /data/state` para sincronizar sólo el sistema de archivos de
  `/data` (fallback a `sync` global).
- `/data` se monta con `noatime,commit=60,init_itable=0` (evita el hilo de
  inicialización de tablas de inodos en segundo plano sobre HDD).
- `notbook-power`: se quitó `touch /data` (escritura de metadata para
  despertar el disco) y los `sync` duplicados; el flush ya despierta/escribe
  sólo si hay cambios y sincroniza `/data`.
- `notbook-data-mount` restaura a tmpfs sólo archivos pequeños de estado y
  `progress/`; ya no copia `covers/` ni `cache/` (la app los lee directo de
  `/run/notbook`, `/data/state` o `/usr/share/notbook` según existan). Marca
  `notbook-ready` antes de tareas opcionales; importación USB y apagado WiFi
  corren en segundo plano (WiFi con `nice -n 19`, sin heredar stdio de OpenRC).
- `notbook-import-usb` sale inmediatamente si no hay dispositivos removibles,
  no carga módulos ni hace `sync` en ese caso, y sólo sincroniza/toca el sello
  si realmente importó algún EPUB.
- Portadas: búsqueda en `/run/notbook/covers`, `/usr/share/notbook/covers` y
  `/data/state/covers`; las precomputadas se leen sin copiarse a tmpfs.

### Arranque, servicios y loop de eventos

- `initramfs/init`: se eliminó el escaneo completo de `/sys` por `modalias` y
  el `modprobe -a` de todos los dispositivos; se cargan explícitamente sólo
  módulos de almacenamiento/USB/FS necesarios (ata, usb-storage, xhci/ehci/uhci,
  virtio, nvme, mmc, isofs, ext4, etc.).
- `notbook-evmon`: usa **inotify** sobre `/dev/input` y `poll()` sin timeout
  (cero polling en reposo); `SIGCHLD=SIG_IGN` para no despertar por scripts
  hijos. Fallback a escaneo cada 5 s si inotify no está disponible.
- Loop principal: `stat()` de sello USB cada 5 s; `stat(/data/books)` sólo si
  WiFi está activo (único caso en que el rsync daemon externo puede cambiar
  la biblioteca), eliminando accesos a metadata del HDD en batería.
  `update_power_state()` sólo pide redraw si cambió algún dato de la barra.
  Política de disco (`notbook-disk on/off`) se lanza asíncrona, sin `system()`.
- `notbook-start` espera ready en intervalos de 100 ms (antes 500 ms).

## Mediciones antes / después (entorno equivalente, NO hardware real)

Mismo entorno Docker `linux/386`, SDL dummy/software, 23 libros, `/run`
limpio, libro 0 del índice = *AI Engineering* (1.137 páginas). Después incluye
la caché de layout precomputada por `seed` (como en la ISO).

| Operación | Antes | Después | Mejora |
|---|---:|---:|---:|
| Inicialización SDL + fuentes | 89,8 ms | 90,2 ms | sin cambio |
| `rescan_library` (23 libros) | 10,1 ms | 8,8 ms | leve |
| Primer frame de biblioteca (frío) | 345 ms | 375 ms | ver nota |
| Frame tibio de biblioteca (prom.) | **160,1 ms** | **11,6 ms** | ~13,8× |
| Abrir EPUB con 1.137 págs. (primer abierto) | **24.704 ms** | **157 ms** | ~157× |
| Frame de lector tibio | 27,5 ms | 20,1 ms | ~1,4× |
| Pasar página adelante (con prefetch listo) | 11,6 ms (máx 13,3) | **3,2 ms (máx 4,6)** | ~3,6× |
| Pasar página atrás | **43,3 ms** | **2,5 ms** | ~17× |
| `save_progress()` por página | 1,55 ms | **0,18 ms** | ~8,6× |
| RSS al final del test (1 doc vs 2 docs cacheados) | 86,8 MB (HWM 96,9) | 55,0 MB (HWM 55,0) | menor memoria |

Notas:
- El primer frame frío de biblioteca incluye ahora leer las 8 portadas
  visibles desde `/usr/share/notbook/covers` (overlay del contenedor) en vez
  de desde tmpfs ya copiado por `notbook-data-mount`; en arranque real se
  evita copiar las 23 portadas al tmpfs antes de ready, por lo que el tiempo
  total hasta biblioteca usable baja aunque ese frame aislado mida unos ms
  más en el contenedor.
- Pruebas adicionales en el mismo entorno con *An Elegant Puzzle* (538 págs.):
  abrir pasó de ~5.688 ms (medición base inicial) a ~892 ms con caché de build
  (el capítulo 0 es más largo), y reabrir el mismo libro desde la caché LRU de
  documentos tardó **24 ms**. El cambio de libro reciente queda así casi
  instantáneo.
- `prefetch` de la página siguiente en `An Elegant Puzzle` ronda 28–81 ms y
  en *AI Engineering* ~123 ms por página en el entorno emulado; se ejecuta
  después de presentar el frame, por lo que no se suma a la latencia de tecla
  salvo que se pulse la tecla siguiente antes de que termine. En hardware real
  hay que verificar que ese costo de CPU en reposo no afecte batería (ver
  validación pendiente).
- Verificación de caché de build: para dos libros se comparó total de páginas,
  las 145/28 entradas de outline y el hash de píxeles de la página 0 entre el
  camino con acelerador/outline de build y el reflow completo sin caché:
  idénticos (`OK`).

### Arranque / HDD — mejoras verificadas por análisis de código y shell

No se midió el arranque completo en la HP Mini (ver limitaciones). Sí se
verificó sintaxis de todos los scripts con BusyBox/Alpine y el comportamiento
de `cp -au`, `sync -f` y del preview.

Cambios de mayor impacto esperado en arranque (a validar con cronómetro en
hardware real):

- initramfs sin barrido de `/sys` por modalias ni carga de módulos ajenos.
- `notbook-data-mount` no copia portadas/caché ni bloquea en importación USB /
  apagado WiFi; la biblioteca queda ready apenas monta y restaura estado chico.
- sin `sync` en cada arranque cuando no hay pendrive.
- `notbook-evmon` deja de despertar cada 2 s / escanear `/dev/input`.
- flush AC asíncrono cada 120 s con copia incremental reduce escrituras al HDD
  y elimina congelamientos de UI durante lectura.

## Decisiones específicas para HDD mecánico

- Estado vivo en tmpfs (`/run/notbook`); el HDD sólo se toca en flush/críticos.
- Sin `fsync` en tmpfs; sin escrituras periódicas en batería (sólo tapa,
  suspensión, batería baja, apagado, sync o salida).
- Flush AC cada 120 s, asíncrono, incremental (`cp -au`) y con `sync -f` acotado
  a `/data`, no `sync` global.
- Portadas/caché de layout se leen directo desde squashfs/ext4 cuando hacen
  falta (sólo las 8 visibles o el libro abierto), en vez de copiar todo el
  estado a RAM en cada boot; el resto queda en caché de página del kernel.
- `noatime` + `commit=60` + `init_itable=0` en ext4; sin `barrier=0` ni
  `data=writeback` para no sacrificar integridad.
- No se agregaron watchers ni monitoreo pesado; inotify sólo en `/dev/input`
  (evmon) y sin polling sobre `/data` cuando WiFi está apagado.
- Se mantiene la política de spindown en batería (`notbook-disk -B 1 -S 12`):
  con el nuevo patrón de acceso el disco puede quedar dormido mientras se lee.

## Validación pendiente en hardware real (HP Mini)

1. **Tiempos de arranque reales** desde BIOS hasta biblioteca usable y hasta
   primer frame, con y sin splash/plymouth; perfil de `udev-settle`,
   `openrc default` y tiempos de montaje/squashfs. Evaluar si conviene reducir
   `udev-settle` o lanzar `openrc default` con `::once`.
2. **Caché de layout en el HDD real**: medir primera apertura de un libro
   sincronizado (sin caché de build) y validar que el costo de maquetar el
   capítulo actual sea aceptable; evaluar prefetch de capítulos o layout
   incremental si molesta.
3. **GPU Intel 945GM / KMSDRM**: comparar `opengles2` (llvmpipe) contra
   renderer software si SDL/KMSDRM lo permite en la netbook; verificar que el
   render target de la barra lateral funcione en GLES2 y medir fps/CPU de
   frame. El entorno de prueba usó renderer software.
4. **I/O scheduler / readahead / cpufreq**: probar `mq-deadline` vs `bfq` (si
   el kernel lo trae), `read_ahead_kb` para lecturas de capítulos y gobernador
   `ondemand`/`powersave` en N270; no se cambió nada sin medir.
5. **Consumo/despertadores reales**: medir con `powertop`/`iostat`/`vmstat`
   (fuera de la imagen final) wakeups en reposo, spindowns y batería durante
   lectura; confirmar que el prefetch de la página siguiente no genera consumo
   excesivo en batería (podría desactivarse o hacerse condicional).
6. **Suspensión/tapa/apagado** con `notbook-flush` incremental + `flock` y
   verificar que no se pierda progreso ni se duerma el equipo antes de escribir.
7. **b43 / WiFi**: confirmar que el apagado WiFi en segundo plano no compite
   con el primer frame en la netbook y que la radio/LED quedan apagados.
8. **Instalador/HDD**: validar `init_itable=0` en particiones grandes ya
   formateadas y el tiempo de instalación; verificar que
   `/usr/share/notbook/cache` esté presente en la partición de sistema
   instalada (squashfs) y se use como fallback.

## Cómo reproducir la verificación funcional

- `make preview` / `scripts/preview.sh` sigue generando las capturas con SDL
  dummy; se actualizó para copiar también `seed/cache` a `/run/notbook/cache`.
  Las capturas de biblioteca y lector coinciden con las de referencia (salvo
  que la barra ya no muestra la tecla `N` de notas, eliminada en v0.3).
- `make iso` compila app/evmon/seed, genera índice + portadas + caché de layout
  de los 23 libros y arma initramfs/squashfs/ISO.
- Al probar en QEMU: `make run-headless` y `out/serial.log` para logs de la app
  (`/var/log/notbook.log` dentro de la VM).

---

# Iteración 2 — segunda pasada de rendimiento

Alcance: continuar sobre la iteración 1 (commit `97e338c`), sin rehacer sus
mecanismos. Se mantiene la limitación de hardware: no hubo acceso a la HP Mini
real; las mediciones nuevas son en el mismo entorno Docker `linux/386` con SDL
dummy/software, salvo donde se indica benchmark offscreen/OpenGL, y una prueba
funcional de arranque completo en QEMU TCG con KMSDRM/llvmpipe.

## Hallazgos nuevos de la auditoría

1. **Bug de persistencia en el flush incremental (iteración 1).** `cp -au` de
   BusyBox compara mtime con granularidad de segundos. Si una página se
   guardaba en el mismo segundo que el flush anterior, el archivo nuevo se
   omitía (`source mtime == dest mtime`) y podía quedar sin persistir
   indefinidamente. Además, un flush sin cambios seguía recorriendo
   `/data/state` y un `cp -au` global no distinguía bien reloj/RTC atrasado.
2. **Libros incluidos leídos desde `/data` (HDD de datos).** En instalación o
   live con partición de datos, el EPUB se abría desde `/data/books` en ext4.
   Aunque las cachés de layout/portadas estaban en SquashFS, cada capítulo
   nuevo podía despertar el HDD. En live USB, el SquashFS está en el pendrive y
   el HDD de datos podía quedar dormido si se sirve todo desde SquashFS.
3. **Cambio de libro reciente todavía tocaba disco.** Al reabrir un documento
   de la LRU se volvían a leer el outline cache y a verificar el acelerador en
   disco; además, la primera apertura de un capítulo no visitado dependía de
   la page cache del kernel sin calentar.
4. **Hitches de CPU en la biblioteca.** `ellipsize()` hacía una búsqueda lineal
   carácter por carácter con `TTF_SizeUTF8` (O(n²) en títulos largos): el
   primer frame de biblioteca costaba ~465 ms en el contenedor y pasar de
   página en la grilla ~108/245/85 ms. Las portadas no visibles se cargaban
   recién al recorrer la biblioteca (más I/O y frame lento).
5. **Render GL con textura RGB24.** En el camino real KMSDRM/GLES2 se subían
   texturas RGB24 de 3 bytes/fila (700×3 no alineado a 4); en un benchmark
   offscreen/OpenGL (llvmpipe en contenedor) actualizar+pintar una página
   costaba ~61,8 ms con RGB24 contra ~35,7 ms con ARGB8888 (~1,7×).
6. **Apagado lento por señales.** `signal()` con `SA_RESTART` no despertaba
   `SDL_WaitEventTimeout`: un SIGTERM tardaba hasta 14,5 s (timeout de 15 s)
   en salir y flushear. SDL ya convierte SIGINT/SIGTERM en `SDL_QUIT` y
   despierta el loop al instante.
7. **Arranque todavía con esperas evitables.** `udev-settle` en sysinit
   esperaba a todos los dispositivos; `notbook-splash` dependía de él.
   `initramfs` hacía 25 `modprobe` separados y esperaba de a 1 s si el medio
   tardaba unos ms. El cmdline por defecto escribía logs de kernel a
   `ttyS0,115200`. Al reanudar directamente el último libro, `show_busy`
   dibujaba/cargaba la biblioteca y sus 8 portadas detrás del diálogo.
8. **Wakeups y polling restantes.** El loop seguía consultando el sello USB
   cada 5 s también mientras se leía; las encuestas de batería eran cada 15 s.
   `notbook-disk wake` escribía metadata (`touch`) sólo para despertar el HDD;
   `notbook-disk off` usaba APM nivel 1 (parking de cabezales muy agresivo).
9. **Prefetch cruzando capítulo.** Al llegar al final de un capítulo, el
   prefetch del siguiente podía maquetar el capítulo nuevo en el hilo de UI
   inmediatamente después de presentar el frame, bloqueando teclas (Esc, C, …)
   durante ese tiempo.

## Cambios implementados (iteración 2)

### Persistencia y HDD

- **Marcas explícitas de cambio**: la app (`write_atomic`, portadas, acelerador,
  outline, índice, progreso, settings, last, wifi, sync_url) y
  `notbook-brightness` crean `/run/notbook/.dirty/<clave>` con la ruta relativa
  después de escribir el archivo. `notbook-flush` mueve las marcas a un
  directorio de proceso (`.flushing.$$`), copia sólo esos archivos a
  `/data/state` y sincroniza con `sync -f /data/state`; si no hay marcas sale
  sin tocar `/data`. Las marcas nuevas que aparecen durante el flush quedan
  para el siguiente; se recuperan directorios `.flushing.*` de un flush
  interrumpido. Se elimina la dependencia de mtime/segundos y el flush sin
  cambios ya no despierta el HDD.
- **Libros incluidos desde SquashFS**: `Book.src` usa
  `/mnt/live/ro/data/books/<archivo>` (SquashFS ro del initramfs) cuando su
  tamaño y mtime coinciden con `/data/books/<archivo>`; si no coincide (libro
  del usuario o reemplazado), usa `/data/books`. El índice/progreso siguen
  usando la ruta lógica `/data/books/...`, sin romper cache ni bookmarks.
- **Page cache warming acotado**: al abrir un libro que no viene de la LRU se
  hace `posix_fadvise(SEQUENTIAL + WILLNEED)` sobre hasta 64 MB del EPUB para
  que los próximos capítulos se lean de RAM y el HDD pueda dormir; en libros
  mayores se calienta el primer tramo de 64 MB. Es asíncrono en kernel y no
  aumenta el RSS de la app.
- **Outline y acelerador viajan con la LRU de documentos**: al guardar un
  documento se copia su outline resuelto; al reabrirlo desde caché se reutiliza
  sin `load_outline()` ni `ensure_accel_saved()` (cero accesos a archivos de
  caché al cambiar entre libros recientes). La página se renderiza desde el
  documento/HTML ya en memoria o page cache.
- **Portadas incluidas precargadas**: tras el primer frame se cargan en texturas
  las portadas de `/usr/share/notbook/covers` que falten (15 adicionales;
  ~17 ms y ~1,3 MB RSS en contenedor), evitando seek/hitch al recorrer la
  biblioteca más tarde.
- **Política de disco**: `notbook-disk off` pasa de `-B 1 -S 12` a
  `-B 127 -S 12` (permite spindown a los 60 s sin el APM más agresivo);
  `wake` hace una lectura de 4 KB del dispositivo en vez de `touch` (sin
  escritura de metadata). `notbook-sync` sigue despertando antes de rsync.
- **Flush async y errores**: `reap_children()` revisa el estado del flush en
  segundo plano y vuelve a marcar `dirty` si falla.

### Renderizado, texto y MuPDF

- **Texturas de página BGRA/ARGB8888**: el pixmap MuPDF se crea con
  `fz_device_bgr` + alpha (4 bytes) y la textura SDL usa
  `SDL_PIXELFORMAT_ARGB8888`, eliminando la conversión RGB24→RGBA en GLES2.
  Verificado visualmente (mismos colores/píxeles en preview) y medido en
  offscreen/OpenGL (35,7 ms vs 61,8 ms por actualización+frame).
- **`ellipsize()` con búsqueda binaria** sobre límites UTF-8 en vez de recortar
  carácter por carácter con `TTF_SizeUTF8`: primera biblioteca ~465→~220 ms;
  frames de páginas de grilla ~108/245/85→~7 ms tras precarga.
- **Precarga de textos de biblioteca** (hasta 64 libros): títulos y autores se
  renderizan a la caché de texturas justo tras las portadas (~35 ms), para que
  cambiar de página en la grilla no haga shaping al vuelo.
- **Prefetch de capítulo diferido**: si la página vecina cruza de capítulo
  (`fz_location_from_page_number` con contadores del acelerador) el prefetch se
  programa ~250 ms después del cambio de página; si llega una tecla antes, se
  atiende sin bloquearse y el prefetch se recalcula. Dentro del mismo capítulo
  sigue siendo inmediato.

### Arranque y actividad en segundo plano

- **`udev-settle` eliminado del arranque**: se saca del runlevel sysinit y de
  las dependencias de `notbook-data` y `notbook-splash`. El splash espera como
  máximo 2 s (pasos de 50 ms) a `/dev/dri/card0` y se omite si no aparece;
  `notbook-data` sólo ordena `after udev-trigger`. `localmount`/nodos de
  bloque ya existen desde initramfs; probado en QEMU completo.
- **Initramfs**: un solo `modprobe -q -a` para todos los módulos necesarios;
  reintentos de `find_media` cada 100 ms las primeras 10 veces (antes 1 s).
- **Cmdline**: se quita `console=ttyS0,115200` de las opciones normales
  (live e instalada) y se agrega `loglevel=3`; `notbook (logs)`/`debug`
  conservan la consola serie para diagnóstico.
- **Reanudar último libro sin dibujar la biblioteca detrás**: al arrancar con
  `last`, se muestra el diálogo de apertura sobre el placeholder del lector;
  no se cargan portadas/textos de biblioteca en ese camino. Al volver a la
  biblioteca las portadas ya se precargan en background tras el primer frame.
- **Loop**: el sello USB se consulta cada 5 s sólo en modo biblioteca; al
  volver del lector se revisa una vez. En lectura el timeout pasa a 30 s
  (`BATTERY_POLL_MS`); sin redibujos periódicos.
- **Señales**: se dejan de instalar handlers propios de SIGTERM/SIGINT/SIGHUP;
  SDL convierte SIGTERM/SIGINT en `SDL_QUIT` y despierta el wait. Salida por
  SIGTERM: ~14,5 s → ~0,14 s en contenedor.
- **Instalador**: la confirmación ahora pide `s` (acepta `s`/`S`) en vez de
  `SI`; README actualizado.

## Mediciones iteración 2 (mismo entorno equivalente, NO hardware real)

Bench principal (23 libros, SDL dummy/software; después incluye caché de build):

| Métrica | Iteración 1 | Iteración 2 |
|---|---:|---:|
| Init SDL+fuentes | 90,2 ms | 81,2 ms |
| `rescan_library` | 8,8 ms | 6,2 ms |
| Primer frame de biblioteca | 374,7 ms | **222,7 ms** |
| Frame tibio de biblioteca | 11,6 ms | **6,6 ms** |
| Abrir *AI Engineering* (1.137 págs.) | 156,9 ms | **133,4 ms** |
| Frame tibio de lector | 20,1 ms | 19,3 ms |
| Página siguiente (prefetch listo) | 3,2 ms | 3,4 ms (ruido) |
| Página anterior | 2,5 ms | 2,8 ms (ruido) |
| `save_progress()` | 0,18 ms | 0,09 ms |
| RSS/HWM final (2 docs en LRU) | 55,0 MB | 55,4 MB |
| Reabrir libro reciente desde LRU | 24,0 ms | **20,3 ms** |

Mediciones específicas iteración 2:

| Prueba | Antes (iteración 1 / inicio iter2) | Después |
|---|---:|---:|
| Primer frame biblioteca (`bench_cover`, 23 libros) | 464,8 ms | **219,5 ms** |
| Pasar página grilla 0 / 1 / 2 | 108,0 / 244,6 / 85,3 ms | **6,9 / 7,2 / 6,3 ms** |
| Precarga portadas restantes (15) | — | 17,2 ms, +1,3 MB RSS |
| Precarga textos título/autor | — | 34,6 ms |
| Textura página GL offscreen: RGB24 vs ARGB8888 | 61,8 ms | **35,7 ms** (~1,7×) |
| Flush con actualización en el mismo segundo | se omitía (bug) | **copiada OK** |
| Flush sin cambios | recorría estado | **no toca `/data` (mtime intacto)** |
| Recuperación de flush interrumpido | — | **OK** |
| Salida ante SIGTERM | ~14.465 ms | **~138 ms** |

Notas:
- El frame tibio de biblioteca y los frames de grilla incluyen iconos/textos ya
  cacheados; la mejora de `ellipsize` y precarga elimina los picos de CPU al
  entrar a la biblioteca y al cambiar de página.
- El benchmark offscreen/OpenGL mide 30 iteraciones de `UpdateTexture +
  RenderClear + RenderCopy + RenderPresent` de una página 700×528; en el
  renderer software dummy RGB24 sigue siendo más rápido, pero KMSDRM sólo
  dispone de EGL/GLES2 (no window framebuffer en SDL KMSDRM), por lo que el
  camino de producción usa ARGB8888.
- Se validó la ISO nueva con QEMU (TCG, KMSDRM/llvmpipe, 1024×600): arranca sin
  `udev-settle`, muestra la biblioteca/último libro y renderiza el lector con
  tema y barra lateral correctos. Los tiempos de arranque QEMU no representan
  a la HP Mini.

## Comportamiento HDD esperado tras iteración 2

- Biblioteca/lectura de libros incluidos: EPUB desde SquashFS (o page cache ya
  calentada); portadas/textos en RAM; outline/acelerador en memoria al cambiar
  entre libros recientes de la LRU; estado vivo en tmpfs. El único acceso a
  `/data` durante lectura en batería debería ser el flush crítico (tapa,
  suspensión, batería baja, apagado) o la salida, y sólo si hay marcas `.dirty`.
- Cierre de tapa sin cambios: `notbook-flush` no abre `/data/state` para
  escribir ni hace `sync`, por lo que no despierta el HDD; si hay progreso
  nuevo, copia sólo los JSON/marcas modificados y sincroniza `/data`.
- `notbook-disk wake` ya no escribe metadata; `notbook-import-usb` sin pendrive
  no toca `/data`; `evmon` sigue en inotify sin polling.

## Validación pendiente en hardware real (iteración 2)

1. Confirmar con `iostat`/`blktrace`/`powertop` (fuera de la imagen final) que
   durante lectura de un libro incluido el HDD queda dormido tras el spindown
   y no hay wakeups de ext4/journal, udev, OpenRC ni del loop.
2. Verificar en la netbook la posición `-B 127 -S 12` de `notbook-disk` (que el
   disco efectivamente haga spindown a los 60 s y no aumente start/stop cycles)
   y el `dd` de wake en el dispositivo real.
3. Medir el efecto real de `posix_fadvise(WILLNEED)` en HDD/USB y del límite de
   64 MB; confirmar que no compite con el primer frame ni con el layout del
   capítulo 0.
4. Confirmar que `/mnt/live/ro/data/books` existe y coincide en mtime/tamaño en
   live USB e instalación HDD reales (copias con `cp -a`), y que los libros
   sincronizados/reemplazados siguen usando `/data/books`.
5. Probar arranque real sin `udev-settle`: teclado/tapa/brillo (evmon),
   `/data` label y `/dev/dri/card0` en la HP Mini; medir tiempo hasta splash y
   hasta biblioteca con y sin plymouth.
6. Comparar en 945GM el render `opengles2` actual con ARGB8888 vs RGB24
   (esperado: menos CPU/copia) y confirmar que el render target de la barra
   lateral funciona estable; medir si llvmpipe o i915 es el driver efectivo.
7. Validar apagado/suspensión/cierre de tapa con flush por marcas, batería baja
   y SIGTERM de OpenRC; confirmar que no se pierde progreso ni queda `.flushing`.
8. Repetir pruebas funcionales completas en hardware: WiFi/rsync, importación
   USB, instalador con confirmación `s`, cambio de tema/tamaño/interlineado y
   bookmark layout-independiente.

## Limitaciones restantes (iteración 2)

- Un EPUB de usuario importado sin acelerador/outline todavía paga el reflow
  completo de todos los capítulos la primera vez (luego queda cacheado y las
  aperturas siguientes son rápidas). No se implementó layout incremental/lazy
  por complejidad y riesgo sin hardware para medir; queda como candidato si la
  primera apertura de libros nuevos resulta molesta en la netbook.
- `/data` se monta `rw` al arranque; el journal ext4 (`commit=60`) puede
  despertar el HDD una vez por metadata de montaje. Evaluar montaje `ro` con
  remount `rw` sólo para escrituras requiere validación de recuperación tras
  corte de energía.
- El store MuPDF de 128 MB no mostró presión (RSS ~55 MB con 2 documentos);
  EPUB de usuario muy grandes con imágenes podrían evictar capítulos y
  re-maquetar al volver atrás.
- La LRU de 2 documentos se mantuvo (RSS medido bajo); ampliarla no mostró
  necesidad con los libros de prueba.
- Sigue sin haber notas en el código actual (eliminadas en `9390b22`); no se
  reintrodujeron.

---

# Iteración 3 — validación pendiente de hardware, WiFi y endurecimiento

## Estado de validación en HP Mini real

**No se pudo ejecutar validación en la HP Mini real desde este entorno.** No
hay dispositivo USB/serial conectado a esta Mac ni servicio de red/SSH
alcanzable en la subred local (la HP Mini no corre sshd y su WiFi está apagada
por defecto). Por lo tanto, en esta iteración:

- **Validado en QEMU (TCG, KMSDRM/opengles2/llvmpipe, 1024×600):** arranque sin
  `udev-settle`, `evmon` activo, `video=KMSDRM renderer=opengles2`, biblioteca
  con 23 libros (23 desde SquashFS), stat coincidente entre
  `/mnt/live/ro/data/books` y `/data/books` (ej. AI Engineering 29.959.016 bytes,
  mismo mtime), `/data` montado `rw,noatime,commit=60,init_itable=0`, SSH de
  depuración por Ethernet DHCP (`10.0.2.15`) y clave pública.
- **Validado en Docker `linux/386` + SDL dummy/software:** compilación,
  previews de todos los estados, borrado de red guardada + marcador `.dirty`,
  flush atómico/mismo segundo/sin cambios/recuperación, y benchmarks de app
  (sin regresiones: abrir AI Engineering ~138 ms, frame tibio biblioteca
  ~6,7 ms, frame de grilla ~7 ms).
- **NO validado en HP Mini real:** tiempos de arranque reales, spindown/APM del
  HDD, efecto real de `fadvise(WILLNEED)`, wakeups de ext4/servicios en reposo,
  render i915 vs llvmpipe, WiFi b43 real (el fix se validó por revisión de
  código/pruebas unitarias y QEMU sin hardware WiFi), tapa/suspensión/batería,
  instalación destructiva en HDD.

Para habilitar la validación real, la ISO común (`make iso`) incluye
`openssh-server` con `sshd` root autorizado con la clave pública de esta Mac
(`~/.ssh/id_ed25519.pub`), `notbook-net` (sshd + Ethernet DHCP) y `localwifi`
local si existe como `/etc/notbook/localwifi.tsv` (modo 600). Ya no hay una ISO
debug separada: la app se identifica como `notbook 0.4`. El uso previsto es
bootearla en la HP Mini, obtener su IP (barra lateral,
`/var/log/notbook-net-boot.log` o DHCP) y entrar por `ssh root@<ip>`.

## Problema reportado: WiFi dejó de conectar

### Causa raíz encontrada (regresión de la iteración 1/2)

Al pasar `notbook-wifi-off` a segundo plano al arrancar, podía correr
**concurrentemente** con una acción de la app o del usuario:

- El primer arranque tras instalar (o sin libros) dispara `wifi_scan_and_show`
  o `trigger_sync()` inmediatamente; la tecla `W` temprana hace lo mismo.
- `notbook-wifi-off` hacía `rm -f /run/notbook/wifi_keep`, esperaba/desbloqueaba
  b43 y luego ejecutaba `rfkill block wifi/all`, mientras `notbook-wifi scan` o
  `notbook-sync` estaban levantando la radio/asociando.
- Resultado: la radio quedaba bloqueada a mitad/final de la conexión y
  `wifi_keep` se borraba; la conexión fallaba aunque la red y contraseña
  estuvieran bien.

### Arreglo implementado

- **Lock común** `/run/notbook-wifi.lock` (`flock`) entre `notbook-wifi`,
  `notbook-sync` y `notbook-wifi-off`.
- **Marca `/run/notbook/wifi_wanted`** creada por `notbook-wifi scan/connect` y
  `notbook-sync` al prender WiFi. `notbook-wifi-off` (apagado de arranque)
  re-chequea dentro del lock y sale sin tocar la radio si existe
  `wifi_wanted` o `wifi_keep`; ya tampoco borra `wifi_keep`. El apagado
  explícito (`W` → Apagar WiFi → `notbook-wifi off`) sí limpia ambas marcas y
  apaga la radio.
- **Fuente de redes guardadas:** `notbook-sync` ahora lee sólo
  `/run/notbook/wifi.tsv` (copia viva restaurada desde `/data/state/wifi.tsv` al
  arrancar). Antes leía también `/data/state/wifi.tsv`, lo que podía resucitar
  una red borrada antes del próximo flush.
- Cómo se guardan las conexiones: archivo plano `/run/notbook/wifi.tsv`
  (`SSID<TAB>PSK` por línea; PSK vacío = red abierta). Cada cambio desde la app
  usa `write_atomic` y deja marca en `/run/notbook/.dirty/wifi.tsv`; el flush
  lo persiste atómicamente a `/data/state/wifi.tsv`.

### Gestión de redes guardadas y contraseñas visibles (`src/main.c`)

- Nuevo modal `MODAL_WIFI_SAVED` accesible desde `W` → **Borrar red guardada**:
  lista todas las redes guardadas (con scroll para >10), `↑`/`↓`/`PageUp`/
  `PageDown`, `Enter`/`Supr` borra la seleccionada y `Esc` vuelve a la lista
  WiFi. Al quedar vacía vuelve a la lista; `write_saved_wifi()` persiste el
  archivo vacío y marca `.dirty`.
- El campo de contraseña WiFi ahora muestra el texto en claro con cursor `_`
  (ya no enmascara con `*`), para poder revisar/editar lo escrito.
- Verificado con prueba unitaria en Docker (`WIFI_DELETE_OK`: dos redes
  guardadas → borrar primera → queda la segunda y se crea la marca de flush).

## Mejoras de robustez/rendimiento implementadas (iteración 3)

- **Flush atómico en destino:** `notbook-flush` copia cada archivo a
  `$dst.nbtmp`, hace `mv -f` atómico y sólo entonces borra la marca; si falla
  borra el temporal y reencola la marca. `notbook-data-mount` ignora `*.nbtmp`
  y restaura sólo `progress/*.json`, evitando estados truncados o temporales
  restaurados tras un corte de energía. Probado: copia normal, mismo segundo,
  no-op sin tocar `/data`, recuperación de `.flushing.*`, sin temporales
  sobrantes.
- **Marcas `.dirty` atómicas en la app:** `mark_dirty_rel()` escribe el
  contenido en un temporal oculto `.mk.<pid>.<seq>` y lo renombra a la marca
  final. Evita que un flush concurrente vea una marca vacía y la descarte;
  el glob de `notbook-flush` ignora los archivos que empiezan con `.`.
- **`save_settings`/`brightness`:** `notbook-brightness` escribe `brightness` y
  su marca también con temporal + `mv`.
- **Sin `sync()` global innecesario:** `flush_now()` ahora devuelve estado;
  apagado/suspensión/salida/sync sólo hacen `sync()` de respaldo si el flush
  falló (antes siempre ejecutaban `sync()` global tras un flush que ya hizo
  `sync -f /data/state`).
- **`fadvise(WILLNEED)` diferido al primer frame:** antes se llamaba dentro de
  `open_book()` antes de que la app presentara el primer frame; ahora se guarda
  `warm_pending`/`warm_path` y se ejecuta después de presentar el frame y
  precargar portadas/textos, para no competir con el layout del capítulo 0 ni
  retrasar el primer frame. Se mantiene el tope de 64 MB; su efecto real en
  HDD/USB sigue pendiente de medir en hardware.
- **Arranque sin `udev-settle` más seguro en hardware:** `notbook-start` espera
  hasta 5 s (100×50 ms) a `/dev/dri/card0` antes de lanzar SDL KMSDRM (evita
  fallo/respawn si i915 tarda en registrar el nodo); `notbook-splash` espera
  igual hasta 5 s. `notbook-start` sólo intenta cerrar plymouth y dormir 0,3 s
  si existe `/run/plymouth/pid`.
- **Fallback de barra lateral:** si el renderer no soporta render targets, se
  marca `sidebar_disabled` y no se reintenta crear el target en cada frame.
- **Log de validación:** al iniciar registra
  `biblioteca: N libros (M desde squashfs)` para verificar en hardware/SSH que
  los libros incluidos se sirven desde SquashFS.

## Validación QEMU adicional (no equivale a hardware real)

Se booteó `out/notbook-x86-debug.iso` en QEMU (`-cpu n270 -smp 1 -m 2048`,
KMSDRM/llvmpipe, 1024×600, e1000 con hostfwd SSH, disco `data.img`) y se
accedió por SSH con la clave pública de la Mac:

- `uname`: Linux 7.3.9-0-lts i686.
- `grep /proc/mounts`: `/dev/loop0 /mnt/live/ro squashfs ro` y
  `/dev/sda /data ext4 rw,noatime,commit=60,init_itable=0`.
- `/mnt/live/ro/data/books` contiene los 23 EPUB; AI Engineering coincide
  exactamente en tamaño y mtime con `/data/books/AI Engineering...`.
- `/var/log/notbook.log`: `video=KMSDRM renderer=opengles2`, `salida 1024x600`,
  `biblioteca: 23 libros (23 desde squashfs)`.
- `/var/log/notbook-debug-net.log`: sshd + DHCP Ethernet OK.
- Procesos: `notbook`, `notbook-start`, `notbook-evmon`, `notbook-disk` (política
  de disco).

No se midió rendimiento en QEMU (TCG no representa al N270); sólo
funcionalidad/rutas/KMSDRM/SSH.

## Pruebas manuales pendientes en hardware real

1. **Con la ISO debug por SSH en la HP Mini** (cuando esté disponible):
   - Confirmar `biblioteca: 23 libros (23 desde squashfs)` en
     `/var/log/notbook.log` y comparación stat SquashFS vs `/data`.
   - `hdparm -C /dev/sda` / `cat /proc/diskstats` / `hdparm -B -S /dev/sda`:
     verificar que `-B 127 -S 12` hace spindown real a ~60 s, que no hay
     start/stop excesivos y que `notbook-disk wake` (lectura 4 KB) despierta
     sin escribir metadata.
   - Durante lectura de un libro incluido (varias páginas y cambio de capítulo):
     `cat /proc/diskstats` antes/después y `iostat`/`powertop` fuera de la
     imagen final; confirmar HDD dormido sin wakeups de ext4/journal, udev,
     OpenRC ni app; medir idle wakeups y CPU (debería ser casi cero; batería
     cada 30 s).
   - Probar efecto de `fadvise(WILLNEED)` (64 MB): primer frame y transición de
     capítulo con y sin warming; si no aporta beneficio o compite con chapter 0,
     reducir/quitar el cap.
   - Confirmar arranque sin `udev-settle` repetido: teclado, tapa, teclas de
     brillo (`notbook-evmon`), `/dev/dri/card0`, `/data` label en live USB e
     instalado.
   - Comparar `opengles2` ARGB8888 vs RGB24 en 945GSE y confirmar si usa i915 o
     llvmpipe; verificar estabilidad del render target de la barra lateral.
   - Probar WiFi b43: `W` → escanear/guardar, conectar, borrar red guardada,
     `Apagar WiFi`, `S` sync; confirmar que el fix de lock elimina la falla de
     conexión y que las contraseñas se ven al editar.
   - Probar cierre de tapa durante flush pendiente, suspensión/reanudación,
     batería baja, SIGTERM/reboot y apagado durante flush; verificar que no
     quede `.flushing.*` ni se pierda progreso.
   - Pruebas funcionales completas: navegación biblioteca/búsqueda, abrir EPUB
     incluido/importado, páginas ±, capítulos, `G`, temas/tamaños/interlineado,
     bookmarks layout-independientes, USB import, rsync, instalador con `s`.
2. **Instalación destructiva en HDD** no fue ejecutada (requiere autorización
   explícita y hardware); sólo se verificó sintaxis y lógica de confirmación `s`.

## Limitaciones restantes (iteración 3)

- La validación en HP Mini real sigue siendo el mayor pendiente; esta iteración
  deja preparada la ISO debug+SSH para hacerla de forma remota cuando se pueda
  bootear en la netbook.
- El store MuPDF de 128 MB, la LRU de 2 documentos y el reflow completo en la
  primera apertura de EPUB importados se mantienen sin cambios (sin evidencia
  de hardware que justifique cambiarlos).
- `/data` sigue montándose `rw` al arranque; el journal ext4 (`commit=60`) y el
  mount pueden generar algún wakeup inicial. Montaje `ro` con remount-on-write
  queda como experimento futuro con validación de recuperación ante corte.
- Las notas siguen ausentes intencionalmente (eliminadas en `9390b22`).

## ISO entregada (iteración 3)

- Única ISO común: `out/notbook-x86.iso` (`make iso`), con `sshd` root sólo
  por clave pública, `notbook-net` (sshd + Ethernet DHCP) y `localwifi` local
  opcional como `/etc/notbook/localwifi.tsv` (modo 600).


## Identificación de versión/build en cada ISO

A partir de la versión 0.4, cada ISO muestra en la barra lateral
`notbook 0.4` y debajo el identificador de build UTC `YYMMDD-HHMM` generado al
compilar (`scripts/build-iso.sh`, define `NOTBOOK_BUILD_ID`). También se
registra `notbook 0.4 (<build-id>)` en `/var/log/notbook.log`. Así se distingue
qué ISO está booteada aunque compartan versión semántica.


## Ajustes finales de versión/ISO común

- Versión única: `notbook 0.4` + build id UTC.
- `localwifi` (2 líneas: SSID, PSK) se incluye sólo dentro de la ISO común como
  `/etc/notbook/localwifi.tsv` (modo 600) y `notbook-data-mount` lo antepone a
  `/run/notbook/wifi.tsv` al arrancar. No existe `/etc/notbook/debug-mode` ni
  ISO debug separada; la política de WiFi sigue las reglas de AC/batería/botón
  descritas en `ARQUITECTURA.md`.


---

# Iteración 3 — resultados de validación en HP Mini real

La HP Mini 110-1000 estuvo accesible por SSH (WiFi `wlan0`, IP 192.168.1.121)
booteando una ISO debug live; se hicieron mediciones y pruebas reales. El
sistema quedó además instalado/actualizado en el disco interno con un rootfs
debug/desarrollo (app normal + SSH + WiFi siempre activa).

## Hardware real observado

- BIOS/Linux: `Linux notbook 7.3.9-0-lts i686`, 1998 MB RAM, sin swap.
- GPU: `i915 0000:00:02.0: Found i915gm ...` (driver i915; KMSDRM LVDS único
  modo reportado: **1024x576**; la app dibuja lógica 1024x600 y SDL la escala a
  1024x576).
- WiFi: Broadcom 4312 (`b43-phy0`), firmware 666.2, asociado a
  `Pragmore / All Boys 2.4`; el SSID con espacios/`/`/`.` y la contraseña con
  `!` se conectaron correctamente (el archivo `localwifi`/`wifi.tsv` los
  preserva; no hacen falta escapes adicionales para esos caracteres).
- Disco: Seagate `ST9160314AS` 160 GB SATA (`sda1` notbook-boot 1 GB,
  `sda2` notbook-data 148 GB), scheduler `mq-deadline`, `read_ahead_kb=8192`.
  USB live: SanDisk Cruzer Blade (`sdb`, squashfs rootfs en loop0).
- `/mnt/live/ro/data/books` y `/data/books`: 23 EPUB cada uno; AI Engineering
  coincide exactamente (`29959016 bytes`, mtime `1797369181`). La app logueó
  `biblioteca: 23 libros (23 desde squashfs)` y `video=KMSDRM
  renderer=opengles2`.
- El primer fallo de WiFi en hardware fue `rfkill: WLAN hard blocked`
  (interruptor físico/tecla wireless apagado); al habilitarlo conectó sin
  cambios de código. El fix de lock/marcas sigue evitando la carrera de
  `notbook-wifi-off`.

## Mediciones y problemas encontrados en hardware real

1. **Polling de SDL KMSDRM (crítico para CPU/batería):**
   - Medido en la app real: ~100 jiffies de CPU por 10 s (~5% de un núcleo) y
     ~800 cambios de contexto voluntarios/s en biblioteca ociosa.
   - Un test SDL aislado confirmó que `SDL_WaitEventTimeout` consume ~15% CPU
     en 6.5 s porque KMSDRM no implementa `WaitEventTimeout` y SDL2.32 cae a
     un loop de `SDL_Delay(1ms)`.
   - **Corregido:** `src/main.c` espera con `poll()` bloqueante sobre fds
     duplicados de `/dev/input/event*` (teclados) y luego drena eventos con
     `SDL_PollEvent`; señales con `sigaction` sin `SA_RESTART` para despertar
     `poll`. Validado en hardware con binario de prueba: **0 jiffies de CPU en
     10 s**, 0–1 cambios de contexto voluntarios cada 2 s, RSS sin cambios
     (~108 MB), salida por SIGTERM inmediata. (Pendiente: prueba de teclado
     física/QEMU sendkey sobre la ISO final.)
2. **`notbook-disk wake` no despertaba el HDD:**
   - `dd` de 4 KB a `/dev/sda2` podía servirse de page cache; `hdparm
     --read-sector 0 /dev/sda` podía servirse del caché interno del disco en
     standby (observado en hardware: seguía `standby`).
   - **Corregido:** lectura `O_DIRECT` de 4 KB (`dd if=/dev/sda ... iflag=direct
     skip=<bloque aleatorio>`) al disco completo. Validado dos veces en
     hardware: `standby -> active/idle`, `sectors_written_delta=0`.
3. **Initramfs montaba el HDD repetidas veces en boot USB:**
   - `dmesg` real mostró `sda1`/`sda2` montadas/desmontadas ro 3 veces entre
     3.20 y 4.86 s mientras esperaba que apareciera el USB (`sdb`), antes de
     encontrar `sdb1`.
   - **Corregido:** con `live_media=iso` se omiten dispositivos no removibles
     durante los primeros 5 s (fallback después). Pendiente de re-medir en
     próximo boot real.
4. **HDD spindown y reposo (validado en hardware):**
   - `notbook-disk off` (`hdparm -B 127 -S 12`) deja el `ST9160314AS` en
     `standby` tras 70 s; APM=127; `/proc/diskstats` sin cambios durante el
     período (sin wakeups de ext4/journal/idle).
   - Promedio idle del sistema (consola debug pausada): ~99.8% idle en 10 s,
     disco sin I/O.
   - `notbook-flush` sin marcas `.dirty` con disco en `standby`: rc=0, el
     disco permanece en `standby` y `sectors_written_delta=0`.
   - Pruebas de la app escribieron `brightness` en `/run/notbook`, el flush por
     SIGTERM lo persistió en `/data/state/brightness` (marcas atómicas
     funcionando en hardware).
5. **Arranque real (ISO debug con consola):** `notbook-ready` ~12 s desde el
   inicio del kernel; WiFi asociado ~18.7 s según dmesg, red/SSH listos ~26 s
   (incluye carga b43/firmware desde USB y DHCP). QEMU no se usó para tiempos.
6. **Otros:** el HDD reporta `read_ahead_kb=8192` (16.384 sectores), pero
   lecturas chicas de `/data/state/settings.json` y de un EPUB leyeron los
   mismos 20/32 KB con `readahead=8192` y con `128`; no se cambió sin
   beneficio medido. La app usa ~108 MB RSS en hardware (Mesa/i915 + SDL +
   MuPDF), apropiado para 2 GB.
7. **OpenSSH 10.6 debug:** `PerSourcePenalties` por defecto bloqueaba la IP
   fuente tras sesiones (banner `Not allowed at this time`); se agregó
   `PerSourcePenalties no` a la config debug (sólo ISO debug/desarrollo).

## Sistema instalado en disco interno

Se actualizó `/dev/sda1` (`notbook-boot`) con el rootfs debug/desarrollo
(`notbook 0.4d`, build `261216-1651`) que arranca la **app normal** en tty1 y
mantiene en segundo plano red + `sshd` (clave pública de la Mac, WiFi local/
guardada siempre activa), mientras `/dev/sda2` (`/data`: 23 libros, estado,
configuración) quedó intacta. El USB live ya no es necesario para arrancar.

## Pendientes manuales en hardware real

- Reiniciar sin el USB y confirmar arranque del sistema instalado, pantalla,
  teclado (navegación biblioteca/lector) y SSH por WiFi.
- Re-medir en el próximo boot real que el initramfs ya no monta/desmonta
  `sda1`/`sda2` al arrancar desde USB (dmesg), y tiempo a biblioteca usable.
- Probar teclado/atajos sobre la app con el nuevo `poll()` de entrada (QEMU
  sendkey o HP Mini física) y confirmar que todas las interacciones responden
  sin latencia.
- Confirmar en hardware que el spindown de batería convive con la app normal
  (no debug-net/SSH) y que tapa/suspensión/batería baja siguen funcionando.

---

# Cambio de tema lento (regresión posterior a la iteración 2)

## Causa

`accel_sig` incluía el tema (`<fs>-<lh>-t<tema>-v1.accel`) y MuPDF además
guarda el CRC32 completo del CSS en el acelerador e invalida todos los conteos
de páginas si cambia cualquier byte, aunque el tema sólo cambie colores. Como
`seed` sólo precomputaba el tema Sepia (0) y cada tema nuevo no tenía su
acelerador, el primer cambio a Claro/Noche/Ámbar volvía a maquetar todos los
capítulos del EPUB (reflow completo, el mismo costo de la primera versión); en
la HP Mini se suma la lectura del EPUB completo.

## Arreglo (`src/main.c`, `src/seed.c`)

- Un único acelerador de layout por `font_size`/`line_height`/`LAYOUT_VERSION`
  (`<id>.<fs>-<lh>-v<ver>.accel`), sin tema; `seed` genera el mismo nombre.
- Al abrirlo, `open_accel_doc()` lee el acelerador en memoria y reemplaza el
  campo CRC32 del CSS (offset 24 del formato MuPDF 1.28.7) por el CRC32 del
  CSS del tema actual. Así el layout compartido se reutiliza entre los 4 temas
  y `fz_count_pages()` sigue siendo instantáneo.
- Se mantiene compatibilidad con cachés viejas `-t0-` como fallback (se
  parchea su CRC32 igual) y si el acelerador falta o el formato no coincide se
  vuelve al camino normal sin acelerador y se guarda el nuevo nombre.

## Verificación (Docker `notbook-dev` arm64 nativo, libro 0 AI Engineering, pág. 25)

| Operación | Antes | Después |
|---|---:|---:|
| Abrir tema 0 (acelerador de seed/legacy) | 0.07 s | 0.06–0.09 s |
| Cambiar a tema 1/2/3 sin caché propia | 1.28–1.37 s (reflow) | 0.06–0.10 s |
| Segundo cambio al mismo tema | 0.05–0.07 s | 0.06–0.08 s |

Los BMP generados para los 4 temas antes y después del cambio son idénticos
byte a byte (`cmp OK`). En Linux/386 Docker el costo del reflow completo de
la iteración 1 era ~157 ms con página 0 cacheada y ~1,3 s en este contenedor
nativo; el cambio de tema ahora queda en el orden del frame de apertura.

---

# Lector PDF: prefetch en segundo plano y apertura (HP Mini real)

Esta iteración se midió **en la HP Mini 110-1000 real** (Atom N270 1.6 GHz,
2 GB RAM, HDD, Alpine i386, build `261218-0016`), no en Docker. Los binarios se
compilaron en el contenedor `linux/386` y se ejecutaron por SSH en la netbook;
para las métricas sin pantalla se usó SDL `dummy` + renderer `software` en el
mismo hardware. Los PDFs reales se leyeron desde `/data/books` (HDD); el corpus
sintético (texto corto/largo, imágenes, vectores complejos, tamaños/rotaciones)
se copió a `/tmp/notbook-bench/books` (tmpfs) para aislar CPU de I/O. La app
final se desplegó y arrancó en la netbook con build `261218-0016`; el zoom y el
scroll se validaron con capturas `--shot` generadas en la netbook.

## Cuellos de botella encontrados

1. **Prefetch síncrono en el hilo de UI.** Después de presentar una página, el
   loop bloqueaba `input_wait()` mientras rasterizaba la vecina. En la netbook:
   Prompt Engineering (páginas escaneadas JPX 1740×2001) bloqueaba **5.007 s**
   por prefetch; Compiler Design tenía vecinos de hasta **~617 ms**; el PDF
   sintético de vectores ~158 ms y el de texto largo ~61 ms. Cualquier tecla
   durante ese render esperaba a que terminara.
2. **Primera página PDF retrasada por el outline.** En *Suma Teológica* (1.026
   páginas, 400 entradas) `fz_load_outline()` tardaba **269 ms** antes de
   mostrar la primera página. Además la firma de caché del outline incluía
   `font_size`/`line_height`, aunque el layout PDF es fijo: cambiar el tamaño
   de texto de EPUB invalidaba la caché del outline PDF y volvía a pagar el
   costo. El `seed` sólo podía precomputar la firma por defecto.
3. **Decodificación JPX fría inevitable con MuPDF.** En *Prompt Engineering*
   cada página nueva decodifica dos imágenes JPEG 2000 (imagen + SMask) de
   1740×2001: **4,3–5,7 s** de `fz_run_page()` frío; la misma página ya
   cacheada en el store tarda **125–145 ms**. Se probó reducir el destino a
   1/2, 1/4 y 1/10: el tiempo frío no baja (~4,9–5,5 s), o sea que MuPDF/OpenJPEG
   decodifica a resolución completa igual. No se puede eliminar sin cambiar el
   decoder; el prefetch en segundo plano lo oculta mientras el usuario lee la
   página anterior.
4. **Display lists de MuPDF: descartadas por medición.** En la netbook, construir
   y ejecutar una display list por página fue **más lento** en la primera
   pasada (Suma: render0 110→239 ms; Compiler: 245→314 ms; Prompt: 4.284→4.649
   ms) y no mejoró el re-render de texto simple. Se descartó el experimento.
5. **`save_progress()` resolvía bookmark MuPDF en cada página PDF**, aunque el
   progreso PDF guarda directamente el número de página y la restauración no
   usa el bookmark.

## Cambios implementados

- **Proceso auxiliar persistente de prefetch PDF (`src/main.c`).**
  `pdf_worker_request()` lanza una vez `fork+exec` del mismo binario en modo
  `--pdf-prefetch` para el PDF actual. El auxiliar abre su propio documento y
  `fz_context` (store acotado a 32 MB, callbacks silenciosos), recibe
  `"página zoom\n"` por un pipe, renderiza en BGRA y deja el pixmap en un
  `memfd` compartido (cabecera de 64 B + hasta 700×528×4 = 1,48 MB).
  `pdf_worker_poll()` sube el resultado a la textura SDL en el hilo de UI; el
  auxiliar queda vivo y caliente para las páginas siguientes (su store conserva
  recursos/imágenes ya decodificadas). Si hay que cancelar un render en curso
  (navegación, zoom, salir del libro, suspender, apagar, shutdown) se envía
  `SIGKILL` y se cosecha; en la netbook la cancelación tardó **1,6–2,8 ms**.
  `input_wait()` agrega el pipe de finalización al `poll()` y
  `reap_children()` reconoce el PID del auxiliar para no perder el resultado.
  Si no hay fds de entrada (`poll()` no disponible, snapshots) se conserva el
  camino síncrono.
- **Outline PDF:** firma de caché fija `pdf-v1` independiente de
  fuente/interlineado, usada también por `src/seed.c` (la clave de caché de
  build ya incluye el hash de `seed.c`, así que se regenera). En la primera
  apertura de un PDF sin caché, `open_book()` ya no carga el outline antes de
  renderizar: marca `outline_pending` y el loop lo carga en reposo 250 ms
  después del primer frame; cualquier tecla posterga la carga y `C` lo carga
  síncrono para mostrar la lista.
- **Progreso PDF:** `save_progress()` omite `fz_location_from_page_number()` /
  `fz_make_bookmark()` cuando el documento es PDF (ahorra una llamada MuPDF por
  página; el JSON guarda página directa).

## Mediciones antes / después en la HP Mini real

### PDFs reales de `/data/books` (harness en la netbook, SDL dummy/software)

| Documento | `open_book` antes | `open_book` después | Render página 0 (repetido) | Prefetch vecino: bloqueo UI antes | Prefetch después (hilo UI) | Cancelar render en curso |
|---|---:|---:|---:|---:|---:|---:|
| Prompt Engineering (68 págs., JPX) | 4326 ms | 4305–4822 ms* | 126→127 ms | **5007,9 ms** | request 1,15 ms; auxiliar 5,7 s en fondo | 2,7 ms |
| Suma Teológica (1026 págs.) | 375,0 ms | 244,9–247,0 ms | 3,9→3,8 ms | 5,6 ms | request 1,15 ms; auxiliar 164 ms en fondo | 1,6 ms |
| Compiler Design in C (986 págs.) | 371,8 ms | 343,0–345,2 ms | 53,2→53,2 ms | 5,8 ms (vecinos complejos ~0,4–0,6 s) | request 1,26 ms; auxiliar 130–618 ms en fondo | 1,6 ms |

\*Prompt está dominado por la decodificación JPX fría de la página 0
(4,3–5,7 s con variación térmica/CPU); el outline sólo aportaba ~38 ms en ese
PDF. En Suma el outline de 400 entradas (269 ms) dejó de bloquear la primera
página: ~35% menos en `open_book`. El auxiliar de Suma/Compiler ocupó **~8,3–8,6
MB RSS** ocioso tras el primer render, más el `memfd` mapeado (~1,5 MB), y su
store está acotado a 32 MB. Tras un `SIGKILL`, pedir de nuevo la página
(camino `reap_children`) devolvió resultado correcto en 7,9–11,1 ms en páginas
ya cacheadas por el store del auxiliar.

### Corpus sintético en la netbook (tmpfs; medianas de 6 PDFs, ms)

| Métrica | Antes | Después |
|---|---:|---:|
| Apertura fría (`open_book`) | 137,8 | 137,4 |
| Primera página usable | 137,8 | 137,4 |
| Render tibio de página | 52,6 | 52,2 |
| Avance de página (swap con prefetch listo) | 0,45 | 0,42 |
| Retroceso de página (swap con vecino listo) | 0,32 | 0,22 |
| Ir a página lejana (`G`/goto) | 56,1 | 56,2 |
| Reabrir mismo PDF con LRU | 54,4 | 55,2 |
| Zoom 150% (primer render) | 65,7 | 66,0 |
| Zoom 200% (primer render) | 86,5 | 86,5 |
| Secuencia de 20 páginas (promedio) | 50,3 | 50,6 |
| RSS pico del harness (mediana; imágenes 42 MB) | ~17,8 MB | ~17,8 MB |

La tabla sintética muestra que las primitivas de render no cambiaron (sin
regresiones). La mejora de experiencia está en el bloqueo de UI: antes el
prefetch se sumaba a la espera de tecla (hasta 5 s en Prompt, 0,16–0,6 s en
vectores/Compiler); ahora el hilo de UI sólo paga **~1,2 ms** por pedido y el
render corre en el auxiliar. El zoom/scroll de PDF se validó en la netbook con
capturas (`pdf-100`, `pdf-125-scroll`, `pdf-150`, `pdf-200`, `pdf-200-scroll`,
`pdf-next-reset`) y las texturas midieron 403×528 → 504×660 → 604×792 →
806×1056 con scroll vertical y reset al cambiar de página.

## Memoria, HDD y compromisos

- **Memoria:** el padre suma ~1,5 MB de `memfd` mapeado por PDF abierto; el
  auxiliar ocioso ~8,5 MB y store máximo 32 MB, y se destruye al volver a la
  biblioteca, abrir otro libro, suspender o apagar. No hay hilos extra ni
  crecimiento no acotado; `reap_children` y el loop principal no acumulan
  procesos auxiliares.
- **HDD:** el patrón de lectura secuencial es el mismo que el prefetch anterior
  (el auxiliar abre el mismo PDF en sólo lectura y lee la página siguiente); no
  se agregó actividad periódica de disco ni escrituras a `/data` por el lector.
  El auxiliar se mantiene caliente entre páginas para no repetir apertura del
  PDF en cada vuelta.
- **Compromisos / límites:** la primera página de PDFs escaneados JPX sigue
  costando 4–5 s (decodificación MuPDF); si el usuario pasa de página antes de
  que termine el prefetch de una página JPX lenta, ese render explícito de la
  página destino se hace síncrono en el hilo de UI (el prefetch en segundo plano
  no bloquea la espera, pero el render pedido sí). El outline diferido puede
  costar hasta ~269 ms en el hilo de UI si la caché no existe y el usuario está
  inactivo; se posterga con cada tecla y `C` lo carga al instante.

## Validación pendiente en hardware real

- Probar con teclado físico en la build `261218-0016` el ciclo `Z`, scroll
  `↑`/`↓`, cambio de página y `Esc` sobre los PDFs reales de `/data/books`.
- Confirmar que tapa/suspensión (que ahora mata al auxiliar), reanudación y
  apagado no dejan procesos `--pdf-prefetch` huérfanos.
- Medir spindown/julios en batería con el auxiliar ocioso y con páginas JPX
  largas, y probar PDFs sincronizados nuevos (sin caché de outline todavía).

---

# Lector PDF: decodificación JPX reducida y navegación/apertura asíncronas (iteración 0.5)

Mediciones realizadas **en la HP Mini 110-1000 real** (Atom N270 1.6 GHz, 2 GB
RAM, HDD, Alpine `linux/386`), build base `261218-0016` (commit `5139be7`) y
builds de trabajo de esta iteración. Docker se usó sólo para compilar; los
harnesses, capturas y pruebas se ejecutaron por SSH en la netbook con SDL
`dummy`/`software` para las métricas sin pantalla. PDFs reales en
`/data/books` (HDD): *Prompt Engineering* (68 págs., JPX), *Suma Teológica*
(1.026 págs., 400 entradas de outline), *Compiler Design in C* (986 págs.) y
*Bruja Brunilda en la playa* (32 págs., JPX + JBIG2). También se probó un PDF
sintético rotado 90° con JPX/SMask.

## 1. Cuellos de botella confirmados

1. **Decodificación JPX a resolución completa e ignorando `l2factor` en MuPDF.**
   `source/fitz/load-jpx.c` de MuPDF 1.28.7 llama a `opj_decode()` sin
   `opj_set_decode_area()` ni reducción de resolución; en `image.c` la rama
   `FZ_IMAGE_JPX` fuerza `local_l2factor = 0`. En la netbook, decodificar a
   resolución completa las JPX de *Prompt Engineering* costaba ~3,08 s
   (imagen principal 1740×2001) + ~0,64 s (máscara JPX) por página fría;
   *Bruja Brunilda* tiene JPX de 2903×3948 (~6,0 s una sola imagen) más una
   máscara JBIG2 (~0,94 s). Reducir el tamaño del pixmap destino no cambiaba
   el costo (verificado en la iteración anterior y reconfirmado con
   `cp_reduce`).
2. **Navegación explícita bloqueando el hilo de UI.** Con el auxiliar de
   prefetch anterior, si el usuario pedía una página antes de que terminara el
   prefetch o navegaba a una página no prefetcheada, `reader_next/prev/goto`
   renderizaba de forma síncrona (hasta ~1,7 s con JPX reducida o ~5 s antes de
   `pdfjpx`), congelando teclado y cancelación.
3. **`open_book()` PDF síncrono.** Abrir *Prompt*/*Bruja* bloqueaba el hilo de
   UI 4,45 s / 17,40 s antes de `pdfjpx`; aun con JPX reducida quedaban 1,5–2,6 s
   de render síncrono antes del primer frame.
4. **Outline PDF en el hilo de UI.** El temporizador diferido podía bloquear
   ~269 ms (Suma, 400 entradas) cuando la caché no existía; el outline no se
   compartía con el proceso auxiliar.
5. **Zoom con re-render completo síncrono.** `Z` bloqueaba el hilo de UI
   mientras rasterizaba el nuevo nivel (en JPX podían ser segundos) y no
   reutilizaba niveles ya generados.
6. **Memoria de imágenes JPX decodificadas.** MuPDF decodificaba y almacenaba
   en su store las imágenes a resolución completa; en *Bruja* el HWM del
   proceso llegó a ~184–208 MB; el proceso auxiliar con store de 32 MB no
   podía retener una página completa.

## 2. Capacidades investigadas (OpenJPEG 2.5.4 / MuPDF 1.28.7)

Se verificó en la netbook, con un binario de prueba enlazado a `libopenjp2`
2.5.4 y los streams JPX extraídos de los PDFs reales:

| Imagen JPX | Completa (`cp_reduce=0`) | 1/2 (`cp_reduce=1`) | 1/4 (`cp_reduce=2`) | 1/8 (`cp_reduce=3`) | 1/16 (`cp_reduce=4`) |
|---|---:|---:|---:|---:|---:|
| Prompt mask 1740×2001 | 643 ms | 217 ms | 86 ms | 46 ms | 32 ms |
| Prompt main 1740×2001 (3 comp.) | 3082 ms | 932 ms | 286 ms | 140 ms | 96 ms |
| Bruja 2903×3948 (3 comp.) | 6005 ms | 1343 ms | 367 ms | 126 ms | 61 ms |

Conclusiones:
- `opj_dparameters_t.cp_reduce` funciona muy bien: 1/4 tarda ~10× menos y
  1/8 ~40× menos. MuPDF no expone ese control (su `fz_load_jpx()` no recibe
  `l2factor`), por lo que se implementó un camino propio con OpenJPEG.
- `opj_set_decode_area()` (ROI/tiles) y `opj_set_decoded_resolution_factor()`
  existen en OpenJPEG, pero las páginas escaneadas son una sola imagen de
  página completa en un único tile y se necesita toda la vista: reducir la
  resolución (`cp_reduce`) es la herramienta adecuada; ROI no aporta acá.
- MuPDF **sí** respeta `l2factor` para JPEG y para máscaras JBIG2 al pedir
  `fz_get_pixmap_from_image` con una `ctm` destino reducida; para JPX no.
  En JBIG2 el decodificador sigue trabajando a resolución completa, pero la
  salida se subsamplea durante la lectura y se evita el pixmap gigante y el
  `fz_scale_pixmap()` posterior (~290 ms y ~11 MB menos por máscara).
- Se descartaron: display lists (ya rechazadas en la iteración anterior),
  cambios de tamaño destino sin `cp_reduce`, y decodificación por bandas/ROI.

## 3. Cambios implementados

- **`src/pdfjpx.c` + `src/pdfjpx.h`:** `fz_device` envoltorio que reenvía todo
  al draw device interno y en `fill_image` intercepta imágenes `/JPXDecode`.
  Calcula `cp_reduce` según el tamaño real en píxeles de la imagen en el
  dispositivo (`ctm` ya transformada por zoom) con margen 0,8; decodifica con
  OpenJPEG a memoria (stream de callbacks), convierte componentes 8-bit a un
  `fz_pixmap` con el colorspace original, decodifica máscaras JPX igual o pide
  máscaras no-JPX a MuPDF con `l2factor` equivalente, combina color+máscara con
  `fz_new_pixmap_from_color_and_mask()` y entrega un `fz_image` al draw device.
  Cualquier variante no soportada (CMYK/SYCC, submuestreo, 1/16 bpc, alpha
  interno, decode/colorkey, máscara rara) devuelve `NULL` y MuPDF dibuja la
  imagen original: nunca se rompe la corrección visual. Caché LRU de 4
  imágenes reducidas por `fz_context` (App y auxiliar), acotada, con claves
  `fz_image*` + `reduce`.
- **Apertura/navegación/zoom asíncronos en el proceso auxiliar:** el auxiliar
  persistente (`notbook --pdf-prefetch`) acepta `"página zoom\n"` (hasta zoom
  200%, `memfd` ampliado para 1400×1056×4 + 100 KB de outline) y `outline\n`.
  `open_book()` PDF abre el documento, cuenta páginas y delega el primer frame
  al auxiliar; devuelve el control en **3,6–31 ms** y dibuja un estado
  “Cargando página…” liviano. `reader_goto/next/prev` y `pdf_cycle_zoom()` usan
  el mismo mecanismo con estado `pending_page/pending_zoom`: si el pedido
  explícito coincide con el prefetch en curso se promueve (no se duplica); si
  no, se mata al auxiliar con `SIGKILL` y se lanza el nuevo pedido, sin encolar
  renders obsoletos. `pdf_commit_pending()` instala la textura, mueve la página
  anterior a vecina cuando corresponde, guarda progreso y recién ahí la página
  pedida queda visible. `input_wait()` agrega el pipe de resultado al `poll()`
  y se llama a `pdf_worker_poll()` antes de procesar teclas para no descartar
  un prefetch que terminó junto con la tecla.
- **Transición de zoom con raster temporal y caché acotada:** al pulsar `Z` se
  actualiza el zoom lógico y se muestra inmediatamente el raster anterior
  escalado (preview) mientras el auxiliar genera el nuevo; 4 slots de textura
  por página (100/125/150/200) permiten volver a un nivel ya visto sin
  re-renderizar. Al cambiar de página se libera la caché de zoom. No hay
  texturas sin tope.
- **Outline asíncrono:** en la primera apertura PDF sin caché, el loop pide
  `outline` al auxiliar; el auxiliar serializa `página<TAB>profundidad<TAB>título`
  en el `memfd` y el loop aplica/cachea el resultado (`pdf-v1`) sin bloquear
  entrada. `C` sigue cargando síncrono si se pide antes; el temporizador de
  respaldo queda sólo para snapshots/entornos sin fds de entrada.
- **`pdf_commit_pending` y estados:** la página visible/no visible se separa
  de la página pedida; `save_progress()` sólo se llama al committed visible;
  `Esc`/biblioteca/suspensión/apagado cancelan el pedido y matan al auxiliar.
- **Build:** `Dockerfile` y `Dockerfile.dev` agregan `openjpeg-dev` (sólo
  build); `scripts/build-iso.sh` y `scripts/preview-inner.sh` compilan
  `pdfjpx.c` y enlazan `libopenjp2` (runtime ya provisto por `mupdf-libs`).

## 4. Mediciones antes / después en la HP Mini real

Build base: `261218-0016` (`5139be7`). Build nuevo: código de esta iteración, compilado y desplegado en la HP Mini como build `261218-0150` (commit `e71c493`) y verificado arrancando con la app leyendo un PDF real (`Bruja Brunilda. Tontorrona`) y el auxiliar persistente ocioso (~12,4 MB RSS, `sleeping`).
Los tiempos “request” son sólo el costo del hilo de UI al encolar; **no** son
el tiempo de render. “Visible” es el tiempo hasta que la textura pedida se
muestra en pantalla.

### Apertura / primera página usable

| PDF | Base `open_book` (bloqueante) | Nuevo request UI | Nuevo hasta primera página visible | Total nuevo | Auxiliar RSS inicial |
|---|---:|---:|---:|---:|---:|
| Prompt Engineering (JPX) | 4453.8 ms | 3.6 ms | 1560.8 ms | **1564.4 ms** | 12.0 MB |
| Suma Teológica | 246.3 ms | 7.6 ms | 268.0 ms | 275.6 ms | 9.5 MB |
| Compiler Design in C | 343.7 ms | 31.6 ms | 369.9 ms | 401.5 ms | 11.4 MB |
| Bruja Brunilda (JPX 2903×3948) | 17398.1 ms | 9.0 ms | 2556.2 ms | **2565.2 ms** | 10.3 MB |

Prompt/Bruja aceleran 2,8×/6,8× por `pdfjpx`; Suma/Compiler pagan ~25–58 ms
de arranque del auxiliar (fork/exec + abrir el doc en el hijo) a cambio de que
la UI quede libre de entrada desde los primeros ~8–32 ms.

### Render frío / navegación explícita (página 2; pedido antes de que termine el prefetch)

| PDF | Base render frío síncrono | Nuevo handler de tecla | Nuevo visible desde la tecla | Base + prefetch bloqueante | Nota |
|---|---:|---:|---:|---:|---|
| Prompt Engineering | 5015.2 ms | 0.02 ms | 1727.1 ms (con auxiliar ya 30 ms adelantado) | 5007.9 ms prefetch síncrono | JPX reducida + auxiliar |
| Suma Teológica | 4.2 ms (pág. 2) / 108.9 ms (goto lejano) | 0.03 ms (goto 0.06 ms) | 4.3 ms (pág. 2) / 116.7 ms (goto pág. 3) | 5.6 ms prefetch | el auxiliar queda caliente |
| Compiler Design | 4.5 ms | 0.02 ms | 5.3 ms | 5.8 ms prefetch | |
| Bruja Brunilda | 16123.7 ms | 0.02 ms | 2594.4 ms | prefetch síncrono anterior | JPX + máscara reducidas |

Navegación rápida (3 `→` seguidos durante render): handlers de **~0,02–4,9
ms** cada uno; se cancelan los pedidos obsoletos y la página final pedida
queda visible (Suma: 291 ms; Prompt: 247 ms; no se renderizan páginas
intermedias descartadas). `Esc` durante el pendiente vuelve a la biblioteca
sin esperar al render.

### Render tibio / zoom

| PDF | Warm re-render página actual (base → nuevo) | Zoom 125 agudo (preview UI) | Zoom 150 agudo | Zoom 200 agudo | Volver a 100 cacheado |
|---|---:|---:|---:|---:|---:|
| Prompt Engineering | 126 → 151 ms | 236 ms (0.06 ms) | 324 ms (0.08 ms) | 3072 ms (0.09 ms; `cp_reduce=1`) | **0 ms** (0.02 ms) |
| Suma Teológica | 3.2 → 3.3 ms | 14.5 ms (0.06 ms) | 19.1 ms (0.09 ms) | 34.0 ms (0.08 ms) | **0 ms** (0.02 ms) |
| Compiler Design | 3.6 → 3.7 ms | 15.2 ms (0.05 ms) | 22.8 ms (0.08 ms) | 38.9 ms (0.08 ms) | **0 ms** (0.02 ms) |
| Bruja Brunilda | 238 → 282 ms | 1202 ms (0.05 ms) | 466 ms (0.09 ms) | 2010 ms (0.09 ms) | **0 ms** (0.02 ms) |

En todos los zooms el raster anterior escalado se ve en el siguiente frame
(<50 ms) aunque el render nítido del auxiliar tarde; sólo zoom 200% de JPX
grande sigue costando ~2–3 s para la versión nítida (mitigado por preview y
caché de slots; no se bajó más la resolución para no perder detalle a 200%).
`Bruja` tiene un pequeño costo extra (+44 ms) al re-renderizar la misma
página en el proceso principal por el escalado del raster reducido; la
navegación normal usa texturas prefetcheadas y no lo paga.

### Outline PDF (caché vacía)

| PDF | Base carga síncrona (temporizador) | Nuevo request UI | Nuevo outline aplicado en fondo |
|---|---:|---:|---:|
| Suma Teológica (400 entradas) | ~269 ms bloqueando UI | 0.63 ms | 133.3 ms (en auxiliar) |
| Prompt Engineering (45 entradas) | ~38 ms | 0.05 ms | 14.1 ms |
| Bruja Brunilda (0 entradas) | — | 0.05 ms | 2.9 ms |

### Validación visual / rotación

- `Prompt` página 2 y `Bruja` página 4 comparadas base vs nuevo a 408×528 /
  385×528: diferencia media **1,89 / 1,57 niveles** de 255 (máx. 70/56 en
  bordes por remuestreo; 0,23%/0,76% de píxeles >32). Sin artefactos
  estructurales.
- PDF sintético con página `/Rotate 90` y JPX/SMask: salida idéntica
  (`max diff 0`) y dimensiones correctas 683×528.
- Capturas `--shot` de zoom/scroll en la netbook (`pdf-100`, `pdf-125`,
  `pdf-125-scroll`, `pdf-150`, `pdf-200`, `pdf-200-scroll`, `pdf-next-reset`)
  siguen funcionando; también se validó `Draw`/snapshot síncrono en snapshot.

## 5. Memoria, auxiliar y HDD

- **Padre:** RSS ~11,5–12,2 MB en harness (sin SDL/llvmpipe) al abrir PDF;
  texturas SDL de página+vecinas+spare y caché de zoom de 4 slots (máx.
  ~7,6 MB típico en retrato); el `memfd` virtual es ~6 MB pero sólo se tocan
  las páginas del pixmap actual (~1,5 MB a 100%, ~3,5 MB a 200%).
- **Auxiliar:** RSS inicial ~9,5–12 MB; store MuPDF acotado 32 MB; caché JPX
  de 4 imágenes acotada; un solo proceso por PDF abierto, bloqueado en
  `read()` del pipe cuando está ocioso (sin CPU periódica). Se mata con
  `SIGKILL` al volver a la biblioteca, abrir otro libro, suspender, apagar,
  salir o reemplazar un render en curso. Se verificó que no quedan procesos
  `--pdf-prefetch` huérfanos tras los harness.
- **Memoria JPX:** HWM del harness en Prompt bajó de ~67–84 MB a ~32 MB; en
  Bruja de ~184–208 MB a ~21–28 MB (el auxiliar tiene el suyo, ~10 MB).
- **HDD:** mismo patrón de lectura secuencial de páginas; el auxiliar abre el
  mismo PDF en sólo lectura y queda caliente. No se agregaron escrituras
  periódicas ni a `/data`; la caché de outline se guarda igual que antes sólo
  cuando hace falta. Cancelar un render y relanzar el auxiliar reabre el PDF
  (páginas ya en page cache del kernel; costo de inicio/acceso reflectado en
  los tiempos de cancelación/reemplazo).

## 6. Compromisos, límites y validación pendiente

- `pdfjpx` no cubre JPX CMYK/SYCC/submuestreadas/alpha interno: cae al camino
  original de MuPDF (correcto pero lento); se podría extender si aparecen PDFs
  reales así.
- Primer página de Suma/Compiler tarda ~25–58 ms más en verse que antes
  (arranque del auxiliar), pero la UI ya responde a los ~8–32 ms y no se
  congela; en Prompt/Bruja la primera página es 2,8–6,8× más rápida.
- Zoom 200% de JPX grande aún tarda ~2–3 s para nitidez final (preview
  inmediato, input libre); una futura versión podría mostrar primero
  `cp_reduce=2` y refinarse en segundo plano si se acepta doble textura.
- El auxiliar mata su contexto al cancelar un render en curso (SIGKILL): el
  siguiente pedido paga arranque/decodificación fría; se priorizó cancelación
  instantánea sobre conservar caché.
- Falta probar con teclado físico la build final desplegada (zoom/scroll,
  navegación durante “Cargando página”, `Esc`, `G`, `C`), tapa/suspensión y
  reanudación con auxiliar activo/ocioso, apagado y ausencia de huérfanos en
  la HP Mini, y medición de batería/spindown con el auxiliar en reposo.

# Estabilización del lector PDF, ciclo de vida y splash (iteración 0.6)

Build final compilado, desplegado y medido en la HP Mini real: **`261218-1341`** (ISO `out/notbook-x86-20261218.iso`, squashfs `047877ec…`, initramfs `edc545a6…`). Los harness de rendimiento se compilaron contra las fuentes finales y corrieron en la netbook con `SDL_VIDEODRIVER=dummy`/`SDL_RENDER_DRIVER=software` (métricas sin pantalla). El teclado se probó con un dispositivo `uinput` real de Linux; la confirmación de teclas físicas sigue siendo una prueba manual pendiente.

## 1. Correcciones de ciclo de vida y JPX

- **Auxiliar PDF:** el hijo instala `PR_SET_PDEATHSIG(SIGKILL)`; el padre ignora `SIGPIPE` y escribe comandos con `pdf_write_cmd()`. La respuesta compartida se valida estrictamente (magic, tipo, `w/h/stride/zoom`, página dentro del rango, tope de píxeles); un resultado inválido, desconocido o de otro pedido descarta al auxiliar y llama a `pdf_recover_pending()`: render síncrono de respaldo si la página destino aún no está visible, o se conserva la página anterior con aviso. Un fallo de outline cae a `load_outline()`. Un resultado asíncrono obsoleto no pisa la página visible; `save_progress()` se llama sólo al confirmar la página/zoom realmente mostrados. `Esc`, cambio de libro, biblioteca, suspensión y apagado cancelan y matan al auxiliar.
- **Caché de documentos:** se conserva `outline_loaded` al reutilizar un documento de la LRU (evita pedir un outline ya resuelto y marca correctamente el capítulo). `suspend` durante una apertura pendiente restaura o vuelve a pedir la página al reanudar.
- **JPX/OpenJPEG (`src/pdfjpx.c`):** liberación de `opj_image/stream/codec` también ante excepciones MuPDF; validación de `w/h/prec/WinX0` y del producto de dimensiones; rechazo de espacios de color indexados y de máscaras que no sean de un componente; la máscara de MuPDF puede venir con `colorspace == NULL` y `n=1` (caso de la máscara JBIG2 de Bruja) y se acepta; si trae colorspace se exige gris. Se mantiene el envoltorio `fz_device` original de MuPDF (draw device identidad + `fz_run_page` con la matriz de página) para que los caminos de respaldo no cambien el muestreo.
- **Splash (`notbook-splash-ctl`, `notbook-start`, `src/main.c`):** ver sección 4. El splash ya no se cierra en `notbook-start` antes de esperar datos ni durante la inicialización de MuPDF/fuentes.

## 2. Suite JPX sintética (Docker linux/386 + OpenJPEG/MuPDF, comparada contra base sin `pdfjpx`)

Se generaron 12 páginas (640×480 salvo indicación) más una página con `/Rotate 90` y JPX/SMask:
RGB, gris, RGB+máscara JPX, dimensiones impares 333×77, rotación 90°, SYCC, CMYK, gris 16 bits, Decode array, ColorKey, submuestreada, alpha interno. Todas completaron sin crash ni excepciones; la página rotada mide 683×528. Diferencia de píxeles (0–255) contra el render MuPDF de base:

| Variante | Dimensiones | Media | Máx. | Píxeles >32 |
|---|---:|---:|---:|---:|
| RGB | 408×528 | 0,396 | 255 | 0,346 % |
| Gris | 408×528 | 0,311 | 255 | 0,148 % |
| RGB + máscara JPX | 408×528 | 1,244 | 253 | 1,324 % |
| Dimensiones impares | 700×373 | 0,000 | 0 | 0 % |
| Rotada 90° (junto a la de 640×480) | 683×528 | 0,266 | 59 | 0,289 % |
| SYCC | 408×528 | 0,410 | 255 | 0,348 % |
| CMYK | 408×528 | 0,067 | 105 | 0,062 % |
| Gris 16 bits | 408×528 | 0,080 | 255 | 0,054 % |
| Decode array | 408×528 | 0,272 | 254 | 0,263 % |
| ColorKey | 408×528 | 0,329 | 255 | 0,293 % |
| Submuestreada | 408×528 | 0,326 | 255 | 0,257 % |
| Alpha interno | 408×528 | 0,152 | 253 | 0,134 % |
| Página real Bruja 2903×3948 + máscara, `/Rotate 90` | 683×528 | 4,487 | 78 | 0,339 % |

Las diferencias se concentran en bordes de remuestreo (≤1,4 % de píxeles >32); no se observaron artefactos estructurales ni páginas en blanco. Las dimensiones impares coinciden exactamente.

## 3. Ciclo de vida del auxiliar en la HP Mini (fuentes finales, build 1341)

Harness `life_test` (SDL dummy/software, `RUN_DIR` temporal, libros reales de `/data/books`, proceso relanzado y sin estado previo):

| Prueba | Resultado final |
|---|---|
| Abrir Suma y volver a biblioteca | `ok=1`, página 1, textura 340×528; auxiliar terminado al volver |
| Matar auxiliar durante pedido explícito a pág. 501 | recuperación síncrona en **562,5 ms**, página 501 visible, auxiliar muerto/reemplazado |
| Matar auxiliar durante prefetch | trabajo limpiado (`job_active=0`), sin huérfanos; siguiente navegación a pág. 503 OK |
| Matar auxiliar inmediatamente tras abrir PDF | respaldo síncrono en **2.127 ms**, página 1/408×528 |
| Matar auxiliar ocioso y pedir la página siguiente | se relanza (`newpid=4370`), página visible |
| `C` con outline pendiente | modal de capítulos abre con 400 entradas; sin bloqueo |
| Cambiar de libro con pedido pendiente | nueva apertura en pág. 1, 403×528, auxiliar nuevo |
| Ciclo de 8 aperturas/cierres de EPUB/PDF | RSS **17,50 → 15,77 MB**, sin auxiliares residuales |
| Restaurar progreso | guardado 43 → restaurado 43 |

En la ejecución limpia final de la app en la netbook (libro EPUB `Learning LangChain`, reposo): **0 jiffies de CPU en 10 s**, sin cambios en `/proc/diskstats`, RSS 114,2 MB, `MemAvailable` 1,88 GB, sin proceso `--pdf-prefetch` (el libro abierto es EPUB). No quedaron huérfanos tras las pruebas.

## 4. Splash y entrega a la app en arranque frío (HP Mini, build 1341)

Log de arranque real (`/var/log/notbook.log`, reloj monotónico de `/proc/uptime`/app):

| Evento | Uptime |
|---|---:|
| Servicio `notbook-splash` lanza ctl; `modprobe -q i915` temprano | 5,17 s |
| `card0` listo tras cargar i915 | 9,29 s |
| `plymouthd` propio iniciado (reemplaza al del plugin OpenRC) | 9,69 s |
| `notbook` arranca (splash sigue visible) | 17,53 s |
| Termina precarga Mesa/LLVM/gallium | 24,03 s (**6,40 s**, tapado por splash) |
| Se pide cerrar splash (`quit --retain-splash` + liberación rápida) | 24,12 s |
| DRM libre para `init_sdl` | 24,26 s (**244 ms** desde el pedido) |
| `SDL_Init` / ventana / renderer | 75 / 528 / 91 ms |
| `display-ready` (primer frame de contenido real presentado) | 27,25 s |

El splash permanece visible aproximadamente **9,7 → 24,1 s (14,4 s)**, frente a ~3,7 s del arranque anterior sin estas técnicas y ~1,2–4 s de las variantes intermedias. La precarga secuencial de `libLLVM.so.*` y `libgallium-*.so` elimina el hueco negro de ~4,4 s de la primera inicialización fría de Mesa/EGL (sin precarga, `SDL_CreateWindow` midió 4.472 ms; con precarga, 528 ms). Entre liberar el splash y el primer diálogo/ventana de la app queda un hueco de ~0,5–0,6 s (SDL toma el DRM en su inicialización y no puede compartirlo con Plymouth); en reanudación de lector el diálogo de apertura aparece ahí y la página del PDF queda lista a los ~3 s (p. ej. 27,25 s). El splash no puede permanecer literalmente hasta que el lector pinta la página porque SDL KMSDRM necesita el DRM antes; sí cubre esperas de OpenRC, montaje de `/data`, apertura MuPDF, fuentes y la precarga fría de Mesa. `/run/notbook-display-ready` sólo se crea con contenido real (biblioteca o lector con página resuelta) y `notbook-start` relanza el splash si la app sale antes. El primer `present` KMSDRM se duplica para activar el scanout.

## 5. Entrada por teclado (ruta evdev completa con `uinput`)

Se cargó `uinput.ko` y se creó un teclado virtual Linux (`/dev/uinput`), reiniciando la app para que abriera su `/dev/input/event10`; las teclas se inyectaron por el subsistema input, no por llamadas internas. La app las recibió por `poll()`/SDL y guardó progreso:

- `→ →`: página 74 → 76 → 78 del EPUB abierto.
- `← ← ← ←`: página 78 → 74 (progreso restaurado al valor inicial).
- El dispositivo virtual se destruyó y la app se reinició limpia; no quedaron descriptores colgados ni procesos extra.

No se pudo inyectar texto SDL (`G` + dígitos + Enter) con el teclado virtual (SDL no generó `SDL_TEXTINPUT` para ese dispositivo sintético), así que `G`/`C` y el teclado físico de la HP Mini (incluido zoom/scroll PDF y `Esc`) quedan como **prueba manual física pendiente**. El informe no los declara como probados físicamente.

## 6. Rendimiento final del lector PDF

Harness `nav_probe` con las fuentes finales, libros reales de `/data/books` (mismo método que la iteración 0.5): tiempos de manejador de tecla ~0,02–0,1 ms; el resto es tiempo hasta textura visible. Valores representativos (ms):

| PDF | 1.ª página visible | Siguiente desde tecla | Zoom 125 / 150 / 200 visible | Outline | Goto explícito | Ráfaga final |
|---|---:|---:|---:|---:|---:|---:|
| Prompt Engineering (JPX) | 1563 | 1685 | 236 / 324 / 3070 | 12 ms | — | 248 |
| Suma Teológica | 268 | 4,3 | 15 / 19 / 34 | 133 ms | 117 ms | 292 |
| Compiler Design in C | 370 | 4,9 | 15 / 23 / 38 | — | — | — |
| Bruja Brunilda en la playa (JPX+JBIG2) | 2559–2669 | 2215 | 1199 / 463 / 2004 | 2,9 ms | — | — |

RSS del padre en harness 10–13 MB; auxiliar 10–12 MB; sin auxiliares ociosos al terminar cada caso. Bruja volvió a ~2,6 s tras aceptar máscaras MuPDF sin colorspace (`n=1`) y mantener el envoltorio original.

Corpus sintético final (mismas 6 páginas que la iteración 0.5; esta corrida tuvo el equipo ~1,5× más lento en forma global —el escaneo base midió 171 ms frente a 110 ms de la corrida anterior—, así que los absolutos no son comparables entre arranques; se registran los medidos):

| PDF | Cold open | Warm render | Seq20 avg | Reabrir LRU | RSS |
|---|---:|---:|---:|---:|---:|
| text-small | 207 ms | 83 ms | 77 ms | 89 ms | 18,0 MB |
| text-large | 256 ms | 97 ms | 97 ms | 101 ms | 18,0 MB |
| image-heavy | 117 ms | 77 ms | 96 ms | 85 ms | 22,1 MB |
| vector-complex | 256 ms | 218 ms | 211 ms | 227 ms | 17,8 MB |
| mixed-sizes-rot | 62 ms | 22 ms | 34 ms | 29 ms | 17,7 MB |
| single-page | 179 ms | 59 ms | — | 68 ms | 17,9 MB |

Los cambios de estabilización/splash no agregan trabajo periódico en reposo; el único costo nuevo de arranque es la lectura secuencial de ~240 MB de Mesa/LLVM a page cache (≈6,4 s en la HP Mini, cubierta por el splash) y el `modprobe i915` temprano (~4,4 s, adelanta `card0` ~2 s y compite con el I/O de arranque; el tiempo total hasta contenido quedó ~3–5 s por encima de la variante sin i915 temprano). Memoria: ~240 MB de page cache reclamable, sin presión con 2 GB (disponible 1,88 GB en reposo).

## 7. Pendientes manuales reales

- Confirmación con teclado físico de la HP Mini: `Z`/flechas en PDF, `G`, `C`, `Esc`, cambio de tema/fuente (`T`, `,`, `.`) y combinaciones durante “Cargando página”.
- Tapa/suspensión/reanudación con auxiliar activo y ocioso, apagado (`Q`), y ausencia de huérfanos tras reanudar.
- Medición de consumo/spindown en batería con el auxiliar ocioso y con páginas JPX largas.

---

# Optimización de autonomía con WiFi siempre encendida (iteración 0.7)

Build final: **`notbook 0.4` (`261218-1631`)**, desplegado y arrancado en la HP Mini real (incluye el build `261218-1531` medido en batería más el ajuste de brillo inicial); rootfs `e8f3d0ae…`, initramfs `c68a08ec…` (ISO `out/notbook-x86-20261218.iso`). Backup del sistema anterior en `/data/.notbook-backup-261218-1341` (no toca `/data`). Se validó además el arranque en frío **en batería** con `261218-1631`: WiFi conectó sola, LED `connected`, `ondemand`, sin módulos `snd*` y disco en política de batería.

## Alcance y medición de batería

La HP Mini se inspeccionó y midió **por SSH en hardware real** (Atom N270, 2 GB, ST9160314AS, BCM4312, 945GM, Alpine `linux/386`). El baseline de CPU/pantalla/audio/WiFi se tomó con el build `261218-1341` enchufado a AC. El build final `261218-1531` también se midió con AC para los proxies de consumo; **después el usuario desenchufó el equipo** y se midió descarga real de batería en batería durante ~17 min con el build final (WiFi siempre encendida). No se pudo medir el baseline de descarga con el build viejo porque el equipo sólo se desenchufó después de desplegar el build final; por eso hay **descarga real “después”** y un **baseline de proxies medido con AC**, sin números de descarga “antes”.

Método de batería usado: `BAT1` expone sólo `charge_now`/`charge_full`/`voltage_now` (`charge_full=1.993.000 µAh`, `charge_full_design=2.550.000 µAh`, sin `power_now`/`current_now` legibles), con cuantización de ~1 mAh; el gauge además mantiene 100%/carga llena durante los primeros ~8 min y luego actualiza. Se muestreó cada 10 s y se calculó `I = -Δcharge_now / Δt`, `P = I * voltaje_medio`, con `charge_now` en µAh, `voltaje` en V y `Δt` en horas.

## Hardware y estado inicial (baseline, build `261218-1341`, AC)

- **CPU:** `acpi-cpufreq` con 800/1067/1333/1600 MHz, gobernador `schedutil`; CPU idle ~99,8%; 30 s ociosos en cpu0: **57,4% del tiempo a 1,6 GHz**, 32,1% a 800 MHz, 10,4% a 1067 MHz (`time_in_state`). C-states `intel_idle` C1E/C2/C4 (C4 es el dominante).
- **App/daemons:** app 0 jiffies en 30 s; sin embargo `poll()` de la app no tenía aviso por HUP de dispositivos de entrada (un dispositivo eliminado podía dejarlo girando al 100%; ver cambios).
- **Disco:** 0 sectores leídos/escritos en 30 s ociosos; APM AC `-B 254 -S 0`; batería `-B 127 -S 12` ya validado antes en hardware.
- **Pantalla:** `intel_backlight` max `3984375`, brillo guardado 15% = `597656`, `bl_power=0`; **no había atenuación/apagado por inactividad** (retroiluminación siempre encendida).
- **WiFi:** `b43`/BCM4312 asociado, LED `b43-phy0::radio` con `trigger=phy0radio` y `brightness=255`; `iw dev wlan0 set power_save on` devuelve **`-95 Not supported`** (b43 no expone PSM por nl80211); `wpa_supplicant` activo, `udhcpc` one-shot (`-n -q`, sin renovación continua); al arrancar/desenchufar en batería la política anterior apagaba la WiFi.
- **Audio:** `snd_hda_intel` cargado con `power_save=0`, controlador/códec HDA activos (`0000:00:1b.0`, IRQ 24), aunque el producto no usa audio.
- **Libros:** `biblioteca: 53 libros (0 desde squashfs)` — 22 libros incluidos con contenido idéntico en `/data/books` no coincidían en mtime, así que se leían desde `/data` en vez de SquashFS, y la búsqueda de cachés prefería `/data/state/cache` antes de `/usr/share/notbook/cache`.
- **Sueño:** `/sys/power/mem_sleep` = `[deep]`, `/sys/power/state` incluye `mem`; alarma RTC disponible (`rtcwake`).

## Cambios implementados

1. **Gobernador CPU `ondemand`** (`overlay/usr/local/bin/notbook-powertune`, servicio `notbook-powertune` en boot): ambos CPUs pasan de `schedutil` a `ondemand`. Medición real de `time_in_state` en 30 s ociosos: **99,1% a 800 MHz, 0,6% a 1067 MHz, 0,1% a 1333 MHz, 0,23% a 1600 MHz** (antes 32% a 800 MHz / 57% a 1,6 GHz).
2. **Audio HDA deshabilitado** (`overlay/etc/modprobe.d/notbook-power.conf`): blacklist de `snd_hda_intel` y `snd_hda_codec_idt` (el producto no tiene audio). Verificado tras el boot final: no se cargan módulos `snd*`, desaparece la IRQ 24; `power_save=1` queda como opción si se carga manualmente.
3. **Pantalla por inactividad y brillo inicial** (`src/main.c`, `overlay/usr/local/bin/notbook-brightness`): a los 60 s sin teclas atenúa al 35% del brillo configurado (mín. 5%) y a los 300 s apaga la retroiluminación con `bl_power=4`. La primera tecla despierta y se consume (no pasa de página ni escribe texto); la reanudación por tapa/`SIGUSR1` también restaura brillo. Sin timers periódicos: sólo dos deadlines únicos en `poll()`.
   **Brillo inicial:** si el usuario nunca ajustó el brillo (no existe `/run/notbook/brightness`), el default es **15% con AC y 5% en batería**, calculado al arrancar (y por `notbook-brightness` si se usa una tecla física); no se persiste como si fuera una elección del usuario. En cuanto el usuario lo ajusta (teclas `[`/`]`/`-`/`+` o `notbook-brightness`), se guarda en `/run/notbook/brightness` (y se vuelca a `/data/state/brightness`) y ese valor manda siempre, en AC o batería, sin volver a tocarse. Probado con script aislado: sin archivo aplica 15% (AC) / 5% (batería) sin crear el archivo; con archivo de usuario 42% aplica 42% en ambos estados.
4. **Loop event-driven y robusto** (`src/main.c`):
   - inotify sobre `/data/books` y `/run/notbook` (sello `/run/notbook/usb-imported`) en lugar del `stat()` cada 5 s; netlink route (`RTMGRP_LINK|RTMGRP_IPV4_IFADDR`) para IP/enlace en lugar de esperar el sondeo de batería; timeout base 30 s.
   - Si un fd de `/dev/input/event*` devuelve `POLLHUP/POLLERR/POLLNVAL` o `ENODEV/EIO` (teclado USB desconectado, `uinput` destruido) se cierra y elimina de la lista: evita busy loop al 100% (detectado durante la prueba de teclado virtual).
5. **WiFi siempre encendida** (`overlay/usr/local/bin/notbook-wifi`, `notbook-sync`, `notbook-data-mount`, `src/main.c`, `overlay/etc/modprobe.d/notbook-wifi.conf`):
   - `b43` ya no está blacklisteado; se carga al arrancar.
   - Al arrancar (con AC **o batería**) la app conecta las redes guardadas; se eliminó el apagado automático al arrancar en batería y al desenchufar. `notbook-sync` reutiliza la conexión y tampoco apaga la WiFi al terminar en batería. El apagado explícito (`W → Apagar WiFi`/botón físico) sigue siendo soft-off ámbar.
   - **DHCP persistente:** `udhcpc -f -p /run/notbook/udhcpc.pid` queda corriendo y renueva el lease; `wpa_supplicant` sigue reintentando si se pierde el AP. Con `NOTBOOK_WIFI_PERSIST=1` (arranque/botón) si el AP no está disponible al inicio, ambos quedan reintentando en segundo plano sin abrir modal ni apagar la radio; la app muestra “WiFi sin conexión; reintentando…”.
   - **Suspensión/reanudación:** `notbook-power` y `suspend_now()` llaman a `notbook-wifi resume` al volver; re-habilita la interfaz, reinicia `wpa_supplicant`/`udhcpc` sólo si faltan, y `notbook-power` envía `SIGUSR1` a la app para despertar pantalla/estado. No se desconecta WiFi antes de suspender.
6. **LED WiFi event-driven** (`src/wifiled.c`, servicio `notbook-wifiled` en default): daemon C independiente del lector; escucha netlink route, `/dev/rfkill`, uevent e inotify (`/run/notbook`, `/sys/class/leds|net|rfkill`), toma siempre `trigger=none` y es el único que escribe `brightness`. Ver mapeo abajo. En estados fijos duerme en `poll()` indefinido (0 wakeups medidos en reposo); en `connecting`/`not_connected` despierta sólo para alternar el LED.
7. **Libros incluidos desde SquashFS y caché preferente** (`src/main.c`): se acepta coincidencia por sha256 del índice cacheado contra `/usr/share/notbook/index.tsv` aunque el mtime difiera; `find_cache_file()` busca `/run/notbook/cache`, `/usr/share/notbook/cache` y recién luego `/data/state/cache`. Boot final: **`biblioteca: 53 libros (22 desde squashfs)`** (antes 0).
8. **Limpieza de servicios/scripts:** `notbook-wifi-off` quedó como no-op de compatibilidad (el apagado al arrancar ya no existe); los scripts de WiFi ya no escriben triggers del LED; `notbook-sync` mantiene los daemons de red al terminar.

## Mediciones después (hardware real, build `261218-1531`, AC)

Muestra ociosa de 30 s con la pantalla atenuada/sin teclas, app en lector, WiFi conectado estable, y el listener SSH de diagnóstico detenido temporalmente para excluir sondeos repetidos del host de pruebas sobre el puerto 22 (el sondeo externo generaba tráfico/CPU de red ajenos al producto; el listener se restaura automáticamente):

| Métrica | Baseline (`261218-1341`) | Después (`261218-1531`) |
|---|---:|---:|
| Gobernador CPU | `schedutil` | `ondemand` (ambos CPUs) |
| Residencia ociosa a 1,6 GHz (cpu0, 30 s) | **57,4%** | **0,23%** |
| Residencia ociosa a 800 MHz (cpu0, 30 s) | 32,1% | **99,1%** |
| CPU total ocupada (30 s, 2 hilos) | ~0,15% | ~0,15% (99,8% idle) |
| App `utime+stime` / cambios de contexto | 0 jiffies / ~0–10 en 30 s | 1 tick (~10 ms) / ~10 en 30 s |
| `notbook-wifiled` en reposo | n/a | 0 ticks, **0 cambios de contexto** |
| `notbook-evmon` en reposo | 0 ticks | 0 ticks, 0 cambios de contexto |
| Disco (`/proc/diskstats`, 30 s) | 0 sectores | **0 sectores** (sin I/O en reposo) |
| Red ociosa (`wlan0`, 30 s) | ~9,2 KB RX / 148 B TX | ~5,9 KB RX / 688 B TX (tráfico de fondo LAN) |
| Módulos/IRQ audio | HDA cargado, IRQ 24, activo | sin `snd*`, sin IRQ 24 |
| Libros desde SquashFS | 0 de 22 | **22 de 22** |
| LED conectado | `phy0radio` / 255 | `trigger=none` / 255 fijo, estado `connected` |
| Pantalla inactiva | sin atenuar/apagar | 5% a los 60 s, `bl_power=4` a los 300 s |

Pruebas funcionales reales adicionales:

- **LED:** conectado = `state=connected`, `brightness=255` estable; `notbook-wifi disconnect` → `connecting` y muestreo de `brightness` 255/0 cada ~300 ms; a los 8 s → `not_connected` con alternancia cada ~900 ms; reconexión → `connected`; `notbook-wifi off` → `disabled`, `brightness=0` fijo; `connect` → `connected`; `resume` tras matar `wpa_supplicant`+`udhcpc` → procesos reiniciados, IP y estado `connected`.
- **Reconexión:** bajar/subir `wlan0` (`ip link set wlan0 down/up`) → la app pasa a `connecting` y vuelve sola a `connected` en ~2 s conservando `wpa_supplicant`/`udhcpc` e IP.
- **Suspensión/reanudación:** alarma RTC de 18 s + `notbook-power suspend`; `/sys/kernel/debug/suspend_stats` **`success: 1, fail: 0`**; uptime +21,48 s, IP `192.168.1.121`, LED `connected` 255, `wpa_supplicant`/`udhcpc`/`wifiled` vivos y brillo normal al volver.
- **Teclado y pantalla:** con teclado virtual `uinput` (la app reabrió el dispositivo tras reinicio) una tecla `→` pasó página 74 → 75; tras 60 s la pantalla atenuó a 5% y una tecla `→` posterior sólo despertó la pantalla (página 75 sin cambio, brillo 597.656) y al destruir el `uinput` la app quedó en 0 ticks/5 s (fix de HUP funcionando).
- **Suspensión con `bl_power`:** apagado por inactividad verificado (`bl_power=4`, log `pantalla: apagada por inactividad`) y wake por `SIGUSR1`/tecla restaura `bl_power=0` y brillo del usuario.

## Medición real de descarga en batería (build `261218-1531`)

El equipo se desenchufó a uptime `517,27 s` (`AC0/online=0`, `BAT1 status=Discharging`), con la app abierta en un EPUB (página 75), WiFi conectado (`192.168.1.121`, `wpa_supplicant` + `udhcpc` vivos), LED en `connected` y disco en `standby`/APM 127 durante toda la prueba. La pantalla pasó por las fases naturales: 15% (60 s) → atenuada 5% (4 min) → apagada `bl_power=4`; luego se forzó pantalla encendida 15% con `SIGUSR1` cada 10 s (~2,3 min) y se dejó atenuar de nuevo a 5% (~1,8 min). En todos los muestreos: `wifi=connected`, `ip=192.168.1.121`, `disk=standby`, LED `state=connected`/`trigger none`/`brightness=255`; ningún proceso de red se cayó ni hubo I/O de disco.

| Fase medida (uptime) | Ventana | `Δcharge` | Corriente media | Voltaje medio | Potencia media | Notas |
|---|---:|---:|---:|---:|---:|---|
| Pantalla apagada (`bl_power=4`, 5% guardado) | 1017,8–1147,8 s (130,0 s) | 29,0 mAh | **0,803 A** | 11,997 V | **9,64 W** | 94→93% |
| Pantalla encendida 15% (`brightness=597656`) | 1157,8–1298,5 s (140,6 s) | 32,0 mAh | **0,819 A** | 11,972 V | **9,81 W** | 93→91% |
| Pantalla atenuada 5% (`brightness=199218`) | 1429,2–1539,5 s (110,3 s) | 24,0 mAh | **0,784 A** | 11,900 V | **9,33 W** | 89% final |
| Promedio mixto post-gauge | 1017,8–1539,5 s (521,7 s) | 116,0 mAh | **0,800 A** | 11,961 V | **9,57 W** | ~0,7–0,8%/min; 100→89% en ~17 min desde desenchufe |

Lecturas e interpretación:

- **Consumo real medido en uso de lector con WiFi conectada y disco dormido: ~0,80 A / ~9,6 W** a nivel de batería. Con `charge_full=1.993.000 µAh` (~23,9 Wh a 12 V) la autonomía estimada a este ritmo es **~2,5 h** (100%→0%), coherente con la caída observada de 100→89% en ~17 min; el diseño nominal es 2.550.000 µAh (salud actual ~78%).
- La cuantización del gauge (~1 mAh por muestra, ~±0,4 W en ventanas de 2 min) **no permite separar con significancia estadística** la diferencia de ~0,2 W entre pantalla encendida al 15%, atenuada al 5% y apagada; el brillo guardado por el usuario (15%) ya es muy bajo y el backlight pesa poco frente al resto de la plataforma. El ahorro de pantalla será mayor con brillos altos (≥50%); el mecanismo `bl_power=4` está verificado y funcionando.
- La prueba confirma el requisito central: **en batería la WiFi siguió encendida y operativa, el LED permaneció en `connected` y el disco quedó en `standby`**, sin apagado automático de radio ni desconexiones.
- No se midieron en batería los escenarios de PDF escaneado/JPX ni transferencia WiFi activa; los cambios de página y renders son transitorios (ya medidos en CPU/tiempo en iteraciones previas) y no hay consumo continuo adicional en reposo.

## Pruebas adicionales en batería (build `261218-1631`, sin AC)

Tras el build `1531` se desplegó el `261218-1631` (sólo agrega defaults de brillo inicial y confirma audio HDA deshabilitado) **con el equipo todavía desenchufado**. El `deploy` subió rootfs/initramfs por WiFi, reinició y se validó **arranque en frío en batería**:

- Log de arranque: `alimentación: batería` a los 19,6 s, `notbook 0.4 (261218-1631)`, `biblioteca: 53 libros (22 desde squashfs)`, `display-ready` a los 29,5 s.
- WiFi conectó automáticamente en batería (IP `192.168.1.121`, `ufw`/`wpa_supplicant`+`udhcpc` vivos, `state=connected`), LED en 255, `ondemand` en ambos CPU, **sin módulos `snd*`**, brillo persistido 5% (archivo de usuario), disco en política de batería.

### Descarga acumulada y duración estimada

- **Primer tramo (build `1531`, sin reboot):** desenchufe a uptime 517 s con 100%; a uptime 3431 s (48,6 min después) el equipo estaba en **67%** → 33% en 48,6 min = **0,682%/min**; extrapolación lineal **~2,44 h** para 100→0%.
- **Segundo tramo (build `1631`, arranque en frío en batería):** 64% cerca del arranque → 45% a uptime 1645 s (26,8 min con uso/pruebas) = **0,710%/min**; extrapolación **~2,35 h**.
- **Global:** 100% → 45% en ~79 min totales (incluyendo subida de deploy y reinicio), ~**0,70%/min**, autonomía estimada **~2,4–2,5 h** desde 100% hasta 0% en lector con WiFi conectado y pantalla 5%/apagada; restaban ~50 min hasta el umbral de suspensión automática (10%) y ~64 min hasta 0% al momento de la última muestra. La capacidad de diseño es 2550 mAh y la salud actual ~78% (charge_full 1993 mAh), así que en una batería nueva el mismo perfil rendiría proporcionalmente más.

### WiFi/LED encendido vs apagado (medido en batería, pantalla apagada, `ondemand`)

Comparación apareada de 231 s por fase sobre el build `1631` (se apagó WiFi con `notbook-wifi off` durante la medición y el script la reconectó sola al terminar; LED pasó de azul 255 a ámbar 0 y volvió a conectado):

| Fase (231 s, pantalla `bl_power=4`, disco `standby`) | `Δcharge` | Corriente media | Voltaje medio | Potencia | LED / WiFi |
|---|---:|---:|---:|---:|---|
| WiFi conectado | 57,0 mAh | **0,886 A** | 11,242 V | **9,97 W** | `connected` / 255 |
| WiFi apagado (soft-off) | 51,0 mAh | **0,793 A** | 11,201 V | **8,89 W** | `disabled` / 0 |
| Diferencia apareada | 6,0 mAh | **~0,09 A** | — | **~1,0 W** | (cuantización del gauge ~±0,3 W) |

Lecturas previas con WiFi conectado y pantalla apagada dieron 0,803 A / 9,64 W; el costo de mantener WiFi+LED encendidos queda en el orden de **~0,5–1,1 W** según la cuantización de 1 mAh del gauge. Al reconectar, el script dejó IP `192.168.1.121`, `state=connected`, LED 255 y ambos daemons activos; no se perdió la sesión SSH de los scripts de fondo.

### Gobernador `ondemand` vs `schedutil` (batería, pantalla apagada, WiFi conectado)

A/B de 230 s por fase en el mismo arranque:

| Fase | `Δcharge` | Corriente | Potencia | Nota |
|---|---:|---:|---:|---|
| `ondemand` | 53 mAh | 0,827 A | 9,21 W | ambos CPU |
| `schedutil` | 54 mAh | 0,843 A | 9,35 W | ambos CPU, restaurado a `ondemand` |
| `ondemand` (verificación posterior) | 25 mAh en 110 s | 0,816 A | 9,03 W | gobernador restaurado |

La diferencia de potencia en batería (~0,15–0,3 W) está cerca del ruido de cuantización del gauge, pero `ondemand` nunca fue peor y la mejora de residencia de frecuencia (57%→0,2% a 1,6 GHz) es clara y sin costo de latencia; se mantiene `ondemand`.

## Mapeo del LED (HP Mini 110-1000)

Hardware verificado: hay un solo LED de clase `/sys/class/leds/b43-phy0::radio` (`max_brightness=255`), bicolor: el manual de HP indica **azul = dispositivo wireless encendido, ámbar = todos los dispositivos wireless apagados**. El driver no expone un estado apagado/oscuro independiente ni un trigger de parpadeo por temporizador (los triggers disponibles son `phy0radio/phy0assoc/phy0rx/phy0tx/rfkill0`). Por eso no se puede cumplir literalmente “apagado = LED apagado” ni “conectado = ámbar fijo” sin volver indistinguibles conectado y apagado; se implementó el comportamiento más cercano y se preservó el estado conectado que el usuario indicó que ya funcionaba:

| Estado real de WiFi | LED (`trigger=none`) | `brightness` | Wakeups LED |
|---|---|---|---:|
| Deshabilitada / apagada explícita / sin radio | Ámbar fijo (indicador “wireless off” del hardware) | 0 | 0 |
| Encendida, sin conexión (sin AP/IPv4) | Parpadeo lento (alterna azul/ámbar) | 255/0 cada 900 ms | sólo parpadeo |
| Conectando / reconectando / esperando DHCP | Parpadeo rápido (8 s de gracia; luego lento) | 255/0 cada 300 ms | sólo parpadeo |
| Conectada (asociada + IPv4) | Azul fijo (estado “radio encendida” del hardware) | 255 | 0 |

`notbook-wifiled` reescribe `trigger=none` al iniciar y al cambiar de LED, así ningún otro trigger pisa el estado. El estado se publica en `/run/notbook/wifiled.state` para diagnóstico. Limitación: no se implementó indicación de actividad RX/TX para no tapar el estado de conexión.

## Consumo WiFi y trade-off de suspensión

- `iw dev wlan0 set power_save on` → `command failed: Not supported (-95)`; `b43` no soporta PSM por nl80211, así que no se activó ahorro de energía inalámbrico que no exista. No hay escaneos periódicos en segundo plano mientras está conectado (wpa_supplicant sólo escanea al perderse la conexión).
- Se mantiene `wpa_supplicant` y `udhcpc` persistentes: no hay ciclos periódicos de desconexión/reconexión ni reasociación forzada; el DHCP renueva lease sin cortar sesiones.
- Suspensión: se dejó la WiFi asociada (sin desconectar antes de `mem`) y tras reanudar se reutilizó la conexión/IP en la prueba RTC; el coste real de mantener asociación durante S3 vs reconectar no se midió con vatímetro/batería. La lógica de `resume` tolera que el driver haya perdido la asociación (reinicia daemons si faltan y `wpa_supplicant` reintenta).

## Regresiones, compromisos y pendientes

- **Batería:** se midió descarga real del build final (~0,80 A / ~9,6 W, ~2,5 h estimadas en lector con WiFi y disco dormido, pantalla 5–15% o apagada). **Falta el baseline de descarga “antes”** (el equipo se desenchufó recién después de desplegar el build final), por lo que no hay porcentaje medido antes/después; la mejora se respalda con los proxies medidos (residencia CPU a 1,6 GHz 57%→0,23%, audio off, sin wakeups de daemons/I/O de disco) y queda pendiente repetir la descarga con el rootfs anterior si se quiere el número exacto. Tampoco se midieron PDF escaneado/JPX ni transferencia WiFi activa en batería.
- **LED:** no se pudo confirmar visualmente el color con el usuario (“no toques nada de eso, ya funciona”); el mapeo sysfs y las transiciones sí se verificaron. Si se prefiere ámbar fijo para conectada, el hardware obliga a elegir otro estado distinguible para apagada (no hay oscuro independiente).
- **AP real caído/restaurado:** se simuló con `wlan0 down/up`; falta cortar el AP físico y verificar reconexión y DHCP.
- **Tapa física:** la suspensión se probó con alarma RTC + `notbook-power suspend`; falta cerrar/abrir la tapa físicamente y confirmar que la app despierta pantalla (código `SIGUSR1` ya probado).
- **Compromisos de UX:** pantalla atenuada a 5% a los 60 s (configuración de brillo actual 15%) y apagada a los 5 min; cualquier tecla despierta sin actuar. Constantes `DIM_IDLE_MS`/`BLANK_IDLE_MS`/`DIM_PERCENT` en `src/main.c` si se quiere ajustar. Al estar en AC no se pudo probar el arranque físico en batería ni el spindown con WiFi siempre activa, aunque el script de disco y la política no cambiaron (`-B 127 -S 12` en batería) y la WiFi no toca `/data`.
- **Compilación:** sin warnings de `cc -Wall` en app/wifiled; `make iso` sólo emite los warnings esperados de `update-extlinux.conf` del initramfs.

---

# Iteración 0.8 — web local, limpieza, reloj, W y reinicio (build `261218-2110`)

Build final desplegado y probado en la HP Mini real: **`notbook 0.4` (`261218-2110`)** (`out/notbook-x86-20261218.iso`). La WiFi y el LED no se modificaron en esta iteración (siguen como en `0.7`).

## Cambios

- **Webcam eliminada:** `notbook-webcam.conf` blacklistea `uvcvideo`, `uvc` y `videodev`; la regla udev `98-notbook-webcam.rules` deja el USB `10f1:1a0f` (Webcam-101) con `authorized=0`. Verificado tras el boot: no hay módulos `uvc*`/`videodev` y el dispositivo queda `auth=0`.
- **`rsyncd` eliminado del netbook:** se borraron `/usr/local/bin/notbook-rsyncd`, `/etc/notbook/rsyncd.conf` y sus llamadas en `notbook-wifi`/`notbook-sync`/UI. SMB (`smbd`) sigue disponible. El cliente `rsync` de `notbook-sync` contra el host no cambió.
- **Reloj en cada WiFi + RTC:** `timesync_try` ya no exige AC; se dispara al iniciar/conectar WiFi (arranque, `W`, botón físico, conexión guardada, obtención de IP por netlink o enchufe). `notbook-timesync` mantiene throttle de 120 s y al tener éxito ejecuta `hwclock -u -w`. Verificado en dos arranques: `date` del sistema y `hwclock -r` coinciden; el RTC dejó de quedar ~4 h 48 min atrás.
- **`W` con WiFi apagada:** `wifi_scan_and_show` detecta radio inactiva, intenta primero las redes guardadas (`NOTBOOK_WIFI_PERSIST=1 notbook-wifi connect`) y luego escanea/abre la lista para Desconectar, elegir otra red, borrar guardadas o Apagar WiFi; si conecta dispara NTP. Probado en hardware con teclado virtual `uinput`: `state=disabled` → tecla `W` → `state=connected`, IP `192.168.1.121`, LED 255, `wpa_supplicant`+`udhcpc` activos; `Esc` cierra la lista. (La prueba anterior de bloqueo fue por olvidar `modprobe uinput` y el mapeo de teclas de la herramienta; no fue un fallo de la app.)
- **`R` en el diálogo `Q`:** el modal ahora es “¿Apagar o reiniciar notbook?” con `Enter=Apagar`, `R=Reiniciar`, `S=Suspender`, `Esc=Cancelar`; `do_power_action()` guarda progreso, mata auxiliar PDF, hace flush y ejecuta `reboot`/`poweroff`. Probado con `uinput`: `Q`+`R` reinició la HP Mini, volvió con uptime 0, build `2110`, IP por WiFi, reloj y RTC correctos.
- **Suspensión automática en biblioteca:** en `MODE_LIBRARY`, sin modal, en batería (`!ac_state`) y tras 300 s sin entrada se llama a `suspend_now("Inactividad en biblioteca")` (aviso “Suspender”, flush y `mem`); no aplica en el lector. **Pendiente de prueba física desenchufando AC** (la unidad estaba enchufada y cargando durante esta sesión); el camino `suspend_now` y `rtcwake` ya se había validado con `success:1`.
- **Apagado más profundo investigado (no implementado):** `dpms` de `card0-LVDS-1` es sólo lectura (`0444`) y escribir `fb0/blank` no cambia el DPMS/CRTC de KMSDRM. Apagar el CRTC exigiría manejar el master DRM de SDL o cerrar/reabrir SDL (perder texturas y wakeups lentos), sin beneficio medible garantizado sobre `bl_power=4`; se descartó.
- **Servidor web local `notbook-web` (`src/webd.c`, servicio default, puerto 80):** formulario para subir varios `.epub`/`.pdf` en streaming (temporal oculto + `fsync` + `rename` + `fsync` de directorio), listar con tamaño, renombrar, borrar con confirmación y descargar. Sin autenticación (red local); valida nombres sin rutas, extensión, duplicados; probado en Docker y en la HP Mini.
  - Prueba real en HP Mini (WiFi `b43`, AC): subida de `Designing Data-Intensive Applications…epub` (8.577.565 B) en **22,66 s = 378.598 B/s (~0,38 MB/s)**; descarga del mismo archivo en **18,19 s = 471.595 B/s (~0,47 MB/s)**, byte a byte idéntica (`sha`/cmp OK). Renombrar, listar y borrar se reflejaron en `/data/books` y en el listado; duplicado rechazado.
  - El cuello de botella medido es el enlace WiFi `b43` (el HTTP es liviano); SMB sigue activo para comparar, pero el servidor web queda abierto en `http://192.168.1.121/`.

## Pendientes

1. Probar en batería la suspensión automática a los 5 min en biblioteca (desenchufar AC, modo biblioteca, sin teclas).
2. Comparación formal de velocidad SMB vs HTTP con el mismo archivo (medido HTTP ~0,38/0,47 MB/s); si se usa sólo web, evaluar apagar `smbd` para ahorrar sus tres procesos.
3. Confirmación visual del LED y AP caído/restaurado físico; teclado físico/tapa.
4. Autonomía con PDF escaneado/JPX y transferencia WiFi activa; la estimación de autonomía del build `1631` sigue siendo **~2,4–2,5 h** (WiFi conectada, pantalla 5%/apagada, batería actual ~78% de salud).

---

# Iteración 0.9 — ajustes de UI web y limpieza de documentación (build `261218-2141`)

Build final desplegado y verificado en la HP Mini real: **`notbook 0.4` (`261218-2141`)** (`out/notbook-x86-20261218.iso`). Sin cambios en app, lector, WiFi, energía ni rendimiento medido.

## Cambios

- **Encabezado web centrado:** `GET /` centra el título y el subtítulo en un `<header>`; la grilla y el formulario de subida no cambian.
- **Acciones en una sola fila:** renombrar y borrar se envuelven en un contenedor flex (`div.acts`), por lo que el botón **Borrar** queda al lado de **Renombrar** en vez de debajo; se estiliza como botón delineado rojo (fondo claro, texto rojo, hover sólido) para no competir con la acción principal y mantener el ancho de fila estable. En pantallas angostas las acciones hacen wrap.
- **Espacio libre junto al contador:** `handle_index()` consulta `statvfs(g_books)` y muestra `f_bavail * f_frsize` con el mismo formateador (`GB`/`MB`/`KB`/`B`) al lado de la cantidad de libros, por ejemplo `58 libros · 143.68 GB libres`.
- **Documentación:** README con descripción breve y sin sección de estado ni links a reportes; `IDEAS.md` eliminado; carpeta `books/` vacía con `.gitkeep` y `.gitignore` para no versionar EPUB. Los links a `PERFORMANCE.md`/`REPORT_EN.md` quedan sólo en `AGENTS.md`.

## Validación

- Compilación de `webd.c` sin warnings con `-Wall` dentro del build `linux/386`; prueba funcional del listado en Docker (contador con espacio libre y formularios en una fila).
- En la HP Mini tras el deploy (`261218-2141`): `GET /` devuelve el `<header>` centrado y `58 libros · 143.68 GB libres` junto al listado; el servicio `notbook-web` sigue escuchando en puerto 80.

---

# Iteración 0.10 — eliminación del Sync rsync (build `261219-0033`)

Se quitó la sincronización de biblioteca por `rsync` de la app y del rootfs. Sin cambios en lector, WiFi, energía ni en el resto de los tiempos medidos.

## Cambios

- **App (`src/main.c`):** se eliminaron la tecla `S` (sincronizar), el ícono/fila `A` de ajustes, el modal de URL de servidor, `MODAL_SYNC`/`MODAL_SYNC_URL` (el modal genérico de espera pasa a `MODAL_BUSY`), los campos `sync_url`/`sync_url_edit`, `trigger_sync()`, los defines `SYNC_BIN`/`SYNC_URL_FILE`/`DEFAULT_SYNC_URL` y el ícono `IC_SYNC`. El mensaje de WiFi guardada ya no menciona `S`.
- **Sistema:** se borraron `/usr/local/bin/notbook-sync`, `/etc/notbook/sync.conf` y `sync/rsyncd.conf`; se quitó `rsync` de `packages/rootfs.txt` y el target `sync-daemon` de `.PHONY`. `deploy.sh` conserva `rsync` sólo como transporte de actualización del sistema.
- **Documentación:** README, ARQUITECTURA y AGENTS ya no listan la tecla `S`, la URL de servidor ni `notbook-sync`; los libros llegan por `notbook-web`, SMB o USB.

## Validación

- `make preview` compiló la app en `linux/386` y generó las 8 capturas; la barra lateral de biblioteca ya no muestra `Sync` ni `Ajustes`.
- `make iso` construyó `out/notbook-x86-20261219.iso` (build `261219-0033`) sin warnings de compilación de la app.

---

# Iteración 0.11 — WiFi automática sólo con AC al arrancar (build `261226-1600`)

Al arrancar, la WiFi se levanta y conecta automáticamente sólo si el equipo está enchufado (AC). En batería arranca apagada en soft-off ámbar hasta que el usuario la prende con `W` o el botón físico; una vez encendida sigue activa en batería y al desenchufar. `W` y el botón físico conservan su comportamiento de prender/apagar.

## Cambios

- **Arranque (`overlay/usr/local/bin/notbook-data-mount`, `overlay/usr/local/bin/notbook-wifi`, `overlay/usr/local/bin/notbook-wifi-off`):** se restauró `notbook-wifi boot-off`, `notbook-data-mount` vuelve a lanzar `notbook-wifi-off` en segundo plano (`nice 19`) y el wrapper `notbook-wifi-off` vuelve a ejecutar `notbook-wifi boot-off` (en `bbd2740` había quedado como `exit 0`, por lo que la app lograba el arranque en batería pero la radio/LED quedaban encendidos sin asociación y la UI mostraba WiFi activo).
- **App (`src/main.c`):** `wifi_boot_pending` sólo se activa con `ac_state` en el arranque; en batería no se llama a `wifi_boot_connect` y se registra en el log. El inotify de `/run/notbook` refresca el estado de energía/WiFi ante cambios de `wifi_off`/`wifi-current`.
- **Documentación:** README, ARQUITECTURA y AGENTS actualizados con la política de arranque AC/batería.
- **Deploy (`scripts/deploy.sh`):** al quitar `rsync` del rootfs, el transporte de actualización pasa a `ssh` + `cat` a un temporal con renombre atómico y verificación SHA-256 (sin exigir `rsync` remoto).

## Validación

- `sh -n` sobre los scripts modificados y `make iso` sin warnings de compilación de la app; genera `out/notbook-x86-20261226.iso` (primer build `261226-1600`, corregido `261226-1635` con `notbook-wifi-off` restaurando `boot-off`) con `localwifi` incluido en la ISO.
- En la HP Mini con build `261226-1600` en batería se confirmó en `/var/log/notbook.log` el log `alimentación: batería`, `wifi: arranque en batería; WiFi queda apagada hasta W/botón físico` y que no había IP ni `wpa_supplicant` antes de `W`; al apretar `W` conectó por WiFi (`state=connected`, IP `192.168.1.121`). La prueba destapó que `notbook-wifi-off` seguía siendo el stub `exit 0`, dejando LED/interfaz encendidos; corregido en `eb39ff1` y build `261226-1635`.
- **Validación física final (build `261226-1635`):** arranque desenchufado en batería (AC=0, 71% `Discharging`): LED ámbar y WiFi apagada en la barra, sin `wpa_supplicant`/IP ni SSH hasta apretar `W`; `W` prendió y conectó. Al reiniciar enchufada (AC=1, `Charging`): `/var/log/notbook.log` registra `alimentación: AC`, `notbook 0.4 (261226-1635)`, `display-ready`, y la WiFi levanta y conecta sola (`state=connected`, IP `192.168.1.121`, `wpa_supplicant`+`udhcpc` activos, SSH accesible) sin abrir el selector.
