/*
 * seed — genera en tiempo de build la caché inicial de la biblioteca:
 *   - portadas 100x150 BMP por libro (<out>/covers/<sha256>.bmp)
 *   - índice TSV (<out>/index.tsv) con id, tamaño, mtime, path, título, autor
 * Así el arranque en la netbook no tiene que hashear 140 MB ni renderizar
 * portadas con MuPDF.
 */
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mupdf/fitz.h>
#include "sha256.h"
#include "bookmeta.h"

#define COVER_W 100
#define COVER_H 150
#define LAYOUT_VERSION 1
#define CONTENT_W 700
#define CONTENT_H 528
#define FONT_SIZE 18
#define LINE_HEIGHT 175
#define MAX_OUTLINE 400

static const char *g_font_root = "";

static const char *serif_rel(int bold, int italic) {
    if (bold && italic) return "/usr/share/fonts/merriweather/Merriweather-BoldItalic.otf";
    if (bold) return "/usr/share/fonts/merriweather/Merriweather-Bold.otf";
    if (italic) return "/usr/share/fonts/merriweather/Merriweather-Italic.otf";
    return "/usr/share/fonts/merriweather/Merriweather-Regular.otf";
}
static const char *sans_rel(int bold, int italic) {
    if (bold && italic) return "/usr/share/fonts/dejavu/DejaVuSans-BoldOblique.ttf";
    if (bold) return "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf";
    if (italic) return "/usr/share/fonts/dejavu/DejaVuSans-Oblique.ttf";
    return "/usr/share/fonts/dejavu/DejaVuSans.ttf";
}
static const char *mono_rel(int bold, int italic) {
    if (bold && italic) return "/usr/share/fonts/dejavu/DejaVuSansMono-BoldOblique.ttf";
    if (bold) return "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf";
    if (italic) return "/usr/share/fonts/dejavu/DejaVuSansMono-Oblique.ttf";
    return "/usr/share/fonts/dejavu/DejaVuSansMono.ttf";
}
static int root_access(const char *rel) {
    char path[1400];
    snprintf(path, sizeof path, "%s%s", g_font_root, rel);
    return access(path, R_OK) == 0;
}
static fz_font *seed_load_system_font(fz_context *ctx, const char *name, int bold, int italic, int needs_exact) {
    (void)needs_exact;
    char low[128];
    size_t i;
    for (i = 0; name && name[i] && i + 1 < sizeof low; i++)
        low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = 0;
    const char *rel;
    if (strstr(low, "mono") || strstr(low, "courier") || strstr(low, "consol"))
        rel = mono_rel(bold, italic);
    else if (strstr(low, "sans") || strstr(low, "arial") || strstr(low, "helv") ||
             strstr(low, "verdana") || strstr(low, "inter"))
        rel = sans_rel(bold, italic);
    else
        rel = serif_rel(bold, italic);
    if (!root_access(rel)) return NULL;
    char path[1400];
    snprintf(path, sizeof path, "%s%s", g_font_root, rel);
    return fz_new_font_from_file(ctx, name ? name : "font", path, 0, 0);
}
static fz_font *seed_load_fallback_font(fz_context *ctx, int script, int language, int serif, int bold, int italic) {
    (void)script; (void)language;
    const char *rel = serif ? serif_rel(bold, italic) : sans_rel(bold, italic);
    if (!root_access(rel)) return NULL;
    char path[1400];
    snprintf(path, sizeof path, "%s%s", g_font_root, rel);
    return fz_new_font_from_file(ctx, "fallback", path, 0, 0);
}

static void collapse_spaces(char *s) {
    char *r = s, *w = s;
    int last_space = 1;
    for (; *r; r++) {
        unsigned char c = (unsigned char)*r;
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (c == ' ') {
            if (!last_space) *w++ = ' ';
            last_space = 1;
        } else {
            *w++ = (char)c;
            last_space = 0;
        }
    }
    while (w > s && w[-1] == ' ') w--;
    *w = 0;
}

static void sanitize_field(const char *in, char *out, size_t outsz) {
    size_t i = 0;
    for (; *in && i + 1 < outsz; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        out[i++] = (char)c;
    }
    out[i] = 0;
    collapse_spaces(out);
}

static int ends_epub(const char *name) {
    size_t n = strlen(name);
    return n > 5 && strcasecmp(name + n - 5, ".epub") == 0;
}

static int ends_pdf(const char *name) {
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".pdf") == 0;
}

static int ends_book(const char *name) {
    return ends_epub(name) || ends_pdf(name);
}

static void write_bmp(const char *path, fz_pixmap *pix) {
    int w = pix->w, h = pix->h;
    int row = (w * 3 + 3) & ~3;
    int datasize = row * h;
    unsigned char hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    unsigned v = 54 + (unsigned)datasize;
    hdr[2] = v & 0xff; hdr[3] = (v >> 8) & 0xff; hdr[4] = (v >> 16) & 0xff; hdr[5] = (v >> 24) & 0xff;
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = w & 0xff; hdr[19] = (w >> 8) & 0xff; hdr[20] = (w >> 16) & 0xff; hdr[21] = (w >> 24) & 0xff;
    hdr[22] = h & 0xff; hdr[23] = (h >> 8) & 0xff; hdr[24] = (h >> 16) & 0xff; hdr[25] = (h >> 24) & 0xff;
    hdr[26] = 1;
    hdr[28] = 24;
    hdr[34] = datasize & 0xff; hdr[35] = (datasize >> 8) & 0xff;
    hdr[36] = (datasize >> 16) & 0xff; hdr[37] = (datasize >> 24) & 0xff;
    hdr[38] = 0x13; hdr[39] = 0x0b; /* ~2835 px/m */
    hdr[42] = 0x13; hdr[43] = 0x0b;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(hdr, 1, sizeof hdr, f);
    unsigned char *line = calloc(1, (size_t)row);
    for (int y = h - 1; y >= 0; y--) {
        const unsigned char *src = pix->samples + (size_t)y * pix->stride;
        for (int x = 0; x < w; x++) {
            line[x * 3 + 0] = src[x * 3 + 2];
            line[x * 3 + 1] = src[x * 3 + 1];
            line[x * 3 + 2] = src[x * 3 + 0];
        }
        fwrite(line, 1, (size_t)row, f);
    }
    free(line);
    fclose(f);
}

/* Genera la caché de layout para los ajustes por defecto (tema Sepia,
   fuente 18 px, interlineado 1.75): acelerador EPUB de MuPDF (conteo de
   páginas por capítulo) y outline con páginas resueltas. Así el primer
   arranque no tiene que reflowear el libro completo. */
typedef struct {
    char title[200];
    int page;
    int depth;
} SeedOutline;

static void flatten_seed_outline(fz_context *ctx, fz_document *doc, fz_outline *o,
                                 SeedOutline *out, int *count, int depth) {
    for (; o && *count < MAX_OUTLINE; o = o->next) {
        if (o->title && o->title[0]) {
            SeedOutline *it = &out[(*count)++];
            snprintf(it->title, sizeof it->title, "%s", o->title);
            collapse_spaces(it->title);
            int pg = -1;
            fz_try(ctx) {
                if (o->uri && o->uri[0]) {
                    float x = 0, y = 0;
                    fz_location loc = fz_resolve_link(ctx, doc, o->uri, &x, &y);
                    pg = fz_page_number_from_location(ctx, doc, loc);
                }
                if (pg < 0 && o->page.chapter >= 0)
                    pg = fz_page_number_from_location(ctx, doc, o->page);
            } fz_catch(ctx) {
                if (pg < 0) pg = 0;
            }
            if (pg < 0) pg = 0;
            it->page = pg;
            it->depth = depth;
        }
        if (o->down) flatten_seed_outline(ctx, doc, o->down, out, count, depth + 1);
    }
}

static void generate_layout_cache(fz_context *ctx, const char *path, const char *outdir,
                                  const char *id) {
    int is_pdf = ends_pdf(path);
    char cache_dir[1200], accel_name[160], accel_path[1400];
    char outline_name[160], outline_path[1400];
    char accel_sig[32], outline_sig[32];
    snprintf(accel_sig, sizeof accel_sig, "%d-%d-v%d", FONT_SIZE, LINE_HEIGHT, LAYOUT_VERSION);
    if (is_pdf)
        snprintf(outline_sig, sizeof outline_sig, "pdf-v1");
    else
        snprintf(outline_sig, sizeof outline_sig, "%d-%d-v%d", FONT_SIZE, LINE_HEIGHT, LAYOUT_VERSION);
    snprintf(cache_dir, sizeof cache_dir, "%s/cache", outdir);
    snprintf(accel_name, sizeof accel_name, "%s.%s.accel", id, accel_sig);
    snprintf(outline_name, sizeof outline_name, "%s.%s.outline", id, outline_sig);
    snprintf(accel_path, sizeof accel_path, "%s/%s", cache_dir, accel_name);
    snprintf(outline_path, sizeof outline_path, "%s/%s", cache_dir, outline_name);
    /* PDF: sólo outline (sin CSS/layout/acelerador de EPUB). */
    if (access(outline_path, R_OK) == 0 &&
        (is_pdf || access(accel_path, R_OK) == 0)) return;

    fz_document *doc = NULL;
    fz_outline *outline = NULL;
    fz_var(doc);
    fz_var(outline);
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
        if (!is_pdf) {
            char css[512];
            snprintf(css, sizeof css,
                     "* { font-family: Merriweather !important; color: #%02x%02x%02x !important; "
                     "background-color: transparent !important; } "
                     "body { background-color: #%02x%02x%02x !important; line-height: %.2f !important; }",
                     0x3a, 0x2a, 0x1a, 0xef, 0xe0, 0xc6, (double)LINE_HEIGHT / 100.0);
            fz_style_document(ctx, doc, 1, css);
            fz_layout_document(ctx, doc, CONTENT_W, CONTENT_H, (float)FONT_SIZE);
        }
        int total = fz_count_pages(ctx, doc);
        if (total <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        SeedOutline *items = calloc(MAX_OUTLINE, sizeof(SeedOutline));
        int nitems = 0;
        fz_try(ctx) {
            outline = fz_load_outline(ctx, doc);
        } fz_catch(ctx) {
            outline = NULL;
        }
        if (outline && items) {
            flatten_seed_outline(ctx, doc, outline, items, &nitems, 0);
        }
        if (outline) { fz_drop_outline(ctx, outline); outline = NULL; }
        if (items) {
            FILE *f = fopen(outline_path, "wb");
            if (f) {
                fprintf(f, "%s\n", outline_sig);
                for (int i = 0; i < nitems; i++)
                    fprintf(f, "%d\t%d\t%s\n", items[i].page, items[i].depth, items[i].title);
                fclose(f);
            }
            free(items);
        }
        if (!is_pdf && fz_document_supports_accelerator(ctx, doc)) {
            char tmp[1420];
            snprintf(tmp, sizeof tmp, "%s.tmp", accel_path);
            fz_try(ctx) {
                fz_save_accelerator(ctx, doc, tmp);
                if (rename(tmp, accel_path) != 0) unlink(tmp);
            } fz_catch(ctx) {
                unlink(tmp);
            }
        }
    } fz_always(ctx) {
        if (outline) fz_drop_outline(ctx, outline);
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        fprintf(stderr, "seed: layout %s: %s\n", path, fz_caught_message(ctx));
    }
}

/* Rechaza páginas vacías (casi todo blanco o casi uniformes): la app
   generará el placeholder con la inicial y no se cachea un BMP en blanco. */
static int pixmap_is_blank(fz_pixmap *pix) {
    if (!pix || pix->w <= 0 || pix->h <= 0 || pix->n < 3) return 1;
    long long total = (long long)pix->w * pix->h;
    long long white = 0, sum_r = 0, sum_g = 0, sum_b = 0, sum_sq = 0;
    int n = pix->n;
    for (int y = 0; y < pix->h; y++) {
        const unsigned char *row = pix->samples + (size_t)y * pix->stride;
        for (int x = 0; x < pix->w; x++) {
            unsigned r = row[x * n + 0], g = row[x * n + 1], b = row[x * n + 2];
            if (r >= 240 && g >= 240 && b >= 240) white++;
            sum_r += r; sum_g += g; sum_b += b;
            sum_sq += (long long)r * r + (long long)g * g + (long long)b * b;
        }
    }
    if (white * 1000 >= total * 995) return 1;
    long long nc = total * 3;
    long long S = sum_r + sum_g + sum_b;
    return sum_sq * nc - S * S < 36 * nc * nc;
}

static void render_cover(fz_context *ctx, const char *path, const char *out) {
    int is_pdf = ends_pdf(path);
    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    fz_device *dev = NULL;
    fz_var(doc); fz_var(page); fz_var(pix); fz_var(dev);
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
        if (!is_pdf) fz_layout_document(ctx, doc, 300, 450, 20);
        if (fz_count_pages(ctx, doc) < 1) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        page = fz_load_page(ctx, doc, 0);
        if (is_pdf) {
            fz_rect rect = fz_bound_page(ctx, page);
            float bw = rect.x1 - rect.x0, bh = rect.y1 - rect.y0;
            if (bw <= 0 || bh <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            float sx = (float)COVER_W / bw, sy = (float)COVER_H / bh;
            float scale = sx < sy ? sx : sy;
            fz_irect cb = fz_irect_from_rect(fz_make_rect(0, 0,
                    (float)COVER_W, (float)COVER_H));
            pix = fz_new_pixmap_with_bbox(ctx, fz_device_rgb(ctx), cb, NULL, 0);
            fz_clear_pixmap_with_value(ctx, pix, 255);
            fz_matrix m = fz_scale(scale, scale);
            m.e = (float)COVER_W / 2.0f - (rect.x0 + bw / 2.0f) * scale;
            m.f = (float)COVER_H / 2.0f - (rect.y0 + bh / 2.0f) * scale;
            dev = fz_new_draw_device(ctx, m, pix);
            fz_run_page(ctx, page, dev, fz_identity, NULL);
            fz_close_device(ctx, dev);
            fz_drop_device(ctx, dev);
            dev = NULL;
        } else {
            pix = fz_new_pixmap_from_page(ctx, page,
                    fz_scale((float)COVER_W / 300.0f, (float)COVER_H / 450.0f),
                    fz_device_rgb(ctx), 0);
        }
        if (!pixmap_is_blank(pix)) write_bmp(out, pix);
    } fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (pix) fz_drop_pixmap(ctx, pix);
        if (page) fz_drop_page(ctx, page);
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        fprintf(stderr, "seed: portada %s: %s\n", path, fz_caught_message(ctx));
    }
}

static void read_meta(fz_context *ctx, const char *path, char *title, char *author) {
    fz_document *doc = NULL;
    char buf[1024];
    title[0] = 0; author[0] = 0;
    if (ends_epub(path) &&
        bookmeta_read_epub(ctx, path, title, 512, author, 512) == 0)
        return;
    fz_var(doc);
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
        if (fz_lookup_metadata(ctx, doc, FZ_META_INFO_TITLE, buf, sizeof buf) > 0)
            snprintf(title, 512, "%s", buf);
        if (fz_lookup_metadata(ctx, doc, FZ_META_INFO_AUTHOR, buf, sizeof buf) > 0)
            snprintf(author, 512, "%s", buf);
    } fz_always(ctx) {
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
    }
}

static void author_cleanup(char *author) {
    char *p;
    while ((p = strstr(author, " / ")) != NULL) {
        *p = ',';
        memmove(p + 2, p + 3, strlen(p + 3) + 1);
    }
    collapse_spaces(author);
}

static void fill_from_filename(const char *path, char *title, char *author) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char stem[512];
    snprintf(stem, sizeof stem, "%s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    char *sep = strstr(stem, " - ");
    if (sep && (!title[0] || !author[0])) {
        if (sep[3]) {
            if (!author[0]) snprintf(author, 512, "%s", sep + 3);
        }
        *sep = 0;
        if (!title[0]) snprintf(title, 512, "%s", stem);
    } else if (!title[0]) {
        snprintf(title, 512, "%s", stem);
    }
    if (!author[0]) snprintf(author, 512, "Sin autor");
}

static void quiet_cb(void *user, const char *msg) {
    (void)user; (void)msg;
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "uso: %s <books-dir> <out-dir> [font-root]\n", argv[0]);
        return 1;
    }
    const char *books = argv[1];
    const char *outdir = argv[2];
    if (argc == 4) g_font_root = argv[3];
    char covdir[1024], cachedir[1024], idxpath[1024];
    snprintf(covdir, sizeof covdir, "%s/covers", outdir);
    snprintf(cachedir, sizeof cachedir, "%s/cache", outdir);
    snprintf(idxpath, sizeof idxpath, "%s/index.tsv", outdir);
    mkdir(outdir, 0755);
    mkdir(covdir, 0755);
    mkdir(cachedir, 0755);

    fz_context *ctx = fz_new_context(NULL, NULL, 128 << 20);
    if (!ctx) return 1;
    fz_set_warning_callback(ctx, quiet_cb, NULL);
    fz_set_error_callback(ctx, quiet_cb, NULL);
    fz_register_document_handlers(ctx);
    fz_install_load_system_font_funcs(ctx, seed_load_system_font, NULL, seed_load_fallback_font);

    FILE *idx = fopen(idxpath, "wb");
    if (!idx) { perror(idxpath); return 1; }
    fprintf(idx, "%s\n", BOOKMETA_INDEX_HEADER);

    DIR *d = opendir(books);
    if (!d) { perror(books); return 1; }
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!ends_book(de->d_name)) continue;
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", books, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        char id[65];
        if (sha256_file(path, id) != 0) continue;
        char title[512], author[512];
        read_meta(ctx, path, title, author);
        sanitize_field(title, title, sizeof title);
        sanitize_field(author, author, sizeof author);
        author_cleanup(author);
        if (!title[0] || !author[0] || strcmp(author, "Sin autor") == 0)
            fill_from_filename(path, title, author);
        if (!title[0]) snprintf(title, sizeof title, "Sin título");
        if (!author[0]) snprintf(author, sizeof author, "Sin autor");
        char covpath[1200];
        snprintf(covpath, sizeof covpath, "%s/%s.bmp", covdir, id);
        if (access(covpath, R_OK) != 0)
            render_cover(ctx, path, covpath);
        generate_layout_cache(ctx, path, outdir, id);
        fprintf(idx, "%s\t%lld\t%lld\t/data/books/%s\t%s\t%s\n",
                id, (long long)st.st_size, (long long)st.st_mtime, de->d_name, title, author);
        count++;
    }
    closedir(d);
    fclose(idx);
    fprintf(stderr, "seed: %d libros, índice %s\n", count, idxpath);
    if (ctx) fz_drop_context(ctx);
    return 0;
}
