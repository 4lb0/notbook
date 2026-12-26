# AGENTS.md — guía para trabajar en notbook

notbook es un OS mínimo hecho a medida para la HP Mini 110-1000 (Atom N270, 2 GB RAM, HDD mecánico, Intel 945GM, pantalla 1024×600 nominal / 1024×576 mode real reportado). Alpine Linux `x86` (`linux/386`), MuPDF + SDL2 sobre KMSDRM, rootfs SquashFS + overlay tmpfs, datos persistentes en `/data` y lector EPUB sólo por teclado. Leer [ARQUITECTURA.md](ARQUITECTURA.md) antes de tocar arranque, energía, persistencia o render.

## Reglas duras

- **No convertir notbook en un Linux genérico.** Nada de Xorg/Wayland, D-Bus, audio, swap, escritorios ni frameworks pesados. La app es SDL2 + MuPDF sobre KMSDRM. Toda la UI y los mensajes de la app van en español.
- **Sin notas.** La feature de notas se eliminó en `9390b22`; no reintroducir UI, atajos ni `/data/notes` salvo pedido explícito.
- **Sin Sync rsync.** La sincronización `S`/`notbook-sync`/`sync.conf`/URL de servidor fue eliminada; no reintroducir atajos, scripts ni paquetes `rsync`. Los libros llegan por `notbook-web`, SMB o USB.
- **Sin secretos en el repo.** `localwifi` (SSID en línea 1, contraseña en línea 2) está en `.gitignore`; nunca commitearlo, copiarlo a la documentación ni imprimir la contraseña en logs. La ISO común lleva `/etc/notbook/localwifi.tsv` (modo 600) sólo dentro de la ISO. `out/` también está ignorado.
- **Una sola ISO común con SSH de diagnóstico.** No hay ISO debug separada. La ISO común incluye `openssh-server` con root sólo por clave pública (`~/.ssh/id_ed25519.pub` → `authorized_keys`, sin password, `PerSourcePenalties no`), `notbook-net-boot` (sshd + Ethernet DHCP) y `localwifi` local si existe. Al arrancar, la WiFi se levanta automáticamente sólo con AC; en batería arranca apagada (soft-off ámbar) hasta que se prende desde `W` o el botón físico (una vez encendida no se apaga por estar en batería; sólo por `W` o el botón físico).
- **No correr acciones destructivas sin autorización explícita.** `notbook-install` reparticiona y borra el disco interno; grabar con `dd` sobre `/dev/rdiskX` destruye el dispositivo. Nunca ejecutarlos contra discos del host ni sobre la HP Mini sin confirmación del usuario. Si se actualiza sólo el sistema en la HP Mini, preservar `/dev/sda2` (`/data`).
- **No hacer push a `main`, `qa`, `beta` o `prod`** sin aprobación explícita del usuario. Commitear temprano en español; no usar force-push. `out/` no se commitea.

## Comandos de trabajo

El build corre en Docker `linux/386`:

```bash
make iso            # out/notbook-x86-YYYYMMDD.iso + symlink; incluye SSH clave pública y localwifi
make data           # out/data.img (ext4, label notbook-data, DATA_SIZE=1G)
make all            # iso + data
make preview        # capturas UI en Dockerfile.dev con SDL dummy/software -> out/preview/out/*.png
make run            # QEMU visible (Atom N270, 2 GB, 1024x600, data.img, e1000)
make run-headless   # sin ventana; SHOT=/ruta.ppm SHOT_AFTER=60 para screendump
make shell          # shell en la imagen de build
make clean          # limpia artefactos de out/
```

- La imagen de build es `Dockerfile`; `Dockerfile.dev` sólo sirve para previews.
- `scripts/build-iso.sh` compila `src/main.c`, `src/evmon.c` y `src/seed.c` con `-O2` y define `NOTBOOK_BUILD_ID` UTC (`YYMMDD-HHMM`). No hardcodear el build id. La versión está en `src/main.c`: `0.4`.
- Caché de seed del build: `/cache/seed` (volumen Docker `notbook-cache-x86`). Si se cambia el layout o `seed.c`, la clave cambia y se regenera; si se cambia la maqueta, subir `LAYOUT_VERSION` en `src/main.c` y `src/seed.c` y actualizar las firmas de caché.
- Al correr suites o runners de test, prefijar con `tlock` (regla del entorno) y no dejarlos en background. No hay suite formal de hardware: validar con preview, QEMU y, cuando corresponda, la ISO común por SSH.
- Antes de commitear/pushear según corresponda: `git status`, verificar que no aparezcan `localwifi`, `out/` ni binarios, y que los enlaces relativos de la documentación apunten a archivos existentes.

## Invariantes de arquitectura que no hay que romper

### Arranque

- `initramfs/init` busca `/live/rootfs.squashfs` comparando `/live/media.id` con `live_media=` (`iso` en live, `hdd` en instalado). Con `live_media=iso` omite dispositivos no removibles durante 5 s (50 intentos) y después habilita fallback; no volver a montar el HDD interno mientras aparece el USB.
- El initramfs usa una única lista explícita de `modprobe -q -a`; no recorrer todo `/sys` por modalias ni cargar módulos de GPU/red/sonido en cada arranque. No agregar `udev-settle`: `notbook-splash` y `notbook-start` esperan acotadamente a `/dev/dri/card0`, y la app espera `/run/notbook-ready`.
- El rootfs es SquashFS read-only + overlayfs sobre tmpfs de 60 % de RAM. Lo único persistente es `/data`.
- El sistema instalado usa `extlinux` en `/dev/sda1` (label `notbook-boot`, 1 GB) y datos en `/dev/sda2` (label `notbook-data`). El instalador pide `s`/`S` (también `notbook.install=force` por cmdline) y se niega a instalar sobre el medio de arranque.
- `notbook-start` redirige el log de la app sólo a `/var/log/notbook.log`, nunca a `ttyS0`, y relanza la app en bucle.

### Interfaz y render

- KMSDRM exige `SDL_HINT_RENDER_DRIVER=opengles2`; no volver al renderer software ni a OpenGL de escritorio. La app dibuja lógica 1024×600 con `SDL_RenderSetLogicalSize`; el hardware real escala desde 1024×576.
- `SDL_WaitEventTimeout` en KMSDRM degrada a polling de 1 ms y consume CPU/batería. Mantener el `poll()` bloqueante sobre los fds de `/dev/input/event*` con teclas y el drenado posterior con `SDL_PollEvent`; las señales se instalan sin `SA_RESTART`. No reemplazarlo por espera activa ni por `SDL_Delay`.
- Redibujar sólo ante cambios (`need_redraw`). La barra lateral se cachea en render target (con fallback si el renderer no lo soporta); las cachés de texto/ancho son acotadas. No agregar trabajo bloqueante ni escaneos de `/dev/input` periódicos en reposo.
- `notbook-evmon` debe seguir durmiendo en `poll()` con `inotify` sobre `/dev/input` (sin timeout cuando inotify está disponible); reacciona a tapa, botón de encendido y teclas de brillo.
- La app debe seguir usando `poll()` bloqueante (sin sondeo de `/data/books`/USB cada 5 s: inotify + netlink), redibujar sólo con cambios y mantener el apagado por inactividad (60 s atenuar, 300 s `bl_power=4`; cualquier tecla despierta sin ejecutar acción). Si un fd de entrada desaparece (`POLLHUP/POLLERR`) hay que cerrarlo y quitarlo de la lista para evitar busy loop.
- CPU en `ondemand` vía `notbook-powertune`; audio HDA blacklisteado (`notbook-power.conf`) porque el audio no se usa ni se va a usar; webcam `uvcvideo`/`videodev` blacklisteada y USB `10f1:1a0f` con `authorized=0` (`notbook-webcam.conf`, `98-notbook-webcam.rules`). Brillo inicial sin archivo de usuario: 15% AC / 5% batería; una vez que el usuario lo ajusta, `/run/notbook/brightness` manda y no se toca más. En biblioteca, sin AC y 300 s sin entrada, suspender automáticamente.

### HDD, energía y persistencia

- `/data` se monta `noatime,commit=60,init_itable=0`; no agregar tareas periódicas que toquen `/data` o hagan `sync()` global sin necesidad.
- Las escrituras de estado en `/run/notbook` son atómicas y dejan una marca atómica en `/run/notbook/.dirty/` (temporales ocultos `.mk.*`). `notbook-flush` serializa con `flock`, copia sólo los archivos marcados con temporal `.nbtmp` + `mv` atómico a `/data/state` y hace `sync -f /data/state`. Sin marcas no debe tocar `/data` ni despertar el disco. No volver a `cp -a` de todo el estado ni a `fsync` inútil sobre tmpfs.
- Los volcados ocurren cada 120 s sólo con AC y cambios pendientes, y en tapa/batería baja/apagado/salida. Si un flush falla, la app marca dirty para reintentar.
- `notbook-disk` aplica `hdparm -B 254 -S 0 -W 1` con AC y `-B 127 -S 12` con batería. El despertar debe ser lectura `O_DIRECT` aleatoria de 4 KB sobre el disco completo (`dd iflag=direct`), no `hdparm --read-sector` ni lecturas cacheadas. No bajar a APM 1.
- `notbook-power lid|suspend` vuelca antes de `echo mem > /sys/power/state`; tras reanudar ejecuta `notbook-wifi resume` y `SIGUSR1` a la app (despertar pantalla/estado). Batería ≤10 % descargándose en modo batería suspende tras volcar. El diálogo `Q` acepta `Enter/Y` apagar, `R` reiniciar, `S` suspender, `Esc/N` cancelar. `dpms` de LVDS es sólo lectura y `fb0/blank` no apaga el CRTC KMSDRM: no intentar apagado más profundo sin manejar el master DRM.

### Lector, cachés y datos

- MuPDF: store de 128 MB, LRU de 2 documentos con outline, acelerador nativo (`fz_open_accelerated_document`/`fz_save_accelerator`) compartido entre temas (un solo `.accel` por `font_size`/`line_height`/`LAYOUT_VERSION`, con el CRC32 del CSS ajustado en memoria al abrir; no volver a separar el acelerador por tema porque invalida el layout y vuelve el reflow completo al cambiar tema), caché de outline y layout con firma que incluye `font_size`, `line_height` y `LAYOUT_VERSION`. No volver a `fz_count_pages()`/`fz_lookup_bookmark()` sobre el hilo de UI en cada apertura sin medir.
- Las cachés se buscan en `/run/notbook/cache`, `/data/state/cache` y `/usr/share/notbook/cache`; las portadas en `/run/notbook/covers`, `/data/state/covers` y `/usr/share/notbook/covers`. El índice/portadas precomputados por `seed` viven en `/usr/share/notbook`.
- Los EPUB incluidos se leen desde SquashFS (`/mnt/live/ro/data/books`) si tamaño y mtime coinciden con `/data/books`; mantener esa comprobación para no despertar el HDD. `fadvise(WILLNEED)` está limitado a 64 MB y diferido tras el primer frame.
- La restauración al arranque debe copiar sólo estado chico y `progress/*.json`, ignorando `*.nbtmp`; no copiar `covers/` ni `cache/` completos a tmpfs.
- Cualquier cambio de layout debe invalidar cachés derivadas (subir `LAYOUT_VERSION` y actualizar `seed`/build key) y conservar la compatibilidad de `progress/<id>.json` (bookmark de MuPDF y datos de layout).

### WiFi, red, USB y debug

- `b43` se carga al arrancar (sin blacklist). `notbook-wifi` usa `/run/notbook-wifi.lock` y las marcas `wifi_keep`/`wifi_wanted`; no romper esa sincronización. Los daemonizados (`wpa_supplicant`, `udhcpc` persistente con `-f -p /run/notbook/udhcpc.pid`, `smbd`) deben cerrar el fd del lock (`8>&-`). `rsync`/`rsyncd` y `notbook-sync` fueron eliminados del netbook; no reintroducirlos. `iw dev wlan0 set power_save on` devuelve `-95 Not supported` en `b43`: no hay PSM que activar. Al prender con `W` desde apagada, primero conecta redes guardadas y luego muestra la lista para desconectar/elegir otra.
- **LED WiFi (`notbook-wifiled`):** daemon independiente event-driven (netlink/rfkill/uevent/inotify) dueño de `trigger=none` en `/sys/class/leds/b43-phy0::radio`. Hardware bicolor verificado: azul = radio encendida, ámbar = wireless apagado; no hay oscuro/trigger de parpadeo. Conectada (asociada + IPv4) = azul fijo 255; conectando/reconectando/DHCP = parpadeo rápido 255/0 cada 300 ms por 8 s; encendida sin conexión = parpadeo lento cada 900 ms; apagada/deshabilitada = ámbar fijo 0. Estado en `/run/notbook/wifiled.state`; en estados fijos sin wakeups. No volver a escribir triggers desde los scripts de WiFi ni apagar la radio por batería.
- **Botón físico (HP Mini):** el slide apaga WLAD (GPIO `0x4b8` bit 6) y el EC deja `0x83 = 0x61` (`BUST=0`, `WLAN/BLUE=0`). La app escucha `/dev/rfkill`; al detectar off re-habilita `EC 0x83 | 0x0C` y `WLAD` dejando `BUST=0`, espera a que `b43` vea `hard=0` y hace soft-off ámbar. Mientras `wifi_physical_off` sondea `EC 0x83 bit 4 (BUST)` cada 500 ms; al volver a 1 reconecta y muestra “Buscando redes…”. No romper ese orden: si se hace `rfkill block` o se apaga antes de re-habilitar WLAD, el LED queda azul.
- `/run/notbook/wifi.tsv` es la fuente viva de redes guardadas (hasta 16; SSID `<TAB>` PSK, PSK vacío = abierta). `notbook-data-mount` antepone `/etc/notbook/localwifi.tsv` de la ISO si existe.
- **Política de energía WiFi:** al arrancar se levanta y conecta automáticamente sólo si está enchufada (AC); en batería arranca apagada en soft-off ámbar (`notbook-wifi-off`/`boot-off`) hasta que el usuario la prende con `W` o el botón físico. Una vez encendida permanece activa en batería, al desenchufar, en lectura e inactividad; no se apaga como estrategia de ahorro. Con redes guardadas, si el AP no está al arrancar con AC, `wpa_supplicant`+`udhcpc` quedan reintentando (`NOTBOOK_WIFI_PERSIST=1`) y el LED parpadea; `W` sólo se abre solo si no hay redes. El apagado explícito (`W → Apagar WiFi`/botón físico) es soft-off en ámbar (`wifi_off`). `notbook-wifi resume` restaura interfaz/daemons tras suspender (no pisa `wifi_off`).
- `notbook-import-usb` no debe tocar `/data` ni hacer `sync` si no hay dispositivos removibles. NTP (`notbook-timesync`) corre en cada inicio/conexión de WiFi (AC o batería), con throttle de 120 s, y actualiza el RTC con `hwclock -u -w`. `notbook-web` (puerto 80, `src/webd.c`) permite subir/renombrar/borrar/descargar libros en `/data/books`; mantener validación de nombres, temporales + `rename` atómico y `fsync`.
- `sshd`: sólo clave pública, root sin password, `PerSourcePenalties no` (OpenSSH 10.6 penalizaba sesiones repetidas). No agregar autenticación por password.

## Validación

1. **Compilación:** `make iso` y revisar warnings; comprobar que la app empaquetada sea la nueva versión/build id.
2. **UI:** `make preview` y mirar las capturas generadas (`library`, `reader`, `chapters`, `wifi`, `goto` en temas). Para cambios de interacción, validar con `make run-headless` y `SHOT`.
3. **QEMU:** `make all && make run-headless` (o `make run`). Revisar logs en `/var/log/notbook.log` vía consola serie o SSH de la ISO debug. QEMU no sirve para medir rendimiento real del N270.
4. **Hardware real (HP Mini):** construir `make iso`, grabarla a un pendrive (con autorización y verificando el dispositivo), bootear y entrar por `ssh root@<ip>` con la clave de la Mac (`~/.ssh/id_ed25519`). La IP se ve en la barra lateral, en `/var/log/notbook-net-boot.log` o por DHCP; en mediciones previas fue `192.168.1.121`, pero puede cambiar. Evitar escaneos de puertos y `nc` contra el puerto 22 (el `sshd` ya tiene `PerSourcePenalties no`, pero no provocar bloqueos innecesarios). Verificar siempre build id antes de medir.
5. **Mediciones y pendientes:** registrar resultados reales en [PERFORMANCE.md](PERFORMANCE.md) y su espejo [REPORT_EN.md](REPORT_EN.md), distinguiendo QEMU/Docker de hardware real. Pendientes físicos conocidos: reinicio sin USB del sistema instalado en `/dev/sda1` (`notbook 0.4d`, build `261216-1651`), re-medición de dmesg/initramfs sin montar el HDD antes de encontrar el USB, teclado/atajos con el `poll()` nuevo, y spindown con app normal + tapa/suspensión/batería baja.

## Documentación que mantener sincronizada

- [README.md](README.md): presentación, requisitos, build, uso rápido; mantenerlo conciso y con comandos verificados contra `Makefile`/scripts. No inventar datos ni versiones.
- [ARQUITECTURA.md](ARQUITECTURA.md): fuente de verdad de arranque, servicios, datos, app, WiFi, energía, build y atajos.
- [PERFORMANCE.md](PERFORMANCE.md) y [REPORT_EN.md](REPORT_EN.md): cambios de rendimiento y resultados de validación; actualizar ambos si cambia el comportamiento medido.
