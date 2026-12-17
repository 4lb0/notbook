#ifndef NOTBOOK_BOOKMETA_H
#define NOTBOOK_BOOKMETA_H

#include <stddef.h>
#include <mupdf/fitz.h>

/* Lee título y autor desde el OPF del EPUB (ZIP + XML de MuPDF).
   Devuelve 0 si pudo abrir/parsear el EPUB (los campos pueden quedar
   vacíos si faltan), -1 si no lo pudo leer. */
int bookmeta_read_epub(fz_context *ctx, const char *path,
                       char *title, size_t title_sz,
                       char *author, size_t author_sz);

#define BOOKMETA_INDEX_HEADER "#notbook-index-v2"

#endif
