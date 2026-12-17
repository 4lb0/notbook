/* Metadatos de EPUB leídos directamente del OPF.
 *
 * En Alpine x86 (char con signo) fz_lookup_metadata() de MuPDF devuelve los
 * títulos/autores del EPUB reemplazando cada carácter no ASCII por un espacio
 * ("Operación" -> "Operaci n"), mientras que el XML del OPF se parsea bien
 * con fz_xml. Leemos container.xml + OPF por nuestra cuenta para evitarlo. */
#include "bookmeta.h"
#include <stdio.h>
#include <string.h>

static int tag_matches(const char *tag, const char *want) {
    if (!tag) return 0;
    const char *colon = strrchr(tag, ':');
    return strcmp(colon ? colon + 1 : tag, want) == 0;
}

static int has_suffix_ci(const char *s, const char *suf) {
    size_t n = strlen(s), m = strlen(suf);
    if (n <= m) return 0;
    for (size_t i = 0; i < m; i++) {
        unsigned char a = (unsigned char)s[n - m + i];
        unsigned char b = (unsigned char)suf[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

static void append_text(char *out, size_t outsz, size_t *used, const char *s) {
    if (!s || !*s || *used + 1 >= outsz) return;
    size_t n = strlen(s);
    if (*used + n >= outsz) n = outsz - 1 - *used;
    memcpy(out + *used, s, n);
    *used += n;
    out[*used] = 0;
}

static void collect_text(fz_xml *node, char *out, size_t outsz, size_t *used) {
    for (; node; node = fz_xml_next(node)) {
        if (!fz_xml_tag(node)) {
            char *t = fz_xml_text(node);
            if (t) append_text(out, outsz, used, t);
        } else {
            fz_xml *d = fz_xml_down(node);
            if (d) collect_text(d, out, outsz, used);
        }
    }
}

static void element_text(fz_xml *el, char *out, size_t outsz) {
    out[0] = 0;
    if (!el) return;
    size_t used = 0;
    fz_xml *d = fz_xml_down(el);
    if (d) collect_text(d, out, outsz, &used);
    out[used < outsz ? used : outsz - 1] = 0;
}

static void find_first_text(fz_xml *node, const char *want, char *out, size_t outsz) {
    for (; node && !out[0]; node = fz_xml_next(node)) {
        const char *tag = fz_xml_tag(node);
        if (tag && tag_matches(tag, want)) {
            element_text(node, out, outsz);
            if (out[0]) return;
        }
        fz_xml *d = fz_xml_down(node);
        if (d) find_first_text(d, want, out, outsz);
    }
}

static fz_xml *find_tag(fz_xml *node, const char *want) {
    for (; node; node = fz_xml_next(node)) {
        const char *tag = fz_xml_tag(node);
        if (tag && tag_matches(tag, want)) return node;
        fz_xml *d = fz_xml_down(node);
        fz_xml *r = d ? find_tag(d, want) : NULL;
        if (r) return r;
    }
    return NULL;
}

static int find_rootfile_path(fz_xml *node, char *out, size_t outsz) {
    for (; node; node = fz_xml_next(node)) {
        const char *tag = fz_xml_tag(node);
        if (tag && tag_matches(tag, "rootfile")) {
            const char *fp = fz_xml_att(node, "full-path");
            if (fp && *fp && strlen(fp) < outsz) {
                snprintf(out, outsz, "%s", fp);
                return 1;
            }
        }
        fz_xml *d = fz_xml_down(node);
        if (d && find_rootfile_path(d, out, outsz)) return 1;
    }
    return 0;
}

int bookmeta_read_epub(fz_context *ctx, const char *path,
                       char *title, size_t title_sz,
                       char *author, size_t author_sz) {
    if (title && title_sz) title[0] = 0;
    if (author && author_sz) author[0] = 0;
    fz_archive *zip = NULL;
    fz_xml *container = NULL;
    fz_xml *opf = NULL;
    int rc = -1;
    char opf_name[512] = "";
    fz_var(zip);
    fz_var(container);
    fz_var(opf);
    fz_try(ctx) {
        zip = fz_open_zip_archive(ctx, path);
        if (!zip) fz_throw(ctx, FZ_ERROR_GENERIC, "no es un ZIP");
        if (fz_has_archive_entry(ctx, zip, "META-INF/container.xml")) {
            container = fz_parse_xml_archive_entry(ctx, zip, "META-INF/container.xml", 0);
            if (container) find_rootfile_path(container, opf_name, sizeof opf_name);
        }
        if (!opf_name[0]) {
            int n = fz_count_archive_entries(ctx, zip);
            for (int i = 0; i < n; i++) {
                const char *e = fz_list_archive_entry(ctx, zip, i);
                if (e && has_suffix_ci(e, ".opf") && strlen(e) < sizeof opf_name) {
                    snprintf(opf_name, sizeof opf_name, "%s", e);
                    break;
                }
            }
        }
        if (!opf_name[0]) fz_throw(ctx, FZ_ERROR_GENERIC, "EPUB sin OPF");
        opf = fz_parse_xml_archive_entry(ctx, zip, opf_name, 0);
        if (!opf) fz_throw(ctx, FZ_ERROR_GENERIC, "no pude leer el OPF");
        fz_xml *meta = find_tag(opf, "metadata");
        fz_xml *scope = meta ? meta : opf;
        if (title && title_sz) find_first_text(scope, "title", title, title_sz);
        if (author && author_sz) find_first_text(scope, "creator", author, author_sz);
        rc = 0;
    } fz_always(ctx) {
        if (container) fz_drop_xml(ctx, container);
        if (opf) fz_drop_xml(ctx, opf);
        if (zip) fz_drop_archive(ctx, zip);
    } fz_catch(ctx) {
        rc = -1;
    }
    return rc;
}
