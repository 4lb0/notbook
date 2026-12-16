/*
 * seed — genera en tiempo de build la caché inicial de la biblioteca:
 *   - portadas 100x150 BMP por libro (<out>/covers/<sha256>.bmp)
 *   - índice TSV (<out>/index.tsv) con id, tamaño, mtime, path, título, autor
 * Así el arranque en la netbook no tiene que hashear 140 MB ni renderizar
 * portadas con MuPDF.
 */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <mupdf/fitz.h>
#include "sha256.h"

#define COVER_W 100
#define COVER_H 150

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

static void render_cover(fz_context *ctx, const char *epub, const char *out) {
    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    fz_var(doc); fz_var(page); fz_var(pix);
    fz_try(ctx) {
        doc = fz_open_document(ctx, epub);
        fz_layout_document(ctx, doc, 300, 450, 20);
        if (fz_count_pages(ctx, doc) < 1) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        page = fz_load_page(ctx, doc, 0);
        pix = fz_new_pixmap_from_page(ctx, page,
                fz_scale((float)COVER_W / 300.0f, (float)COVER_H / 450.0f),
                fz_device_rgb(ctx), 0);
        write_bmp(out, pix);
    } fz_always(ctx) {
        if (pix) fz_drop_pixmap(ctx, pix);
        if (page) fz_drop_page(ctx, page);
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        fprintf(stderr, "seed: portada %s: %s\n", epub, fz_caught_message(ctx));
    }
}

static void read_meta(fz_context *ctx, const char *path, char *title, char *author) {
    fz_document *doc = NULL;
    char buf[1024];
    title[0] = 0; author[0] = 0;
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
    if (argc != 3) {
        fprintf(stderr, "uso: %s <books-dir> <out-dir>\n", argv[0]);
        return 1;
    }
    const char *books = argv[1];
    const char *outdir = argv[2];
    char covdir[1024], idxpath[1024];
    snprintf(covdir, sizeof covdir, "%s/covers", outdir);
    snprintf(idxpath, sizeof idxpath, "%s/index.tsv", outdir);
    mkdir(outdir, 0755);
    mkdir(covdir, 0755);

    fz_context *ctx = fz_new_context(NULL, NULL, FZ_STORE_UNLIMITED);
    if (!ctx) return 1;
    fz_set_warning_callback(ctx, quiet_cb, NULL);
    fz_set_error_callback(ctx, quiet_cb, NULL);
    fz_register_document_handlers(ctx);

    FILE *idx = fopen(idxpath, "wb");
    if (!idx) { perror(idxpath); return 1; }

    DIR *d = opendir(books);
    if (!d) { perror(books); return 1; }
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!ends_epub(de->d_name)) continue;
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
