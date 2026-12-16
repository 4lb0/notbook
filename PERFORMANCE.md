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
notas. No se reintrodujo. El README conserva referencias antiguas a `N` /
`/data/notes`.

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
  `cache/<id>.<fs>-<lh>-t<tema>-v1.accel`.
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
