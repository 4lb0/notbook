# Ideas / backlog

## UI / v1.x
- **Barra de estado a la derecha** (o lateral derecha): batería en %, estado de carga (enchufada / batería), WiFi activo/inactivo (y quizá reloj). En la biblioteca y/o lector, discreta y legible. Pensar versión vertical fina en 1024x600 que no reste ancho de lectura (o que aparezca como overlay/auto-oculta en el lector).

## v1 (en curso)
- Lector EPUB, biblioteca con búsqueda, progreso por libro, temas, brillo, sync rsync on-demand, estado en tmpfs + volcado a disco.
- Arranque como live ISO híbrida (BIOS) con disco de datos persistente `ereader-data` montado en `/data`.
- Todo el texto de la app/UI y los mensajes en español únicamente (sin i18n ni inglés).

## v2
- **Atajos tipo Vim en el lector**: `g` va a la primera página y `GG` (o `G`) a la última página.
- **Ajuste de tipografía en el lector**: agrandar/achicar el tamaño de fuente y cambiar el line-height, persistido en settings (re-layout del EPUB al vuelo). Merriweather queda como única fuente de lectura instalada.
- **Lector RSS con guardado offline**: suscribirse a feeds, bajar los artículos y leerlos sin conexión.
  - La red se prende solo durante la sincronización (misma política que el sync de libros: WiFi/b43 on-demand y apagado al terminar).
  - Caché local en el disco de datos (p. ej. `/data/rss/`): feed + artículos guardados en un formato legible por el lector (EPUB/HTML simplificado o similar) para leer offline con el mismo motor MuPDF.
  - Debe integrarse a la biblioteca o tener una sección "Feeds" con progreso de lectura propio.
  - Descarga incremental (solo artículos nuevos), limpieza/expiración configurable y no bloquear la UI durante la descarga.
- **Instalación en el HDD** de la netbook (syslinux en disco) manteniendo el mismo esquema de datos persistentes; en v1 solo live ISO/USB.
- **App de notas desde el menú**, en paralelo con el lector:
  - Texto plano (sin formato), con guardado persistente en el disco de datos.
  - Al abrirla desde el menú, se acomoda ocupando la mitad de la pantalla junto al reader (el libro sigue visible en la otra mitad) para leer y tomar notas a la vez.
  - Pensar atajos para cambiar foco entre notas y lector, y que el ancho del texto del EPUB se re-layoutee a la mitad de pantalla.
- Compartir (mencionado antes como v2).
- Posición layout-independiente ya cubierta con bookmark de MuPDF en v1 para no romper anclajes futuros.
