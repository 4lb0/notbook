/*
 * pdfjpx.c — decodificación rápida de imágenes JPX para el lector PDF.
 *
 * MuPDF 1.28.7 decodifica las imágenes /JPXDecode con opj_decode() a
 * resolución completa e ignora l2factor. En la HP Mini (Atom N270) una
 * página escaneada de 1740x2001 tarda ~3-5 s en frío aunque se muestre en
 * 408x528. Acá interceptamos fill_image() con un fz_device envoltorio y
 * decodificamos la misma JPX con OpenJPEG usando cp_reduce (niveles de
 * resolución) según el tamaño real en píxeles de la página/zoom.
 *
 * Si la imagen usa una variante no soportada (submuestreo, SYCC, máscara
 * rara, etc.) se devuelve NULL y el dispositivo interno dibuja la imagen
 * original con MuPDF: el camino seguro siempre queda disponible.
 */
#include "pdfjpx.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openjpeg.h>

typedef struct {
    const unsigned char *data;
    size_t size;
    size_t pos;
} JpxMemStream;

static OPJ_SIZE_T jpx_read_cb(void *buf, OPJ_SIZE_T n, void *ud) {
    JpxMemStream *m = (JpxMemStream *)ud;
    if (m->pos >= m->size) return (OPJ_SIZE_T)-1;
    size_t left = m->size - m->pos;
    if (left > n) left = n;
    memcpy(buf, m->data + m->pos, left);
    m->pos += left;
    return left;
}

static OPJ_OFF_T jpx_skip_cb(OPJ_OFF_T n, void *ud) {
    JpxMemStream *m = (JpxMemStream *)ud;
    if (n < 0 || (size_t)n > m->size - m->pos) return (OPJ_OFF_T)-1;
    m->pos += (size_t)n;
    return n;
}

static OPJ_BOOL jpx_seek_cb(OPJ_OFF_T n, void *ud) {
    JpxMemStream *m = (JpxMemStream *)ud;
    if (n < 0 || (size_t)n > m->size) return OPJ_FALSE;
    m->pos = (size_t)n;
    return OPJ_TRUE;
}

static void jpx_info_cb(const char *msg, void *ud) { (void)msg; (void)ud; }
static void jpx_warn_cb(const char *msg, void *ud) { (void)msg; (void)ud; }
static void jpx_err_cb(const char *msg, void *ud) { (void)msg; (void)ud; }

static int jpx_choose_reduce(int iw, int ih, int tw, int th) {
    if (iw <= 0 || ih <= 0 || tw < 1 || th < 1) return 0;
    double rx = (double)iw / (double)tw;
    double ry = (double)ih / (double)th;
    double r = rx < ry ? rx : ry;
    /* Aceptamos decodificar hasta ~20% por debajo del tamaño destino:
       MuPDF interpola al escalar y visualmente es equivalente, mientras
       que bajar un nivel de resolución JPX ahorra ~3-4x de CPU. */
    r /= 0.80;
    int red = 0;
    while (r >= 2.0 && red < 4) {
        red++;
        r /= 2.0;
    }
    return red;
}

static void jpx_opj_cleanup(opj_image_t *img, opj_stream_t *st,
                            opj_codec_t *codec) {
    if (st) opj_stream_destroy(st);
    if (codec) opj_destroy_codec(codec);
    if (img) opj_image_destroy(img);
}

static fz_pixmap *jpx_decode_reduced(fz_context *ctx, const unsigned char *data,
                                     size_t size, fz_colorspace *cs, int reduce,
                                     int *out_reduce) {
    if (!data || size < 2 || reduce <= 0) return NULL;
    if (cs && fz_colorspace_is_indexed(ctx, cs)) return NULL;
    int ncs = cs ? fz_colorspace_n(ctx, cs) : 0;
    if (ncs != 1 && ncs != 3) return NULL;
    OPJ_CODEC_FORMAT format = (data[0] == 0xFF && data[1] == 0x4F)
                                  ? OPJ_CODEC_J2K
                                  : OPJ_CODEC_JP2;
    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    params.cp_reduce = (OPJ_UINT32)reduce;
    opj_codec_t *codec = opj_create_decompress(format);
    if (!codec) return NULL;
    opj_set_info_handler(codec, jpx_info_cb, NULL);
    opj_set_warning_handler(codec, jpx_warn_cb, NULL);
    opj_set_error_handler(codec, jpx_err_cb, NULL);
    if (!opj_setup_decoder(codec, &params)) {
        opj_destroy_codec(codec);
        return NULL;
    }
    JpxMemStream ms;
    ms.data = data;
    ms.size = size;
    ms.pos = 0;
    opj_stream_t *st = opj_stream_default_create(OPJ_TRUE);
    if (!st) {
        opj_destroy_codec(codec);
        return NULL;
    }
    opj_stream_set_read_function(st, jpx_read_cb);
    opj_stream_set_skip_function(st, jpx_skip_cb);
    opj_stream_set_seek_function(st, jpx_seek_cb);
    opj_stream_set_user_data(st, &ms, NULL);
    opj_stream_set_user_data_length(st, (OPJ_UINT64)size);
    opj_image_t *img = NULL;
    if (!opj_read_header(st, codec, &img) || !img) {
        jpx_opj_cleanup(img, st, codec);
        return NULL;
    }
    if ((int)img->numcomps != ncs ||
        (img->color_space != OPJ_CLRSPC_UNKNOWN &&
         img->color_space != OPJ_CLRSPC_UNSPECIFIED &&
         img->color_space != OPJ_CLRSPC_SRGB &&
         img->color_space != OPJ_CLRSPC_GRAY) ||
        img->x0 != 0 || img->y0 != 0) {
        jpx_opj_cleanup(img, st, codec);
        return NULL;
    }
    opj_image_comp_t *c0 = &img->comps[0];
    if (c0->dx != 1 || c0->dy != 1 || c0->prec != 8 || c0->sgnd ||
        c0->w == 0 || c0->h == 0 || c0->x0 != 0 || c0->y0 != 0 ||
        c0->w > 16384 || c0->h > 16384 ||
        (uint64_t)c0->w * (uint64_t)c0->h > 16u * 1024u * 1024u) {
        jpx_opj_cleanup(img, st, codec);
        return NULL;
    }
    for (int i = 1; i < (int)img->numcomps; i++) {
        opj_image_comp_t *c = &img->comps[i];
        if (c->dx != 1 || c->dy != 1 || c->prec != 8 || c->sgnd ||
            c->w != c0->w || c->h != c0->h || c->x0 != 0 || c->y0 != 0) {
            jpx_opj_cleanup(img, st, codec);
            return NULL;
        }
    }
    if (!opj_decode(codec, st, img)) {
        jpx_opj_cleanup(img, st, codec);
        return NULL;
    }
    int w = (int)c0->w, h = (int)c0->h;
    for (int i = 0; i < (int)img->numcomps; i++) {
        if (!img->comps[i].data) {
            jpx_opj_cleanup(img, st, codec);
            return NULL;
        }
    }
    fz_colorspace *use_cs = cs;
    if (!use_cs)
        use_cs = (ncs == 1) ? fz_device_gray(ctx) : fz_device_rgb(ctx);
    fz_pixmap *pix = NULL;
    fz_try(ctx) {
        pix = fz_new_pixmap(ctx, use_cs, w, h, NULL, 0);
        unsigned char *dst = pix->samples;
        size_t stride = (size_t)pix->stride;
        for (int y = 0; y < h; y++) {
            unsigned char *row = dst + (size_t)y * stride;
            for (int x = 0; x < w; x++) {
                for (int c = 0; c < ncs; c++) {
                    int v = img->comps[c].data[(size_t)y * (size_t)w + (size_t)x];
                    if (v < 0) v = 0;
                    if (v > 255) v = 255;
                    row[x * ncs + c] = (unsigned char)v;
                }
            }
        }
        if (out_reduce) *out_reduce = reduce;
    } fz_always(ctx) {
        jpx_opj_cleanup(img, st, codec);
    } fz_catch(ctx) {
        if (pix) {
            fz_drop_pixmap(ctx, pix);
            pix = NULL;
        }
        fz_rethrow(ctx);
    }
    return pix;
}

static fz_pixmap *jpx_cache_get(fz_context *ctx, PdfJpxCache *cache, fz_image *img, int reduce) {
    if (!cache) return NULL;
    for (int i = 0; i < PDFJPX_CACHE_ENTRIES; i++) {
        PdfJpxCacheEnt *e = &cache->e[i];
        if (e->key == img && e->reduce == reduce && e->pix) {
            e->stamp = ++cache->clock;
            return fz_keep_pixmap(ctx, e->pix);
        }
    }
    return NULL;
}

static void jpx_cache_put(fz_context *ctx, PdfJpxCache *cache, fz_image *img,
                          int reduce, fz_pixmap *pix) {
    if (!cache || !pix) return;
    int slot = -1;
    for (int i = 0; i < PDFJPX_CACHE_ENTRIES; i++) {
        if (!cache->e[i].key) { slot = i; break; }
    }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < PDFJPX_CACHE_ENTRIES; i++)
            if (cache->e[i].stamp < cache->e[slot].stamp) slot = i;
    }
    PdfJpxCacheEnt *e = &cache->e[slot];
    if (e->key) fz_drop_image(ctx, e->key);
    if (e->pix) fz_drop_pixmap(ctx, e->pix);
    e->key = fz_keep_image(ctx, img);
    e->pix = fz_keep_pixmap(ctx, pix);
    e->reduce = reduce;
    e->stamp = ++cache->clock;
}

void pdfjpx_cache_clear(fz_context *ctx, PdfJpxCache *cache) {
    if (!cache) return;
    for (int i = 0; i < PDFJPX_CACHE_ENTRIES; i++) {
        PdfJpxCacheEnt *e = &cache->e[i];
        if (e->pix) fz_drop_pixmap(ctx, e->pix);
        if (e->key) fz_drop_image(ctx, e->key);
        memset(e, 0, sizeof *e);
    }
    cache->clock = 0;
}

static fz_pixmap *jpx_make_mask_pixmap(fz_context *ctx, PdfJpxCache *cache,
                                        fz_image *mask, int tw, int th,
                                        int main_w, int main_h, int main_reduce) {
    (void)cache;
    if (!mask || mask->imagemask) return NULL;
    if (mask->w <= 0 || mask->h <= 0) return NULL;
    fz_pixmap *mp = NULL;
    fz_compressed_buffer *cb = fz_compressed_image_buffer(ctx, mask);
    if (cb && cb->params.type == FZ_IMAGE_JPX) {
        if (!mask->colorspace || mask->colorspace->n != 1) return NULL;
        int reduce = main_reduce;
        if (mask->w != main_w || mask->h != main_h)
            reduce = jpx_choose_reduce(mask->w, mask->h, tw, th);
        if (reduce <= 0) return NULL;
        unsigned char *data = NULL;
        size_t len = fz_buffer_storage(ctx, cb->buffer, &data);
        mp = jpx_decode_reduced(ctx, data, len, mask->colorspace, reduce, NULL);
        if (!mp) return NULL;
    } else {
        /* Para máscaras no-JPX (p. ej. JBIG2) pedimos a MuPDF el l2factor
           equivalente al de la imagen principal: así el decodificador no
           decodifica la máscara a resolución completa. El -2 evita que el
           redondeo del bucle interno de MuPDF pierda un nivel. */
        int red = main_reduce > 0 ? main_reduce : 0;
        if (red > 0) {
            int want_w = (int)(mask->w >> red) - 2;
            int want_h = (int)(mask->h >> red) - 2;
            if (want_w < 1) want_w = 1;
            if (want_h < 1) want_h = 1;
            fz_matrix mctm = fz_scale((float)want_w, (float)want_h);
            mp = fz_get_pixmap_from_image(ctx, mask, NULL, &mctm, NULL, NULL);
        } else {
            mp = fz_get_pixmap_from_image(ctx, mask, NULL, NULL, NULL, NULL);
        }
        if (!mp) return NULL;
    }
    /* Las máscaras provenientes de MuPDF pueden no traer colorspace (sólo
       n=1); si lo traen debe ser gris. */
    if (mp->n != 1 ||
        (mp->colorspace && !fz_colorspace_is_gray(ctx, mp->colorspace))) {
        fz_drop_pixmap(ctx, mp);
        return NULL;
    }
    if (mp->w != main_w || mp->h != main_h) {
        fz_pixmap *scaled = fz_scale_pixmap(ctx, mp, 0, 0, (float)main_w,
                                            (float)main_h, NULL);
        fz_drop_pixmap(ctx, mp);
        mp = scaled;
        if (!mp) return NULL;
    }
    return mp;
}

static fz_image *jpx_try_reduced(fz_context *ctx, fz_image *img, fz_matrix ctm) {
    if (!img || img->imagemask || img->use_decode || img->use_colorkey) return NULL;
    fz_compressed_buffer *cb = fz_compressed_image_buffer(ctx, img);
    if (!cb || cb->params.type != FZ_IMAGE_JPX || !cb->buffer) return NULL;
    if (img->w <= 0 || img->h <= 0) return NULL;
    double twd = hypot((double)ctm.a, (double)ctm.b);
    double thd = hypot((double)ctm.c, (double)ctm.d);
    if (twd <= 0.5 || thd <= 0.5) return NULL;
    int tw = (int)floor(twd + 0.5);
    int th = (int)floor(thd + 0.5);
    int reduce = jpx_choose_reduce(img->w, img->h, tw, th);
    if (reduce <= 0) return NULL;
    PdfJpxCache *cache = (PdfJpxCache *)fz_user_context(ctx);
    fz_pixmap *pix = jpx_cache_get(ctx, cache, img, reduce);
    if (!pix) {
        unsigned char *data = NULL;
        size_t len = fz_buffer_storage(ctx, cb->buffer, &data);
        fz_pixmap *color = jpx_decode_reduced(ctx, data, len, img->colorspace, reduce, NULL);
        if (!color) return NULL;
        if (img->mask) {
            fz_pixmap *mask_pix = jpx_make_mask_pixmap(ctx, cache, img->mask,
                                                       tw, th, color->w, color->h, reduce);
            if (!mask_pix) {
                fz_drop_pixmap(ctx, color);
                return NULL;
            }
            fz_pixmap *combined = NULL;
            fz_try(ctx) {
                combined = fz_new_pixmap_from_color_and_mask(ctx, color, mask_pix);
            } fz_always(ctx) {
                fz_drop_pixmap(ctx, mask_pix);
                fz_drop_pixmap(ctx, color);
            } fz_catch(ctx) {
                combined = NULL;
            }
            color = combined;
            if (!color) return NULL;
        }
        pix = color;
        if (cache) jpx_cache_put(ctx, cache, img, reduce, pix);
    }
    if (!pix) return NULL;
    fz_try(ctx) {
        fz_image *repl = fz_new_image_from_pixmap(ctx, pix, NULL);
        repl->interpolate = img->interpolate;
        fz_drop_pixmap(ctx, pix);
        return repl;
    } fz_catch(ctx) {
        fz_drop_pixmap(ctx, pix);
        fz_rethrow(ctx);
    }
    return NULL;
}

typedef struct {
    fz_device super;
    fz_device *inner;
} JpxDevice;

static void jpxdev_close(fz_context *ctx, fz_device *dev) {
    JpxDevice *jd = (JpxDevice *)dev;
    if (jd->inner) fz_close_device(ctx, jd->inner);
}

static void jpxdev_drop(fz_context *ctx, fz_device *dev) {
    JpxDevice *jd = (JpxDevice *)dev;
    if (jd->inner) {
        fz_drop_device(ctx, jd->inner);
        jd->inner = NULL;
    }
}

static void jpxdev_fill_path(fz_context *ctx, fz_device *dev, const fz_path *path, int even_odd, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->fill_path) in->fill_path(ctx, in, path, even_odd, ctm, cs, color, alpha, cp);
}
static void jpxdev_stroke_path(fz_context *ctx, fz_device *dev, const fz_path *path, const fz_stroke_state *st, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->stroke_path) in->stroke_path(ctx, in, path, st, ctm, cs, color, alpha, cp);
}
static void jpxdev_clip_path(fz_context *ctx, fz_device *dev, const fz_path *path, int even_odd, fz_matrix ctm, fz_rect sc) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->clip_path) in->clip_path(ctx, in, path, even_odd, ctm, sc);
}
static void jpxdev_clip_stroke_path(fz_context *ctx, fz_device *dev, const fz_path *path, const fz_stroke_state *st, fz_matrix ctm, fz_rect sc) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->clip_stroke_path) in->clip_stroke_path(ctx, in, path, st, ctm, sc);
}
static void jpxdev_fill_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->fill_text) in->fill_text(ctx, in, text, ctm, cs, color, alpha, cp);
}
static void jpxdev_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *st, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->stroke_text) in->stroke_text(ctx, in, text, st, ctm, cs, color, alpha, cp);
}
static void jpxdev_clip_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_rect sc) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->clip_text) in->clip_text(ctx, in, text, ctm, sc);
}
static void jpxdev_clip_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *st, fz_matrix ctm, fz_rect sc) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->clip_stroke_text) in->clip_stroke_text(ctx, in, text, st, ctm, sc);
}
static void jpxdev_ignore_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->ignore_text) in->ignore_text(ctx, in, text, ctm);
}
static void jpxdev_fill_shade(fz_context *ctx, fz_device *dev, fz_shade *shd, fz_matrix ctm, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->fill_shade) in->fill_shade(ctx, in, shd, ctm, alpha, cp);
}
static void jpxdev_fill_image(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (!in->fill_image) return;
    fz_image *repl = NULL;
    fz_try(ctx) {
        repl = jpx_try_reduced(ctx, img, ctm);
    } fz_catch(ctx) {
        repl = NULL;
    }
    if (repl) {
        in->fill_image(ctx, in, repl, ctm, alpha, cp);
        fz_drop_image(ctx, repl);
    } else {
        in->fill_image(ctx, in, img, ctm, alpha, cp);
    }
}
static void jpxdev_fill_image_mask(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->fill_image_mask) in->fill_image_mask(ctx, in, img, ctm, cs, color, alpha, cp);
}
static void jpxdev_clip_image_mask(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, fz_rect sc) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->clip_image_mask) in->clip_image_mask(ctx, in, img, ctm, sc);
}
static void jpxdev_pop_clip(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->pop_clip) in->pop_clip(ctx, in);
}
static void jpxdev_begin_mask(fz_context *ctx, fz_device *dev, fz_rect area, int luminosity, fz_colorspace *cs, const float *bc, fz_color_params cp) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->begin_mask) in->begin_mask(ctx, in, area, luminosity, cs, bc, cp);
}
static void jpxdev_end_mask(fz_context *ctx, fz_device *dev, fz_function *fn) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_mask) in->end_mask(ctx, in, fn);
}
static void jpxdev_begin_group(fz_context *ctx, fz_device *dev, fz_rect area, fz_colorspace *cs, int isolated, int knockout, int blendmode, float alpha) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->begin_group) in->begin_group(ctx, in, area, cs, isolated, knockout, blendmode, alpha);
}
static void jpxdev_end_group(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_group) in->end_group(ctx, in);
}
static int jpxdev_begin_tile(fz_context *ctx, fz_device *dev, fz_rect area, fz_rect view, float xstep, float ystep, fz_matrix ctm, int id, int doc_id) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    return in->begin_tile ? in->begin_tile(ctx, in, area, view, xstep, ystep, ctm, id, doc_id) : 0;
}
static void jpxdev_end_tile(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_tile) in->end_tile(ctx, in);
}
static void jpxdev_render_flags(fz_context *ctx, fz_device *dev, int set, int clear) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->render_flags) in->render_flags(ctx, in, set, clear);
}
static void jpxdev_set_default_colorspaces(fz_context *ctx, fz_device *dev, fz_default_colorspaces *dcs) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->set_default_colorspaces) in->set_default_colorspaces(ctx, in, dcs);
}
static void jpxdev_begin_layer(fz_context *ctx, fz_device *dev, const char *name) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->begin_layer) in->begin_layer(ctx, in, name);
}
static void jpxdev_end_layer(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_layer) in->end_layer(ctx, in);
}
static void jpxdev_begin_structure(fz_context *ctx, fz_device *dev, fz_structure st, const char *raw, int idx) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->begin_structure) in->begin_structure(ctx, in, st, raw, idx);
}
static void jpxdev_end_structure(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_structure) in->end_structure(ctx, in);
}
static void jpxdev_begin_metatext(fz_context *ctx, fz_device *dev, fz_metatext meta, const char *text) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->begin_metatext) in->begin_metatext(ctx, in, meta, text);
}
static void jpxdev_end_metatext(fz_context *ctx, fz_device *dev) {
    fz_device *in = ((JpxDevice *)dev)->inner;
    if (in->end_metatext) in->end_metatext(ctx, in);
}

fz_device *pdfjpx_wrap_device(fz_context *ctx, fz_device *inner) {
    JpxDevice *jd = fz_new_derived_device(ctx, JpxDevice);
    jd->inner = inner;
    fz_device *dev = &jd->super;
    dev->close_device = jpxdev_close;
    dev->drop_device = jpxdev_drop;
    dev->fill_path = jpxdev_fill_path;
    dev->stroke_path = jpxdev_stroke_path;
    dev->clip_path = jpxdev_clip_path;
    dev->clip_stroke_path = jpxdev_clip_stroke_path;
    dev->fill_text = jpxdev_fill_text;
    dev->stroke_text = jpxdev_stroke_text;
    dev->clip_text = jpxdev_clip_text;
    dev->clip_stroke_text = jpxdev_clip_stroke_text;
    dev->ignore_text = jpxdev_ignore_text;
    dev->fill_shade = jpxdev_fill_shade;
    dev->fill_image = jpxdev_fill_image;
    dev->fill_image_mask = jpxdev_fill_image_mask;
    dev->clip_image_mask = jpxdev_clip_image_mask;
    dev->pop_clip = jpxdev_pop_clip;
    dev->begin_mask = jpxdev_begin_mask;
    dev->end_mask = jpxdev_end_mask;
    dev->begin_group = jpxdev_begin_group;
    dev->end_group = jpxdev_end_group;
    dev->begin_tile = jpxdev_begin_tile;
    dev->end_tile = jpxdev_end_tile;
    dev->render_flags = jpxdev_render_flags;
    dev->set_default_colorspaces = jpxdev_set_default_colorspaces;
    dev->begin_layer = jpxdev_begin_layer;
    dev->end_layer = jpxdev_end_layer;
    dev->begin_structure = jpxdev_begin_structure;
    dev->end_structure = jpxdev_end_structure;
    dev->begin_metatext = jpxdev_begin_metatext;
    dev->end_metatext = jpxdev_end_metatext;
    return dev;
}
