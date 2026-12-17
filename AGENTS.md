# AGENTS.md — guía para trabajar en notbook

notbook es un OS mínimo hecho a medida para la HP Mini 110-1000 (Atom N270, 2 GB RAM, HDD mecánico, Intel 945GM, pantalla 1024×600 nominal / 1024×576 mode real reportado). Alpine Linux `x86` (`linux/386`), MuPDF + SDL2 sobre KMSDRM, rootfs SquashFS + overlay tmpfs, datos persistentes en `/data` y lector EPUB sólo por teclado. Leer [ARQUITECTURA.md](ARQUITECTURA.md) antes de tocar arranque, energía, persistencia o render.

## Reglas duras

- **No convertir notbook en un Linux genérico.** Nada de Xorg/Wayland, D-Bus, audio, swap, escritorios ni frameworks pesados. La app es SDL2 + MuPDF sobre KMSDRM. Toda la UI y los mensajes de la app van en español.
- **Sin notas.** La feature de notas se eliminó en `9390b22`; no reintroducir UI, atajos ni `/data/notes` salvo pedido explícito.
- **Sin secretos en el repo.** `localwifi` (SSID en línea 1, contraseña en línea 2) está en `.gitignore`; nunca commitearlo, copiarlo a la documentación ni imprimir la contraseña en logs. La ISO debug lleva `/etc/notbook/debug-wifi.tsv` (modo 600) sólo dentro de la ISO. `out/` también está ignorado.
- **Producción y debug separados.** Todo lo de `overlay-debug/`, `openssh-server`, red automática, WiFi siempre activa y `localwifi` entra sólo con `make iso-debug` (`DEBUG_SSH=1`). Nunca filtrarlo a la ISO de producción.
- **No correr acciones destructivas sin autorización explícita.** `notbook-install` reparticiona y borra el disco interno; grabar con `dd` sobre `/dev/rdiskX` destruye el dispositivo. Nunca ejecutarlos contra discos del host ni sobre la HP Mini sin confirmación del usuario. Si se actualiza sólo el sistema en la HP Mini, preservar `/dev/sda2` (`/data`).
- **No hacer push a `main`, `qa`, `beta` o `prod`** sin aprobación explícita del usuario. Commitear temprano en español; no usar force-push. `out/` no se commitea.

## Comandos de trabajo

El build corre en Docker `linux/386`:

```bash
make iso            # out/notbook-x86-YYYYMMDD.iso + symlink out/notbook-x86.iso (producción)
make iso-debug      # out/notbook-x86-debug-YYYYMMDD.iso + symlink; usa ~/.ssh/id_ed25519.pub y localwifi
make data           # out/data.img (ext4, label notbook-data, DATA_SIZE=1G)
make all            # iso + data
make preview        # capturas UI en Dockerfile.dev con SDL dummy/software -> out/preview/out/*.png
make run            # QEMU visible (Atom N270, 2 GB, 1024x600, data.img, e1000)
make run-headless   # sin ventana; SHOT=/ruta.ppm SHOT_AFTER=60 para screendump
make shell          # shell en la imagen de build
make clean          # limpia artefactos de out/
```

- La imagen de build es `Dockerfile`; `Dockerfile.dev` sólo sirve para previews.
- `scripts/build-iso.sh` compila `src/main.c`, `src/evmon.c` y `src/seed.c` con `-O2` y define `NOTBOOK_BUILD_ID` UTC (`YYMMDD-HHMM`). No hardcodear el build id. La versión está en `src/main.c`: `0.4` producción y `0.4d` con `NOTBOOK_DEBUG_BUILD`.
- Caché de seed del build: `/cache/seed` (volumen Docker `notbook-cache-x86`). Si se cambia el layout o `seed.c`, la clave cambia y se regenera; si se cambia la maqueta, subir `LAYOUT_VERSION` en `src/main.c` y `src/seed.c` y actualizar las firmas de caché.
- Al correr suites o runners de test, prefijar con `tlock` (regla del entorno) y no dejarlos en background. No hay suite formal de hardware: validar con preview, QEMU y, cuando corresponda, ISO debug por SSH.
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

### HDD, energía y persistencia

- `/data` se monta `noatime,commit=60,init_itable=0`; no agregar tareas periódicas que toquen `/data` o hagan `sync()` global sin necesidad.
- Las escrituras de estado en `/run/notbook` son atómicas y dejan una marca atómica en `/run/notbook/.dirty/` (temporales ocultos `.mk.*`). `notbook-flush` serializa con `flock`, copia sólo los archivos marcados con temporal `.nbtmp` + `mv` atómico a `/data/state` y hace `sync -f /data/state`. Sin marcas no debe tocar `/data` ni despertar el disco. No volver a `cp -a` de todo el estado ni a `fsync` inútil sobre tmpfs.
- Los volcados ocurren cada 120 s sólo con AC y cambios pendientes, y en tapa/batería baja/apagado/sync/salida. Si un flush falla, la app marca dirty para reintentar.
- `notbook-disk` aplica `hdparm -B 254 -S 0 -W 1` con AC y `-B 127 -S 12` con batería. El despertar debe ser lectura `O_DIRECT` aleatoria de 4 KB sobre el disco completo (`dd iflag=direct`), no `hdparm --read-sector` ni lecturas cacheadas. No bajar a APM 1.
- `notbook-power lid|suspend` vuelca antes de `echo mem > /sys/power/state`; batería ≤10 % descargándose en modo batería suspende tras volcar.

### Lector, cachés y datos

- MuPDF: store de 128 MB, LRU de 2 documentos con outline, acelerador nativo (`fz_open_accelerated_document`/`fz_save_accelerator`), caché de outline y layout con firma que incluye `font_size`, `line_height`, tema y `LAYOUT_VERSION`. No volver a `fz_count_pages()`/`fz_lookup_bookmark()` sobre el hilo de UI en cada apertura sin medir.
- Las cachés se buscan en `/run/notbook/cache`, `/data/state/cache` y `/usr/share/notbook/cache`; las portadas en `/run/notbook/covers`, `/data/state/covers` y `/usr/share/notbook/covers`. El índice/portadas precomputados por `seed` viven en `/usr/share/notbook`.
- Los EPUB incluidos se leen desde SquashFS (`/mnt/live/ro/data/books`) si tamaño y mtime coinciden con `/data/books`; mantener esa comprobación para no despertar el HDD. `fadvise(WILLNEED)` está limitado a 64 MB y diferido tras el primer frame.
- La restauración al arranque debe copiar sólo estado chico y `progress/*.json`, ignorando `*.nbtmp`; no copiar `covers/` ni `cache/` completos a tmpfs.
- Cualquier cambio de layout debe invalidar cachés derivadas (subir `LAYOUT_VERSION` y actualizar `seed`/build key) y conservar la compatibilidad de `progress/<id>.json` (bookmark de MuPDF y datos de layout).

### WiFi, red, USB y debug

- `b43` está blacklisteado al arranque; `notbook-wifi-off` bloquea la radio y apaga LEDs sin descargar el módulo (si se descarga, el LED azul se enciende en la HP Mini). `notbook-wifi`, `notbook-sync` y `notbook-wifi-off` comparten `/run/notbook-wifi.lock` y las marcas `wifi_keep`/`wifi_wanted`. No romper esa sincronización: fue un bug real de carrera. Los procesos daemonizados que esos scripts lanzan (`wpa_supplicant`, `rsyncd`, `smbd`) deben cerrar el fd del lock (`8>&-`) para no retenerlo y colgar el próximo `W`/`S`.
- `/run/notbook/wifi.tsv` es la fuente viva de redes guardadas (hasta 16; SSID `<TAB>` PSK, PSK vacío = abierta). `notbook-sync` no debe leer `/data/state/wifi.tsv` directamente para no resucitar redes borradas antes del flush. En ISO debug (`/etc/notbook/debug-mode`) la WiFi nunca se apaga automáticamente (sí con el apagado manual `notbook-wifi off` desde `W`) y `notbook-debug-net` antecede la red de `debug-wifi.tsv`. El apagado manual deja `/run/notbook/wifi_off`, mantiene `wlan0` arriba sin asociar y pone el LED rojo con el core de `b43` activo; `rfkill block` apaga el core y deja el LED azul por hardware. `wifi_up` debe borrar la marca y restaurar el trigger `phy0radio`/brightness 255.
- `notbook-import-usb` no debe tocar `/data` ni hacer `sync` si no hay dispositivos removibles. `notbook-sync` prende WiFi sólo durante la operación y respeta la política de apagado (salvo AC/debug/marca de permanencia).
- `sshd` de debug: sólo clave pública, root sin password, `PerSourcePenalties no` (OpenSSH 10.6 penalizaba sesiones repetidas). No agregar autenticación por password.

## Validación

1. **Compilación:** `make iso` y revisar warnings; comprobar que la app empaquetada sea la nueva versión/build id.
2. **UI:** `make preview` y mirar las capturas generadas (`library`, `reader`, `chapters`, `wifi`, `goto` en temas). Para cambios de interacción, validar con `make run-headless` y `SHOT`.
3. **QEMU:** `make all && make run-headless` (o `make run`). Revisar logs en `/var/log/notbook.log` vía consola serie o SSH de la ISO debug. QEMU no sirve para medir rendimiento real del N270.
4. **Hardware real (HP Mini):** construir `make iso-debug`, grabarla a un pendrive (con autorización y verificando el dispositivo), bootear y entrar por `ssh root@<ip>` con la clave de la Mac (`~/.ssh/id_ed25519`). La IP se ve en la barra lateral, en `/var/log/notbook-debug-net.log` o por DHCP; en mediciones previas fue `192.168.1.121`, pero puede cambiar. Evitar escaneos de puertos y `nc` contra el puerto 22 (el `sshd` debug ya tiene `PerSourcePenalties no`, pero no provocar bloqueos innecesarios). Verificar siempre build id antes de medir.
5. **Mediciones y pendientes:** registrar resultados reales en [PERFORMANCE.md](PERFORMANCE.md) y su espejo [REPORT_EN.md](REPORT_EN.md), distinguiendo QEMU/Docker de hardware real. Pendientes físicos conocidos: reinicio sin USB del sistema instalado en `/dev/sda1` (`notbook 0.4d`, build `261216-1651`), re-medición de dmesg/initramfs sin montar el HDD antes de encontrar el USB, teclado/atajos con el `poll()` nuevo, y spindown con app normal + tapa/suspensión/batería baja.

## Documentación que mantener sincronizada

- [README.md](README.md): presentación, requisitos, build, uso rápido; mantenerlo conciso y con comandos verificados contra `Makefile`/scripts. No inventar datos ni versiones.
- [ARQUITECTURA.md](ARQUITECTURA.md): fuente de verdad de arranque, servicios, datos, app, WiFi, energía, build y atajos.
- [PERFORMANCE.md](PERFORMANCE.md) y [REPORT_EN.md](REPORT_EN.md): cambios de rendimiento y resultados de validación; actualizar ambos si cambia el comportamiento medido.
- [IDEAS.md](IDEAS.md): backlog; no implementar features de v2 sin pedido explícito.
