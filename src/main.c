/*
 * ereader — lector de EPUB minimalista (Alpine + SDL2 + MuPDF)
 * v1: biblioteca, búsqueda por título/autor, lectura, progreso por libro,
 *     tema, brillo, sync rsync on-demand, estado en tmpfs + volcado a disco.
 */
#define _GNU_SOURCE
#include <SDL.h>
#include <SDL_ttf.h>
#include <mupdf/fitz.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sha256.h"

#define WIN_W 1024
#define WIN_H 600

#define PAGE_X 56
#define PAGE_Y 28
#define CONTENT_W (WIN_W - 2 * PAGE_X)
#define CONTENT_H 528
#define FONT_EM 16.0f

#define BOOKS_DIR "/data/books"
#define RUN_DIR "/run/ereader"
#define PROGRESS_DIR RUN_DIR "/progress"
#define COVERS_DIR RUN_DIR "/covers"
#define INDEX_FILE RUN_DIR "/index.tsv"
#define SETTINGS_FILE RUN_DIR "/settings.json"
#define LAST_FILE RUN_DIR "/last"
#define BRIGHTNESS_FILE RUN_DIR "/brightness"
#define FLUSH_BIN "/usr/local/bin/ereader-flush"
#define SYNC_BIN "/usr/local/bin/ereader-sync"
#define DISK_BIN "/usr/local/bin/ereader-disk"

#define FLUSH_INTERVAL_MS 30000
#define BATTERY_POLL_MS 15000
#define LOW_BATTERY_PCT 10
#define OSD_MS 1600

#define FONT_UI "/usr/share/fonts/inter/InterVariable.ttf"
#define FONT_SERIF_R "/usr/share/fonts/merriweather/Merriweather-Regular.otf"
#define FONT_SERIF_B "/usr/share/fonts/merriweather/Merriweather-Bold.otf"
#define FONT_SERIF_I "/usr/share/fonts/merriweather/Merriweather-Italic.otf"
#define FONT_SERIF_BI "/usr/share/fonts/merriweather/Merriweather-BoldItalic.otf"
#define FONT_DJV_R "/usr/share/fonts/dejavu/DejaVuSans.ttf"
#define FONT_DJV_B "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf"
#define FONT_DJV_I "/usr/share/fonts/dejavu/DejaVuSans-Oblique.ttf"
#define FONT_DJV_BI "/usr/share/fonts/dejavu/DejaVuSans-BoldOblique.ttf"
#define FONT_MONO_R "/usr/share/fonts/dejavu/DejaVuSansMono.ttf"
#define FONT_MONO_B "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf"
#define FONT_MONO_I "/usr/share/fonts/dejavu/DejaVuSansMono-Oblique.ttf"
#define FONT_MONO_BI "/usr/share/fonts/dejavu/DejaVuSansMono-BoldOblique.ttf"

#define COVER_W 100
#define COVER_H 150

typedef struct {
    const char *name;
    SDL_Color bg, panel, fg, muted, accent, border, sel;
} Theme;

typedef struct {
    char id[65];
    char path[1024];
    char title[512];
    char author[512];
    char sortkey[512];
    char folded[1024];
    long long bookmark;
    int page;
    int total;
    int has_progress;
    SDL_Texture *cover;
    int cover_tried;
} Book;

typedef struct {
    char id[65];
    long long size, mtime;
    char path[1024];
    char title[512];
    char author[512];
} CacheEnt;

enum { MODE_LIBRARY = 0, MODE_READER = 1 };
enum { MODAL_NONE = 0, MODAL_SYNC, MODAL_NOTICE, MODAL_CONFIRM_POWER };

typedef struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    TTF_Font *f_ui, *f_ui_b, *f_med, *f_med_b, *f_small, *f_small_b, *f_tiny;
    TTF_Font *f_h1, *f_h2, *f_initials;
    fz_context *mctx;

    Theme themes[3];
    int theme;

    Book *books;
    int nbooks, capbooks;
    int *filtered;
    int nfiltered;
    char query[256];
    int search_active;
    int suppress_slash;
    int sel;

    int mode;
    int cur_book;
    fz_document *doc;
    int page, total;
    SDL_Texture *page_tex;
    int page_tex_w, page_tex_h;

    char last_id[65];
    char osd[128];
    Uint32 osd_until;

    int modal;
    char modal_title[128];
    char modal_body[1024];
    char modal_hint[256];

    int brightness;
    int dirty;
    int ac_state;
    int suspending;
    Uint32 last_flush_ms;
    Uint32 next_power_ms;
    int need_redraw;
} App;

static volatile sig_atomic_t g_quit = 0;

static void logmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static void mupdf_quiet_cb(void *user, const char *message) {
    (void)user; (void)message;
}

/* ------------------------------------------------------------------ */
/* Utilidades                                                          */
/* ------------------------------------------------------------------ */

static int read_file(const char *path, char *buf, size_t sz) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = 0;
    return (int)n;
}

static char *read_whole_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = 0;
    if (out_len) *out_len = got;
    return buf;
}

static int write_atomic(const char *path, const char *data, size_t len) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = (fwrite(data, 1, len, f) == len);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (!ok) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static int read_int_file(const char *path, int def) {
    char buf[64];
    if (read_file(path, buf, sizeof buf) <= 0) return def;
    return atoi(buf);
}

static void read_trimmed(const char *path, char *out, size_t sz) {
    out[0] = 0;
    if (read_file(path, out, sz) <= 0) return;
    size_t n = strlen(out);
    while (n > 0 && (out[n-1] == '\n' || out[n-1] == '\r' || out[n-1] == ' ')) out[--n] = 0;
}

static int ends_epub(const char *name) {
    size_t n = strlen(name);
    return n > 5 && strcasecmp(name + n - 5, ".epub") == 0;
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

static unsigned fold_cp(unsigned cp) {
    if (cp < 128) return cp >= 'A' && cp <= 'Z' ? cp + 32 : cp;
    switch (cp) {
        case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
        case 0xAA: return 'a';
        case 0xC7: case 0xE7: return 'c';
        case 0xC8: case 0xC9: case 0xCA: case 0xCB:
        case 0xE8: case 0xE9: case 0xEA: case 0xEB: return 'e';
        case 0xCC: case 0xCD: case 0xCE: case 0xCF:
        case 0xEC: case 0xED: case 0xEE: case 0xEF: return 'i';
        case 0xD1: case 0xF1: return 'n';
        case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD8:
        case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF8: return 'o';
        case 0xD9: case 0xDA: case 0xDB: case 0xDC:
        case 0xF9: case 0xFA: case 0xFB: case 0xFC: return 'u';
        case 0xDD: case 0xFD: case 0xFF: return 'y';
        case 0xC6: case 0xE6: return 'a';
        case 0x0152: case 0x0153: return 'o';
        case 0x00DF: return 0xDF;
        case 0x2018: case 0x2019: return '\'';
        case 0x201C: case 0x201D: return '"';
        case 0x2013: case 0x2014: return '-';
        default: return cp < 128 ? cp : ' ';
    }
}

static void fold_utf8(const char *s, char *out, size_t outsz) {
    const unsigned char *p = (const unsigned char *)s;
    size_t o = 0;
    while (*p && o + 2 < outsz) {
        unsigned cp;
        int len;
        if (*p < 0x80) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0 && p[1]) {
            cp = ((unsigned)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); len = 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((unsigned)(p[0] & 0x0F) << 12) | ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            cp = ((unsigned)(p[0] & 0x07) << 18) | ((unsigned)(p[1] & 0x3F) << 12) |
                 ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4;
        } else { p++; continue; }
        p += len;
        unsigned f = fold_cp(cp);
        if (f == 0xDF) {
            if (o + 3 < outsz) { out[o++] = 's'; out[o++] = 's'; }
        } else if (f >= 32 && f < 127) {
            out[o++] = (char)f;
        }
    }
    out[o] = 0;
}

static void utf8_pop(char *s) {
    size_t n = strlen(s);
    if (!n) return;
    n--;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    s[n] = 0;
}

static int parse_json_long(const char *buf, const char *key, long long *out) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(buf, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long long v = strtoll(p, &end, 10);
    if (end == p) return -1;
    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Fuentes MuPDF                                                       */
/* ------------------------------------------------------------------ */

static const char *serif_path(int bold, int italic) {
    if (bold && italic) return FONT_SERIF_BI;
    if (bold) return FONT_SERIF_B;
    if (italic) return FONT_SERIF_I;
    return FONT_SERIF_R;
}
static const char *sans_path(int bold, int italic) {
    if (bold && italic) return FONT_DJV_BI;
    if (bold) return FONT_DJV_B;
    if (italic) return FONT_DJV_I;
    return FONT_DJV_R;
}
static const char *mono_path(int bold, int italic) {
    if (bold && italic) return FONT_MONO_BI;
    if (bold) return FONT_MONO_B;
    if (italic) return FONT_MONO_I;
    return FONT_MONO_R;
}

static fz_font *load_system_font(fz_context *ctx, const char *name, int bold, int italic, int needs_exact) {
    (void)needs_exact;
    char low[128];
    size_t i;
    for (i = 0; name && name[i] && i + 1 < sizeof low; i++)
        low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = 0;
    const char *path;
    if (strstr(low, "mono") || strstr(low, "courier") || strstr(low, "consol"))
        path = mono_path(bold, italic);
    else if (strstr(low, "sans") || strstr(low, "arial") || strstr(low, "helv") ||
             strstr(low, "verdana") || strstr(low, "inter"))
        path = sans_path(bold, italic);
    else
        path = serif_path(bold, italic);
    if (access(path, R_OK) != 0) return NULL;
    return fz_new_font_from_file(ctx, name ? name : "font", path, 0, 0);
}

static fz_font *load_fallback_font(fz_context *ctx, int script, int language, int serif, int bold, int italic) {
    (void)script; (void)language;
    const char *path = serif ? serif_path(bold, italic) : sans_path(bold, italic);
    if (access(path, R_OK) != 0) return NULL;
    return fz_new_font_from_file(ctx, "fallback", path, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Tema / dibujo                                                       */
/* ------------------------------------------------------------------ */

static void init_themes(App *a) {
    a->themes[0] = (Theme){
        .name = "Papel",
        .bg = {244, 236, 216, 255}, .panel = {234, 224, 200, 255},
        .fg = {43, 38, 32, 255}, .muted = {122, 110, 92, 255},
        .accent = {138, 75, 36, 255}, .border = {207, 190, 158, 255},
        .sel = {229, 217, 190, 255}
    };
    a->themes[1] = (Theme){
        .name = "Noche",
        .bg = {27, 27, 29, 255}, .panel = {37, 37, 40, 255},
        .fg = {216, 211, 199, 255}, .muted = {140, 135, 123, 255},
        .accent = {217, 164, 65, 255}, .border = {58, 58, 63, 255},
        .sel = {48, 48, 53, 255}
    };
    a->themes[2] = (Theme){
        .name = "Claro",
        .bg = {250, 250, 247, 255}, .panel = {239, 239, 234, 255},
        .fg = {30, 30, 30, 255}, .muted = {106, 106, 106, 255},
        .accent = {47, 93, 138, 255}, .border = {216, 216, 209, 255},
        .sel = {229, 234, 240, 255}
    };
}

static void set_color(SDL_Renderer *r, SDL_Color c, Uint8 alpha) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, alpha);
}

static void fill_round_rect(SDL_Renderer *r, int x, int y, int w, int h, int rad, SDL_Color c, Uint8 alpha) {
    if (w <= 0 || h <= 0) return;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    set_color(r, c, alpha);
    for (int dy = 0; dy < h; dy++) {
        int inset = 0;
        if (dy < rad) {
            int d = rad - dy;
            inset = rad - (int)floor(sqrt((double)(rad * rad - d * d)));
        } else if (dy >= h - rad) {
            int d = dy - (h - rad);
            inset = rad - (int)floor(sqrt((double)(rad * rad - d * d)));
        }
        SDL_Rect rr = {x + inset, y + dy, w - 2 * inset, 1};
        SDL_RenderFillRect(r, &rr);
    }
}

static void draw_outline_round(SDL_Renderer *r, int x, int y, int w, int h, int rad, SDL_Color c, Uint8 alpha) {
    if (w <= 0 || h <= 0) return;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    set_color(r, c, alpha);
    for (int th = 0; th < 2; th++) {
        for (int dy = 0; dy <= rad; dy++) {
            int d = rad - dy;
            int inset = rad - (int)floor(sqrt((double)(rad * rad - d * d)));
            SDL_Rect top = {x + inset, y + dy + th, w - 2 * inset, 1};
            SDL_Rect bot = {x + inset, y + h - 1 - dy - th, w - 2 * inset, 1};
            SDL_RenderFillRect(r, &top);
            SDL_RenderFillRect(r, &bot);
        }
        SDL_Rect l = {x + th, y + rad, 1, h - 2 * rad};
        SDL_Rect rr = {x + w - 1 - th, y + rad, 1, h - 2 * rad};
        SDL_RenderFillRect(r, &l);
        SDL_RenderFillRect(r, &rr);
    }
}

static int text_width(TTF_Font *f, const char *s) {
    int w = 0, h = 0;
    if (!s || !*s) return 0;
    TTF_SizeUTF8(f, s, &w, &h);
    return w;
}

static void ellipsize(TTF_Font *f, const char *s, int maxw, char *out, size_t outsz) {
    if (maxw <= 0 || text_width(f, s) <= maxw) {
        snprintf(out, outsz, "%s", s);
        return;
    }
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", s);
    while (tmp[0]) {
        utf8_pop(tmp);
        char candidate[1100];
        snprintf(candidate, sizeof candidate, "%s…", tmp);
        if (text_width(f, candidate) <= maxw) {
            snprintf(out, outsz, "%s", candidate);
            return;
        }
    }
    snprintf(out, outsz, "…");
}

/* align: 0 izq, 1 centro, 2 der */
static void draw_text(App *a, TTF_Font *font, const char *s, SDL_Color c, int x, int y, int maxw, int align) {
    if (!s || !*s || !font) return;
    char clipped[1200];
    if (maxw > 0) ellipsize(font, s, maxw, clipped, sizeof clipped);
    else snprintf(clipped, sizeof clipped, "%s", s);
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, clipped, c);
    if (!surf) return;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(a->ren, surf);
    int w = surf->w, h = surf->h;
    SDL_FreeSurface(surf);
    if (!tex) return;
    int dx = x;
    if (align == 1) dx = x - w / 2;
    else if (align == 2) dx = x - w;
    SDL_Rect dst = {dx, y, w, h};
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_RenderCopy(a->ren, tex, NULL, &dst);
    SDL_DestroyTexture(tex);
}

static void draw_wrapped(App *a, TTF_Font *font, const char *text, SDL_Color c,
                         int x, int y, int maxw, int lineh) {
    char line[1024] = "";
    char word[256];
    const char *p = text;
    int lines = 0;
    while (*p && lines < 5) {
        while (*p == ' ' || *p == '\n') p++;
        if (!*p) break;
        int wl = 0;
        while (*p && *p != ' ' && *p != '\n' && wl < (int)sizeof(word) - 1) word[wl++] = *p++;
        word[wl] = 0;
        char cand[1300];
        if (line[0]) snprintf(cand, sizeof cand, "%s %s", line, word);
        else snprintf(cand, sizeof cand, "%s", word);
        if (line[0] && text_width(font, cand) > maxw) {
            draw_text(a, font, line, c, x, y + lines * lineh, 0, 0);
            lines++;
            snprintf(line, sizeof line, "%s", word);
        } else {
            snprintf(line, sizeof line, "%s", cand);
        }
    }
    if (line[0] && lines < 6) draw_text(a, font, line, c, x, y + lines * lineh, 0, 0);
}

static void show_osd(App *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->osd, sizeof a->osd, fmt, ap);
    va_end(ap);
    a->osd_until = SDL_GetTicks() + OSD_MS;
    a->need_redraw = 1;
}

static void draw_osd(App *a) {
    if (!a->osd[0]) return;
    Theme *t = &a->themes[a->theme];
    int tw = text_width(a->f_ui, a->osd);
    int w = tw + 44, h = 36;
    int x = (WIN_W - w) / 2;
    int y = WIN_H - 106;
    fill_round_rect(a->ren, x, y, w, h, 14, t->panel, 240);
    draw_outline_round(a->ren, x, y, w, h, 14, t->border, 255);
    draw_text(a, a->f_ui, a->osd, t->fg, WIN_W / 2, y + 8, 0, 1);
}

/* ------------------------------------------------------------------ */
/* Brillo / alimentación                                               */
/* ------------------------------------------------------------------ */

static void apply_brightness_sysfs(int pct) {
    glob_t g;
    if (glob("/sys/class/backlight/*", 0, NULL, &g) != 0) return;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/max_brightness", g.gl_pathv[i]);
        int max = read_int_file(path, 0);
        if (max <= 0) continue;
        int val = max * pct / 100;
        if (val < 1) val = 1;
        if (val > max) val = max;
        snprintf(path, sizeof path, "%s/brightness", g.gl_pathv[i]);
        FILE *f = fopen(path, "w");
        if (f) { fprintf(f, "%d\n", val); fclose(f); }
    }
    globfree(&g);
}

static int brightness_get(void) {
    char buf[32];
    if (read_file(BRIGHTNESS_FILE, buf, sizeof buf) <= 0) return 70;
    int v = atoi(buf);
    if (v < 5) v = 5;
    if (v > 100) v = 100;
    return v;
}

static int brightness_set(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%d\n", pct);
    write_atomic(BRIGHTNESS_FILE, buf, n);
    apply_brightness_sysfs(pct);
    return pct;
}

static int ac_is_online(void) {
    glob_t g;
    if (glob("/sys/class/power_supply/*", 0, NULL, &g) != 0) return 0;
    int online = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char path[512], type[64] = "";
        snprintf(path, sizeof path, "%s/type", g.gl_pathv[i]);
        read_trimmed(path, type, sizeof type);
        const char *base = strrchr(g.gl_pathv[i], '/');
        base = base ? base + 1 : g.gl_pathv[i];
        int is_mains = (strcasecmp(type, "Mains") == 0) ||
                       (strncasecmp(base, "AC", 2) == 0) ||
                       (strncasecmp(base, "ADP", 3) == 0) ||
                       (strncasecmp(base, "ACAD", 4) == 0);
        if (!is_mains) continue;
        snprintf(path, sizeof path, "%s/online", g.gl_pathv[i]);
        if (read_int_file(path, 0) == 1) { online = 1; break; }
    }
    globfree(&g);
    return online;
}

static void update_power_state(App *a, int force) {
    int ac = ac_is_online();
    if (force || ac != a->ac_state) {
        a->ac_state = ac;
        char cmd[160];
        snprintf(cmd, sizeof cmd, DISK_BIN " %s >/dev/null 2>&1", ac ? "on" : "off");
        if (system(cmd) != -1) { /* hdparm puede no existir en QEMU */ }
        logmsg("alimentación: %s", ac ? "AC (disco siempre activo)" : "batería");
    }
}

/* ------------------------------------------------------------------ */
/* Estado / progreso                                                   */
/* ------------------------------------------------------------------ */

static void progress_path(const char *id, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s.json", PROGRESS_DIR, id);
}

static void load_progress(Book *b) {
    char path[1200], buf[512];
    progress_path(b->id, path, sizeof path);
    if (read_file(path, buf, sizeof buf) <= 0) return;
    long long bm = 0, pg = 0, tot = 0;
    int ok = 0;
    if (parse_json_long(buf, "bookmark", &bm) == 0) { b->bookmark = bm; ok = 1; }
    if (parse_json_long(buf, "page", &pg) == 0) b->page = (int)pg;
    if (parse_json_long(buf, "total", &tot) == 0) b->total = (int)tot;
    if (b->page < 0) b->page = 0;
    if (b->total < 0) b->total = 0;
    b->has_progress = ok;
}

static void save_settings(App *a) {
    char buf[128];
    int n = snprintf(buf, sizeof buf, "{\"theme\":%d}\n", a->theme);
    write_atomic(SETTINGS_FILE, buf, n);
    a->dirty = 1;
}

static void load_settings(App *a) {
    char buf[256];
    a->theme = 0;
    if (read_file(SETTINGS_FILE, buf, sizeof buf) > 0) {
        long long v = 0;
        if (parse_json_long(buf, "theme", &v) == 0 && v >= 0 && v < 3) a->theme = (int)v;
    }
    a->brightness = brightness_get();
    if (read_file(LAST_FILE, a->last_id, sizeof a->last_id) <= 0) a->last_id[0] = 0;
    char *nl = strchr(a->last_id, '\n');
    if (nl) *nl = 0;
}

static void flush_now(App *a) {
    int st = system(FLUSH_BIN " >/dev/null 2>&1");
    if (st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0) a->dirty = 0;
    else logmsg("aviso: flush falló (status=%d)", st);
    a->last_flush_ms = SDL_GetTicks();
}

static void save_progress(App *a) {
    if (!a->doc || a->cur_book < 0 || a->cur_book >= a->nbooks) return;
    Book *b = &a->books[a->cur_book];
    fz_bookmark bm = 0;
    fz_try(a->mctx) {
        fz_location loc = fz_location_from_page_number(a->mctx, a->doc, a->page);
        bm = fz_make_bookmark(a->mctx, a->doc, loc);
    } fz_catch(a->mctx) {
        logmsg("no se pudo calcular bookmark: %s", fz_caught_message(a->mctx));
    }
    b->bookmark = (long long)bm;
    b->page = a->page;
    b->total = a->total;
    b->has_progress = 1;
    char path[1200], json[256];
    progress_path(b->id, path, sizeof path);
    int n = snprintf(json, sizeof json,
                     "{\"bookmark\":%lld,\"page\":%d,\"total\":%d}\n",
                     (long long)bm, a->page, a->total);
    write_atomic(path, json, n);
    write_atomic(LAST_FILE, b->id, strlen(b->id));
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/* Biblioteca                                                          */
/* ------------------------------------------------------------------ */

static CacheEnt *load_cache(int *count) {
    *count = 0;
    size_t len = 0;
    char *buf = read_whole_file(INDEX_FILE, &len);
    if (!buf) return NULL;
    CacheEnt *arr = NULL;
    int cap = 0, n = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *fields[6];
        int nf = 0;
        char *p = line;
        int ok = 1;
        for (; nf < 6; nf++) {
            fields[nf] = p;
            if (nf < 5) {
                char *tab = strchr(p, '\t');
                if (!tab) { ok = 0; break; }
                *tab = 0;
                p = tab + 1;
            }
        }
        if (!ok) continue;
        if (n >= cap) {
            cap = cap ? cap * 2 : 32;
            CacheEnt *na = realloc(arr, sizeof(CacheEnt) * cap);
            if (!na) break;
            arr = na;
        }
        CacheEnt *c = &arr[n++];
        memset(c, 0, sizeof *c);
        snprintf(c->id, sizeof c->id, "%s", fields[0]);
        c->size = atoll(fields[1]);
        c->mtime = atoll(fields[2]);
        snprintf(c->path, sizeof c->path, "%s", fields[3]);
        snprintf(c->title, sizeof c->title, "%s", fields[4]);
        snprintf(c->author, sizeof c->author, "%s", fields[5]);
    }
    free(buf);
    *count = n;
    return arr;
}

static void write_index(App *a) {
    size_t cap = (size_t)(a->nbooks + 1) * 2400 + 256;
    char *buf = malloc(cap);
    if (!buf) return;
    size_t off = 0;
    for (int i = 0; i < a->nbooks; i++) {
        Book *b = &a->books[i];
        char title[512], author[512];
        sanitize_field(b->title, title, sizeof title);
        sanitize_field(b->author, author, sizeof author);
        struct stat st;
        long long sz = 0, mt = 0;
        if (stat(b->path, &st) == 0) { sz = (long long)st.st_size; mt = (long long)st.st_mtime; }
        off += snprintf(buf + off, cap - off, "%s\t%lld\t%lld\t%s\t%s\t%s\n",
                        b->id, sz, mt, b->path, title, author);
        if (off >= cap - 128) break;
    }
    buf[off] = 0;
    size_t oldlen = 0;
    char *old = read_whole_file(INDEX_FILE, &oldlen);
    if (!old || oldlen != off || memcmp(old, buf, off) != 0) {
        write_atomic(INDEX_FILE, buf, off);
        a->dirty = 1;
    }
    free(old);
    free(buf);
}

static void read_epub_meta(App *a, const char *path, char *title, char *author) {
    fz_context *ctx = a->mctx;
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
        logmsg("metadata: %s: %s", path, fz_caught_message(ctx));
    }
}

static void author_cleanup(char *author) {
    char *p;
    while ((p = strstr(author, " / ")) != NULL) {
        *p = ',';
        memmove(p + 2, p + 3, strlen(p + 3) + 1);
    }
    char *q = strstr(author, ", ");
    (void)q;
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

static void draw_current(App *a);

static int cmp_books(const void *pa, const void *pb) {
    const Book *a = pa, *b = pb;
    int c = strcmp(a->sortkey, b->sortkey);
    if (c) return c;
    c = strcasecmp(a->author, b->author);
    if (c) return c;
    return strcmp(a->title, b->title);
}

static void apply_filter(App *a) {
    free(a->filtered);
    a->filtered = malloc(sizeof(int) * (a->nbooks ? a->nbooks : 1));
    a->nfiltered = 0;
    if (!a->filtered) return;
    char qf[256];
    fold_utf8(a->query, qf, sizeof qf);
    char *tokens[16];
    int nt = 0;
    char *save = NULL;
    for (char *t = strtok_r(qf, " ", &save); t && nt < 16; t = strtok_r(NULL, " ", &save))
        tokens[nt++] = t;
    for (int i = 0; i < a->nbooks; i++) {
        int ok = 1;
        for (int j = 0; j < nt; j++) {
            if (!strstr(a->books[i].folded, tokens[j])) { ok = 0; break; }
        }
        if (ok) a->filtered[a->nfiltered++] = i;
    }
    if (a->sel < 0) a->sel = 0;
    if (a->sel >= a->nfiltered) a->sel = a->nfiltered ? a->nfiltered - 1 : 0;
}

static void free_books(App *a) {
    for (int i = 0; i < a->nbooks; i++) {
        if (a->books[i].cover) SDL_DestroyTexture(a->books[i].cover);
    }
    free(a->books);
    a->books = NULL;
    a->nbooks = a->capbooks = 0;
}

static int find_book_by_id(App *a, const char *id) {
    if (!id || !id[0]) return -1;
    for (int i = 0; i < a->nbooks; i++)
        if (strcmp(a->books[i].id, id) == 0) return i;
    return -1;
}

static int filtered_pos_of_book(App *a, int book_idx) {
    for (int i = 0; i < a->nfiltered; i++)
        if (a->filtered[i] == book_idx) return i;
    return -1;
}

static int rescan_library(App *a, const char *select_id) {
    char keep_id[65] = "";
    if (select_id && select_id[0]) snprintf(keep_id, sizeof keep_id, "%s", select_id);
    else if (a->nfiltered > 0 && a->sel >= 0 && a->sel < a->nfiltered)
        snprintf(keep_id, sizeof keep_id, "%s", a->books[a->filtered[a->sel]].id);

    free_books(a);
    free(a->filtered);
    a->filtered = NULL;
    a->nfiltered = 0;

    int ncache = 0;
    CacheEnt *cache = load_cache(&ncache);

    DIR *d = opendir(BOOKS_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!ends_epub(de->d_name)) continue;
            char path[1024];
            snprintf(path, sizeof path, "%s/%s", BOOKS_DIR, de->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (a->nbooks >= a->capbooks) {
                int nc = a->capbooks ? a->capbooks * 2 : 16;
                Book *nb = realloc(a->books, sizeof(Book) * nc);
                if (!nb) break;
                a->books = nb;
                a->capbooks = nc;
            }
            Book *b = &a->books[a->nbooks];
            memset(b, 0, sizeof *b);
            int found = 0;
            for (int i = 0; i < ncache; i++) {
                CacheEnt *c = &cache[i];
                if (strcmp(c->path, path) == 0 && c->size == (long long)st.st_size &&
                    c->mtime == (long long)st.st_mtime && c->id[0]) {
                    snprintf(b->id, sizeof b->id, "%s", c->id);
                    snprintf(b->title, sizeof b->title, "%s", c->title);
                    snprintf(b->author, sizeof b->author, "%s", c->author);
                    found = 1;
                    break;
                }
            }
            snprintf(b->path, sizeof b->path, "%s", path);
            if (!found) {
                if (sha256_file(path, b->id) != 0) {
                    logmsg("no pude hashear %s", path);
                    continue;
                }
                read_epub_meta(a, path, b->title, b->author);
                sanitize_field(b->title, b->title, sizeof b->title);
                sanitize_field(b->author, b->author, sizeof b->author);
                author_cleanup(b->author);
                if (!b->title[0] || !b->author[0] || strcmp(b->author, "Sin autor") == 0)
                    fill_from_filename(path, b->title, b->author);
                if (!b->title[0]) snprintf(b->title, sizeof b->title, "Sin título");
                if (!b->author[0]) snprintf(b->author, sizeof b->author, "Sin autor");
            }
            char comb[1100];
            snprintf(comb, sizeof comb, "%s %s", b->title, b->author);
            fold_utf8(comb, b->folded, sizeof b->folded);
            fold_utf8(b->title, b->sortkey, sizeof b->sortkey);
            load_progress(b);
            a->nbooks++;
        }
        closedir(d);
    } else {
        logmsg("no puedo abrir %s: %s", BOOKS_DIR, strerror(errno));
    }
    free(cache);

    if (a->nbooks > 1)
        qsort(a->books, a->nbooks, sizeof(Book), cmp_books);

    free(a->filtered);
    a->filtered = NULL;
    a->nfiltered = 0;
    apply_filter(a);
    int keep_idx = find_book_by_id(a, keep_id);
    if (keep_idx >= 0) {
        int pos = filtered_pos_of_book(a, keep_idx);
        if (pos >= 0) a->sel = pos;
    }
    if (a->sel >= a->nfiltered) a->sel = a->nfiltered ? a->nfiltered - 1 : 0;
    write_index(a);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Portadas                                                            */
/* ------------------------------------------------------------------ */

static void cover_path(const char *id, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s.bmp", COVERS_DIR, id);
}

static void load_cover_cache(App *a, Book *b) {
    char path[1200];
    cover_path(b->id, path, sizeof path);
    if (access(path, R_OK) != 0) return;
    SDL_Surface *s = SDL_LoadBMP(path);
    if (!s) return;
    b->cover = SDL_CreateTextureFromSurface(a->ren, s);
    SDL_FreeSurface(s);
    if (b->cover) SDL_SetTextureBlendMode(b->cover, SDL_BLENDMODE_NONE);
}

static void generate_cover(App *a, Book *b) {
    char path[1200];
    cover_path(b->id, path, sizeof path);
    if (access(path, R_OK) == 0) {
        load_cover_cache(a, b);
        return;
    }
    fz_context *ctx = a->mctx;
    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    fz_var(doc);
    fz_var(page);
    fz_var(pix);
    fz_try(ctx) {
        doc = fz_open_document(ctx, b->path);
        fz_layout_document(ctx, doc, 300, 450, 20);
        if (fz_count_pages(ctx, doc) < 1) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        page = fz_load_page(ctx, doc, 0);
        pix = fz_new_pixmap_from_page(ctx, page,
                fz_scale((float)COVER_W / 300.0f, (float)COVER_H / 450.0f),
                fz_device_rgb(ctx), 0);
        SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, pix->w, pix->h, 24, SDL_PIXELFORMAT_RGB24);
        if (surf) {
            for (int y = 0; y < pix->h; y++) {
                unsigned char *src = pix->samples + y * pix->stride;
                unsigned char *dst = (unsigned char *)surf->pixels + y * surf->pitch;
                memcpy(dst, src, (size_t)pix->w * 3);
            }
            SDL_SaveBMP(surf, path);
            b->cover = SDL_CreateTextureFromSurface(a->ren, surf);
            if (b->cover) SDL_SetTextureBlendMode(b->cover, SDL_BLENDMODE_NONE);
            SDL_FreeSurface(surf);
            a->dirty = 1;
        }
    } fz_always(ctx) {
        if (pix) fz_drop_pixmap(ctx, pix);
        if (page) fz_drop_page(ctx, page);
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        logmsg("portada: %s: %s", b->title, fz_caught_message(ctx));
    }
}

/* ------------------------------------------------------------------ */
/* Lector                                                              */
/* ------------------------------------------------------------------ */

static void build_css(App *a, char *css, size_t sz) {
    Theme *t = &a->themes[a->theme];
    /* !important gana al CSS del EPUB (fuentes/colores propios del libro),
       para que el lector mantenga Merriweather y el tema elegido. */
    snprintf(css, sz,
             "* { font-family: Merriweather !important; "
             "color: #%02x%02x%02x !important; "
             "background-color: transparent !important; } "
             "body { background-color: #%02x%02x%02x !important; line-height: 1.5; }",
             t->fg.r, t->fg.g, t->fg.b, t->bg.r, t->bg.g, t->bg.b);
}

static fz_document *open_layout_doc(App *a, Book *b, char *err, size_t errsz) {
    fz_context *ctx = a->mctx;
    char css[512];
    build_css(a, css, sizeof css);
    fz_document *doc = NULL;
    fz_var(doc);
    err[0] = 0;
    fz_try(ctx) {
        doc = fz_open_document(ctx, b->path);
        if (fz_needs_password(ctx, doc)) fz_throw(ctx, FZ_ERROR_GENERIC, "documento protegido");
        fz_style_document(ctx, doc, 1, css);
        fz_layout_document(ctx, doc, CONTENT_W, CONTENT_H, FONT_EM);
    } fz_catch(ctx) {
        snprintf(err, errsz, "%s", fz_caught_message(ctx));
        if (doc) { fz_drop_document(ctx, doc); doc = NULL; }
    }
    return doc;
}

static void close_reader_doc(App *a) {
    if (a->page_tex) { SDL_DestroyTexture(a->page_tex); a->page_tex = NULL; }
    a->page_tex_w = a->page_tex_h = 0;
    if (a->doc) { fz_drop_document(a->mctx, a->doc); a->doc = NULL; }
}

static int render_reader_page(App *a) {
    if (!a->doc) return -1;
    fz_context *ctx = a->mctx;
    fz_pixmap *pix = NULL;
    fz_var(pix);
    int ok = 0;
    fz_try(ctx) {
        pix = fz_new_pixmap_from_page_number(ctx, a->doc, a->page, fz_identity, fz_device_rgb(ctx), 0);
        if (!a->page_tex || a->page_tex_w != pix->w || a->page_tex_h != pix->h) {
            if (a->page_tex) SDL_DestroyTexture(a->page_tex);
            a->page_tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_RGB24,
                                            SDL_TEXTUREACCESS_STREAMING, pix->w, pix->h);
            a->page_tex_w = pix->w;
            a->page_tex_h = pix->h;
            if (a->page_tex) SDL_SetTextureBlendMode(a->page_tex, SDL_BLENDMODE_NONE);
        }
        if (a->page_tex) {
            SDL_UpdateTexture(a->page_tex, NULL, pix->samples, pix->stride);
            ok = 0;
        }
    } fz_always(ctx) {
        if (pix) fz_drop_pixmap(ctx, pix);
    } fz_catch(ctx) {
        logmsg("error render página %d: %s", a->page + 1, fz_caught_message(ctx));
        ok = -1;
    }
    return ok;
}

static void show_notice(App *a, const char *title, const char *body) {
    snprintf(a->modal_title, sizeof a->modal_title, "%s", title);
    snprintf(a->modal_body, sizeof a->modal_body, "%s", body);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Enter para cerrar");
    a->modal = MODAL_NOTICE;
    a->osd[0] = 0;
    a->need_redraw = 1;
}

static void open_book(App *a, int book_index) {
    if (book_index < 0 || book_index >= a->nbooks) return;
    Book *b = &a->books[book_index];
    char err[256] = "";
    fz_document *doc = open_layout_doc(a, b, err, sizeof err);
    if (!doc) {
        logmsg("error abriendo %s: %s", b->path, err);
        char body[600];
        snprintf(body, sizeof body, "No se pudo abrir «%s»: %s", b->title, err);
        show_notice(a, "Error", body);
        return;
    }
    int total = 0, page = 0;
    int failed = 0;
    fz_context *ctx = a->mctx;
    fz_try(ctx) {
        total = fz_count_pages(ctx, doc);
        if (total <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        if (b->has_progress) {
            fz_location loc = fz_lookup_bookmark(ctx, doc, (fz_bookmark)b->bookmark);
            int pg = fz_page_number_from_location(ctx, doc, loc);
            if (pg >= 0 && pg < total) page = pg;
            else page = b->page;
        }
    } fz_catch(ctx) {
        failed = 1;
        logmsg("error preparando %s: %s", b->path, fz_caught_message(ctx));
        fz_drop_document(ctx, doc);
    }
    if (failed) {
        show_notice(a, "Error", "No se pudo preparar el libro.");
        return;
    }
    if (page < 0) page = 0;
    if (page >= total) page = total - 1;
    close_reader_doc(a);
    a->doc = doc;
    a->cur_book = book_index;
    a->total = total;
    a->page = page;
    a->mode = MODE_READER;
    a->search_active = 0;
    snprintf(a->last_id, sizeof a->last_id, "%s", b->id);
    write_atomic(LAST_FILE, b->id, strlen(b->id));
    a->osd[0] = 0;
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void reader_next(App *a) {
    if (!a->doc || a->page >= a->total - 1) return;
    a->page++;
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void reader_prev(App *a) {
    if (!a->doc || a->page <= 0) return;
    a->page--;
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void reader_to_library(App *a) {
    int idx = a->cur_book;
    if (a->doc) save_progress(a);
    close_reader_doc(a);
    a->mode = MODE_LIBRARY;
    int pos = filtered_pos_of_book(a, idx);
    if (pos >= 0) a->sel = pos;
    a->osd[0] = 0;
    a->need_redraw = 1;
}

static void toggle_theme(App *a) {
    if (a->mode == MODE_READER && a->doc) {
        int idx = a->cur_book;
        save_progress(a);
        close_reader_doc(a);
        a->theme = (a->theme + 1) % 3;
        save_settings(a);
        open_book(a, idx);
        if (a->mode == MODE_READER) show_osd(a, "Tema: %s", a->themes[a->theme].name);
    } else {
        a->theme = (a->theme + 1) % 3;
        save_settings(a);
        show_osd(a, "Tema: %s", a->themes[a->theme].name);
    }
    a->need_redraw = 1;
}

static void adjust_brightness(App *a, int delta) {
    int cur = brightness_set(brightness_get() + delta);
    a->brightness = cur;
    show_osd(a, "Brillo %d%%", cur);
    a->need_redraw = 1;
}

/* ------------------------------------------------------------------ */
/* Diálogos / sync / apagado                                           */
/* ------------------------------------------------------------------ */

static void modal_confirm_power(App *a) {
    snprintf(a->modal_title, sizeof a->modal_title, "¿Apagar la netbook?");
    snprintf(a->modal_body, sizeof a->modal_body, "Se guarda la página actual y se apaga el equipo.");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Enter = Apagar      Esc = Cancelar");
    a->modal = MODAL_CONFIRM_POWER;
    a->need_redraw = 1;
}

static void do_poweroff(App *a) {
    if (a->mode == MODE_READER && a->doc) save_progress(a);
    flush_now(a);
    sync();
    logmsg("apagando equipo");
    SDL_Quit();
    execl("/sbin/poweroff", "poweroff", NULL);
    execl("/bin/busybox", "poweroff", NULL);
    _exit(0);
}

static void trigger_sync(App *a) {
    int before = a->nbooks;
    char keep_id[65] = "";
    if (a->nfiltered > 0 && a->sel >= 0 && a->sel < a->nfiltered)
        snprintf(keep_id, sizeof keep_id, "%s", a->books[a->filtered[a->sel]].id);
    snprintf(a->modal_title, sizeof a->modal_title, "Actualizar biblioteca");
    snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y buscando libros nuevos…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    draw_current(a);
    SDL_RenderPresent(a->ren);

    int st = system(SYNC_BIN " >/tmp/ereader-sync.log 2>&1");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    rescan_library(a, keep_id[0] ? keep_id : a->last_id);
    int added = a->nbooks - before;
    char body[512];
    if (rc == 0) {
        snprintf(a->modal_body, sizeof a->modal_body,
                 "Biblioteca actualizada: %d libros (%+d nuevos).", a->nbooks, added);
    } else {
        snprintf(a->modal_body, sizeof a->modal_body,
                 "No se pudo sincronizar. Revisá el WiFi y /etc/ereader/sync.conf.");
    }
    (void)body;
    snprintf(a->modal_title, sizeof a->modal_title, "Actualizar biblioteca");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Enter para cerrar");
    a->modal = MODAL_NOTICE;
    a->dirty = 1;
    flush_now(a);
    update_power_state(a, 1);
    a->need_redraw = 1;
}

static void suspend_now(App *a, const char *reason) {
    a->suspending = 1;
    snprintf(a->modal_title, sizeof a->modal_title, "Batería baja");
    snprintf(a->modal_body, sizeof a->modal_body, "%s. Guardando estado y suspendiendo…", reason);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Se reanuda con una tecla");
    a->modal = MODAL_NOTICE;
    draw_current(a);
    SDL_RenderPresent(a->ren);
    flush_now(a);
    sync();
    logmsg("suspendiendo: %s", reason);
    system("echo mem > /sys/power/state");
    /* al volver */
    a->modal = MODAL_NONE;
    a->suspending = 0;
    a->next_power_ms = SDL_GetTicks() + 60000;
    a->need_redraw = 1;
}

static void check_battery(App *a) {
    if (a->suspending || a->ac_state) return;
    glob_t g;
    if (glob("/sys/class/power_supply/BAT*", 0, NULL, &g) != 0) return;
    int low = 0;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char path[512], status[64] = "";
        snprintf(path, sizeof path, "%s/capacity", g.gl_pathv[i]);
        int cap = read_int_file(path, -1);
        snprintf(path, sizeof path, "%s/status", g.gl_pathv[i]);
        read_trimmed(path, status, sizeof status);
        if (cap > 0 && cap <= LOW_BATTERY_PCT &&
            strcasecmp(status, "Discharging") == 0) {
            low = 1;
            break;
        }
    }
    globfree(&g);
    if (low) {
        char reason[64];
        snprintf(reason, sizeof reason, "Queda poca batería");
        suspend_now(a, reason);
    }
}

/* ------------------------------------------------------------------ */
/* Render                                                              */
/* ------------------------------------------------------------------ */

static void draw_modal(App *a) {
    Theme *t = &a->themes[a->theme];
    set_color(a->ren, (SDL_Color){0, 0, 0, 255}, a->modal == MODAL_SYNC ? 190 : 150);
    SDL_Rect full = {0, 0, WIN_W, WIN_H};
    SDL_RenderFillRect(a->ren, &full);
    int w = 700, h = 216;
    int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
    fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
    draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
    fill_round_rect(a->ren, x + 36, y + 30, 5, 34, 2, t->accent, 255);
    draw_text(a, a->f_h2, a->modal_title, t->fg, x + 56, y + 24, w - 100, 0);
    draw_wrapped(a, a->f_ui, a->modal_body, t->fg, x + 40, y + 86, w - 80, 28);
    draw_text(a, a->f_small, a->modal_hint, t->accent, x + w / 2, y + h - 44, w - 80, 1);
}

static void draw_library(App *a) {
    Theme *t = &a->themes[a->theme];
    set_color(a->ren, t->bg, 255);
    SDL_RenderClear(a->ren);

    draw_text(a, a->f_h1, "Biblioteca", t->fg, 48, 16, 0, 0);
    fill_round_rect(a->ren, 48, 62, 46, 4, 2, t->accent, 255);
    char count[128];
    if (a->query[0])
        snprintf(count, sizeof count, "%d de %d libros", a->nfiltered, a->nbooks);
    else
        snprintf(count, sizeof count, "%d libros", a->nbooks);
    draw_text(a, a->f_small, count, t->muted, 976, 38, 220, 2);
    fill_round_rect(a->ren, 48, 74, 928, 1, 0, t->border, 255);

    /* buscador */
    int sy = 86, sh = 38;
    fill_round_rect(a->ren, 48, sy, 928, sh, 10, t->panel, 255);
    if (a->search_active)
        draw_outline_round(a->ren, 48, sy, 928, sh, 10, t->accent, 255);
    else
        draw_outline_round(a->ren, 48, sy, 928, sh, 10, t->border, 120);
    if (a->query[0]) {
        char qtext[300];
        snprintf(qtext, sizeof qtext, "%s%s", a->query, a->search_active ? "_" : "");
        draw_text(a, a->f_ui, qtext, t->fg, 66, sy + 8, 860, 0);
        if (!a->search_active)
            draw_text(a, a->f_small, "Esc limpia", t->muted, 962, sy + 12, 150, 2);
    } else {
        draw_text(a, a->f_ui,
                  a->search_active ? "Escribí para buscar por título o autor…"
                                   : "Buscar por título o autor…   ( / )",
                  t->muted, 66, sy + 8, 860, 0);
    }

    /* grilla 4 x 2 */
    int col_w = 232, row_h = 194;
    int grid_y = 140;
    if (a->nfiltered == 0) {
        if (a->query[0]) {
            char msg[400];
            snprintf(msg, sizeof msg, "Sin resultados para «%s»", a->query);
            draw_text(a, a->f_ui, msg, t->fg, WIN_W / 2, 280, 800, 1);
            draw_text(a, a->f_small, "Esc limpia la búsqueda", t->muted, WIN_W / 2, 316, 600, 1);
        } else {
            draw_text(a, a->f_ui, "No hay libros en /data/books", t->fg, WIN_W / 2, 280, 800, 1);
            draw_text(a, a->f_small, "Poné EPUBs ahí o sincronizá con S", t->muted, WIN_W / 2, 316, 800, 1);
        }
    } else {
        int start = (a->sel / 8) * 8;
        for (int i = start; i < a->nfiltered && i < start + 8; i++) {
            Book *b = &a->books[a->filtered[i]];
            int slot = i - start;
            int col = slot % 4, row = slot / 4;
            int cx = 48 + col * col_w;
            int cy = grid_y + row * row_h;
            int selected = (i == a->sel);
            if (selected)
                fill_round_rect(a->ren, cx + 8, cy - 8, 216, 188, 12, t->sel, 255);
            int cov_x = cx + (col_w - COVER_W) / 2;
            if (!b->cover && !b->cover_tried) {
                generate_cover(a, b);
                b->cover_tried = 1;
            }
            if (b->cover) {
                SDL_Rect dst = {cov_x, cy, COVER_W, COVER_H};
                SDL_RenderCopy(a->ren, b->cover, NULL, &dst);
            } else {
                fill_round_rect(a->ren, cov_x, cy, COVER_W, COVER_H, 6, t->panel, 255);
                char initial[8] = "";
                if (b->title[0]) {
                    if ((unsigned char)b->title[0] >= 0xC0) {
                        initial[0] = b->title[0];
                        if ((unsigned char)b->title[1] & 0xC0) { initial[1] = b->title[1]; initial[2] = 0; }
                    } else {
                        initial[0] = (char)toupper((unsigned char)b->title[0]);
                    }
                }
                draw_text(a, a->f_initials, initial, t->accent, cov_x + COVER_W / 2,
                          cy + 48, 0, 1);
            }
            draw_outline_round(a->ren, cov_x - 2, cy - 2, COVER_W + 4, COVER_H + 4, 6,
                               selected ? t->accent : t->border, 255);
            if (b->has_progress && b->total > 0 && b->page > 0) {
                double frac = (double)(b->page + 1) / b->total;
                if (frac > 1.0) frac = 1.0;
                int bw = (int)(COVER_W * frac);
                if (bw < 2) bw = 2;
                fill_round_rect(a->ren, cov_x, cy + COVER_H - 4, bw, 4, 0, t->accent, 255);
            }
            draw_text(a, a->f_med_b, b->title, selected ? t->fg : t->fg,
                      cx + col_w / 2, cy + COVER_H + 7, 212, 1);
            draw_text(a, a->f_small, b->author, t->muted,
                      cx + col_w / 2, cy + COVER_H + 27, 212, 1);
        }
    }

    fill_round_rect(a->ren, 48, 556, 928, 1, 0, t->border, 255);
    draw_text(a, a->f_small,
              "←→↑↓ Mover   Enter Leer   / Buscar   S Sincronizar   T Tema   [ ] Brillo   Q Apagar",
              t->muted, WIN_W / 2, 570, 960, 1);
}

static void draw_reader(App *a) {
    Theme *t = &a->themes[a->theme];
    set_color(a->ren, t->bg, 255);
    SDL_RenderClear(a->ren);
    if (a->page_tex) {
        SDL_Rect dst = {PAGE_X, PAGE_Y, CONTENT_W, CONTENT_H};
        SDL_RenderCopy(a->ren, a->page_tex, NULL, &dst);
    } else {
        draw_text(a, a->f_ui, "Cargando página…", t->muted, WIN_W / 2, 280, 0, 1);
    }
    char nums[64];
    snprintf(nums, sizeof nums, "%d / %d", a->page + 1, a->total);
    draw_text(a, a->f_small,
              "Esc Biblioteca   [ ] Brillo   T Tema   Q Apagar",
              t->muted, PAGE_X, 566, 520, 0);
    draw_text(a, a->f_small_b, nums, t->muted, WIN_W - PAGE_X, 566, 200, 2);
}

static void draw_current(App *a) {
    if (a->mode == MODE_READER) draw_reader(a);
    else draw_library(a);
    draw_osd(a);
    if (a->modal != MODAL_NONE) draw_modal(a);
}

static void request_frame(App *a) {
    a->need_redraw = 1;
}

/* ------------------------------------------------------------------ */
/* Eventos                                                             */
/* ------------------------------------------------------------------ */

static void move_sel(App *a, int delta) {
    if (a->nfiltered == 0) return;
    int n = a->sel + delta;
    if (n < 0) n = 0;
    if (n >= a->nfiltered) n = a->nfiltered - 1;
    if (n != a->sel) {
        a->sel = n;
        request_frame(a);
    }
}

static int is_enter(SDL_Keycode k) { return k == SDLK_RETURN || k == SDLK_KP_ENTER; }

static void handle_key(App *a, SDL_Keycode k) {
    if (a->modal != MODAL_NONE) {
        if (a->modal == MODAL_CONFIRM_POWER) {
            if (is_enter(k) || k == SDLK_y) {
                do_poweroff(a);
            } else if (k == SDLK_ESCAPE || k == SDLK_n) {
                a->modal = MODAL_NONE;
                request_frame(a);
            }
        } else if (a->modal == MODAL_NOTICE) {
            if (is_enter(k) || k == SDLK_ESCAPE || k == SDLK_SPACE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            }
        }
        return;
    }

    if (a->mode == MODE_LIBRARY) {
        if (a->search_active) {
            if (k == SDLK_ESCAPE) {
                a->search_active = 0;
                a->query[0] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            } else if (k == SDLK_BACKSPACE) {
                utf8_pop(a->query);
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            } else if (is_enter(k)) {
                if (a->nfiltered > 0) {
                    a->search_active = 0;
                    open_book(a, a->filtered[a->sel]);
                }
            } else if (k == SDLK_LEFT) move_sel(a, -1);
            else if (k == SDLK_RIGHT) move_sel(a, 1);
            else if (k == SDLK_UP) move_sel(a, -4);
            else if (k == SDLK_DOWN) move_sel(a, 4);
            else if (k == SDLK_PAGEUP) move_sel(a, -8);
            else if (k == SDLK_PAGEDOWN) move_sel(a, 8);
            else if (k == SDLK_HOME) { a->sel = 0; request_frame(a); }
            else if (k == SDLK_END) { a->sel = a->nfiltered ? a->nfiltered - 1 : 0; request_frame(a); }
            return;
        }
        if (k == SDLK_SLASH) {
            a->search_active = 1;
            a->suppress_slash = 1;
            request_frame(a);
        } else if (k == SDLK_ESCAPE) {
            if (a->query[0]) {
                a->query[0] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            }
        } else if (is_enter(k)) {
            if (a->nfiltered > 0) open_book(a, a->filtered[a->sel]);
        } else if (k == SDLK_LEFT) move_sel(a, -1);
        else if (k == SDLK_RIGHT) move_sel(a, 1);
        else if (k == SDLK_UP) move_sel(a, -4);
        else if (k == SDLK_DOWN) move_sel(a, 4);
        else if (k == SDLK_PAGEUP) move_sel(a, -8);
        else if (k == SDLK_PAGEDOWN) move_sel(a, 8);
        else if (k == SDLK_HOME) { a->sel = 0; request_frame(a); }
        else if (k == SDLK_END) { a->sel = a->nfiltered ? a->nfiltered - 1 : 0; request_frame(a); }
        else if (k == SDLK_s) trigger_sync(a);
        else if (k == SDLK_t) toggle_theme(a);
        else if (k == SDLK_r) {
            char keep[65] = "";
            if (a->nfiltered > 0) snprintf(keep, sizeof keep, "%s", a->books[a->filtered[a->sel]].id);
            rescan_library(a, keep);
            show_osd(a, "Biblioteca recargada: %d libros", a->nbooks);
        } else if (k == SDLK_q) modal_confirm_power(a);
        else if (k == SDLK_LEFTBRACKET || k == SDLK_MINUS) adjust_brightness(a, -10);
        else if (k == SDLK_RIGHTBRACKET || k == SDLK_EQUALS || k == SDLK_PLUS) adjust_brightness(a, 10);
        return;
    }

    /* lector */
    if (k == SDLK_RIGHT || k == SDLK_DOWN || k == SDLK_SPACE || k == SDLK_PAGEDOWN || is_enter(k))
        reader_next(a);
    else if (k == SDLK_LEFT || k == SDLK_UP || k == SDLK_BACKSPACE || k == SDLK_PAGEUP)
        reader_prev(a);
    else if (k == SDLK_ESCAPE)
        reader_to_library(a);
    else if (k == SDLK_t)
        toggle_theme(a);
    else if (k == SDLK_q)
        modal_confirm_power(a);
    else if (k == SDLK_LEFTBRACKET || k == SDLK_MINUS)
        adjust_brightness(a, -10);
    else if (k == SDLK_RIGHTBRACKET || k == SDLK_EQUALS || k == SDLK_PLUS)
        adjust_brightness(a, 10);
}

static void handle_event(App *a, SDL_Event *ev) {
    if (ev->type == SDL_QUIT) {
        g_quit = 1;
        return;
    }
    if (ev->type == SDL_TEXTINPUT) {
        if (a->suppress_slash) {
            a->suppress_slash = 0;
            if (ev->text.text[0] == '/' && ev->text.text[1] == 0) return;
        }
        if (a->modal == MODAL_NONE && a->mode == MODE_LIBRARY && a->search_active) {
            size_t used = strlen(a->query);
            size_t add = strlen(ev->text.text);
            if (used + add < sizeof(a->query) - 1) {
                memcpy(a->query + used, ev->text.text, add);
                a->query[used + add] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            }
        }
        return;
    }
    if (ev->type == SDL_KEYDOWN) {
        handle_key(a, ev->key.keysym.sym);
    }
}

/* ------------------------------------------------------------------ */
/* Init / main                                                         */
/* ------------------------------------------------------------------ */

static TTF_Font *open_font(const char *path, int size, int bold) {
    TTF_Font *f = TTF_OpenFont(path, size);
    if (!f) {
        logmsg("no pude abrir fuente %s: %s", path, TTF_GetError());
        return NULL;
    }
    if (bold) TTF_SetFontStyle(f, TTF_STYLE_BOLD);
    return f;
}

static int init_sdl(App *a) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
        logmsg("SDL_Init: %s", SDL_GetError());
        return -1;
    }
    SDL_ShowCursor(SDL_DISABLE);
    a->win = SDL_CreateWindow("ereader", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              WIN_W, WIN_H, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!a->win) {
        logmsg("SDL_CreateWindow: %s", SDL_GetError());
        return -1;
    }
    /* KMSDRM solo presenta a través de EGL/GLES: el renderer software puro
       dibuja en un surface que nunca llega a pantalla, y el "opengl" de
       escritorio queda negro con Mesa/GBM. Forzar opengles2. */
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
    a->ren = SDL_CreateRenderer(a->win, -1, SDL_RENDERER_ACCELERATED);
    if (!a->ren) a->ren = SDL_CreateRenderer(a->win, -1, 0);
    if (!a->ren) {
        logmsg("SDL_CreateRenderer: %s", SDL_GetError());
        return -1;
    }
    SDL_RenderSetLogicalSize(a->ren, WIN_W, WIN_H);
    SDL_SetRenderDrawBlendMode(a->ren, SDL_BLENDMODE_BLEND);
    SDL_StartTextInput();
    if (TTF_Init() != 0) {
        logmsg("TTF_Init: %s", TTF_GetError());
        return -1;
    }
    a->f_ui = open_font(FONT_UI, 16, 0);
    a->f_ui_b = open_font(FONT_UI, 16, 1);
    a->f_med = open_font(FONT_UI, 14, 0);
    a->f_med_b = open_font(FONT_UI, 14, 1);
    a->f_small = open_font(FONT_UI, 12, 0);
    a->f_small_b = open_font(FONT_UI, 12, 1);
    a->f_tiny = open_font(FONT_UI, 11, 0);
    a->f_h1 = open_font(FONT_SERIF_B, 32, 0);
    a->f_h2 = open_font(FONT_SERIF_B, 24, 0);
    a->f_initials = open_font(FONT_SERIF_B, 44, 0);
    if (!a->f_ui || !a->f_ui_b || !a->f_small || !a->f_h1) return -1;
    SDL_RendererInfo info;
    if (SDL_GetRendererInfo(a->ren, &info) == 0)
        logmsg("video=%s renderer=%s", SDL_GetCurrentVideoDriver(), info.name);
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(a->ren, &ow, &oh);
    logmsg("salida %dx%d", ow, oh);
    return 0;
}

static void ensure_dirs(void) {
    mkdir(RUN_DIR, 0755);
    mkdir(PROGRESS_DIR, 0755);
    mkdir(COVERS_DIR, 0755);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    App app;
    memset(&app, 0, sizeof app);
    app.cur_book = -1;
    app.ac_state = -1;
    app.last_flush_ms = SDL_GetTicks();
    app.next_power_ms = app.last_flush_ms;

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    ensure_dirs();
    init_themes(&app);
    load_settings(&app);
    if (init_sdl(&app) != 0) return 1;

    app.mctx = fz_new_context(NULL, NULL, FZ_STORE_UNLIMITED);
    if (!app.mctx) { logmsg("fz_new_context falló"); return 1; }
    /* Los CSS de los EPUB suelen tener errores/fuentes faltantes: no inundar
       el log (en la netbook es lento y en serie bloquea la UI). */
    fz_set_warning_callback(app.mctx, mupdf_quiet_cb, NULL);
    fz_set_error_callback(app.mctx, mupdf_quiet_cb, NULL);
    fz_register_document_handlers(app.mctx);
    fz_install_load_system_font_funcs(app.mctx, load_system_font, NULL, load_fallback_font);

    /* aplicar brillo guardado al arrancar */
    app.brightness = brightness_set(brightness_get());
    update_power_state(&app, 1);

    rescan_library(&app, app.last_id);
    logmsg("biblioteca: %d libros", app.nbooks);

    if (app.last_id[0]) {
        int idx = find_book_by_id(&app, app.last_id);
        if (idx >= 0) open_book(&app, idx);
    }
    if (app.mode != MODE_READER) {
        app.mode = MODE_LIBRARY;
        int idx = find_book_by_id(&app, app.last_id);
        if (idx >= 0) {
            int pos = filtered_pos_of_book(&app, idx);
            if (pos >= 0) app.sel = pos;
        }
    }
    request_frame(&app);
    int first_frame = 1;

    while (!g_quit) {
        Uint32 now = SDL_GetTicks();

        if (app.osd[0] && (Sint32)(now - app.osd_until) >= 0) {
            app.osd[0] = 0;
            request_frame(&app);
        }
        if ((Sint32)(now - app.next_power_ms) >= 0) {
            app.next_power_ms = now + BATTERY_POLL_MS;
            update_power_state(&app, 0);
            check_battery(&app);
        }
        if (app.ac_state && app.dirty &&
            (Uint32)(now - app.last_flush_ms) >= FLUSH_INTERVAL_MS) {
            flush_now(&app);
        }

        if (app.need_redraw) {
            draw_current(&app);
            SDL_RenderPresent(app.ren);
            if (first_frame) {
                /* El primer swap de KMSDRM+GBM (Mesa/llvmpipe) deja el
                   scanout en negro; un segundo cuadro completo lo activa. */
                first_frame = 0;
                draw_current(&app);
                SDL_RenderPresent(app.ren);
            }
            app.need_redraw = 0;
        }

        Uint32 timeout = 1000;
        now = SDL_GetTicks();
        if (app.osd[0]) {
            Sint32 d = (Sint32)(app.osd_until - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        Sint32 pd = (Sint32)(app.next_power_ms - now);
        if (pd < 0) pd = 0;
        if ((Uint32)pd < timeout) timeout = (Uint32)pd;
        if (app.ac_state && app.dirty) {
            Uint32 d = FLUSH_INTERVAL_MS - (now - app.last_flush_ms);
            if (d < timeout) timeout = d;
        }
        if (timeout < 20) timeout = 20;

        SDL_Event ev;
        if (SDL_WaitEventTimeout(&ev, (int)timeout)) {
            do {
                handle_event(&app, &ev);
                if (g_quit) break;
            } while (SDL_PollEvent(&ev));
        }
    }

    logmsg("saliendo");
    if (app.mode == MODE_READER && app.doc) save_progress(&app);
    flush_now(&app);
    close_reader_doc(&app);
    free_books(&app);
    free(app.filtered);
    if (app.mctx) fz_drop_context(app.mctx);
    if (app.ren) SDL_DestroyRenderer(app.ren);
    if (app.win) SDL_DestroyWindow(app.win);
    TTF_Quit();
    SDL_Quit();
    return 0;
}
