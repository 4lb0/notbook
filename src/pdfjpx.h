#ifndef PDFJPX_H
#define PDFJPX_H

#include <mupdf/fitz.h>

/* Caché acotada de imágenes JPX decodificadas a resolución reducida. Vive en
   la pila de App o del proceso auxiliar y se asocia al fz_context mediante
   fz_set_user_context(). */
#define PDFJPX_CACHE_ENTRIES 4
typedef struct {
    fz_image *key;
    fz_pixmap *pix;
    int reduce;
    unsigned stamp;
} PdfJpxCacheEnt;

typedef struct {
    PdfJpxCacheEnt e[PDFJPX_CACHE_ENTRIES];
    unsigned clock;
} PdfJpxCache;

void pdfjpx_cache_clear(fz_context *ctx, PdfJpxCache *cache);

/* Devuelve un dispositivo que reenvía todo al dispositivo interno, salvo
   las imágenes JPX que decodifica con OpenJPEG a resolución reducida
   (cp_reduce) cuando el tamaño destino lo permite. */
fz_device *pdfjpx_wrap_device(fz_context *ctx, fz_device *inner);

#endif
