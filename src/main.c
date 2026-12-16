/*
 * notbook — lector de EPUB minimalista (Alpine + SDL2 + MuPDF)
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
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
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

/* Barra lateral derecha: estado + atajos */
#define SIDEBAR_W 132
#define SIDEBAR_X (WIN_W - SIDEBAR_W - 12)

/* Área de lectura: columna de ~700 px centrada en el espacio a la izquierda
   de la barra lateral (0 .. SIDEBAR_X-12). */
#define PAGE_X 84
#define PAGE_Y 28
#define CONTENT_W 700
#define CONTENT_H 528
#define FONT_EM 16.0f

#define BOOKS_DIR "/data/books"
#define RUN_DIR "/run/notbook"
#define PROGRESS_DIR RUN_DIR "/progress"
#define COVERS_DIR RUN_DIR "/covers"
#define INDEX_FILE RUN_DIR "/index.tsv"
#define SETTINGS_FILE RUN_DIR "/settings.json"
#define LAST_FILE RUN_DIR "/last"
#define BRIGHTNESS_FILE RUN_DIR "/brightness"
#define WIFI_FILE RUN_DIR "/wifi.tsv"
#define FLUSH_BIN "/usr/local/bin/notbook-flush"
#define SYNC_BIN "/usr/local/bin/notbook-sync"
#define DISK_BIN "/usr/local/bin/notbook-disk"
#define WIFI_BIN "/usr/local/bin/notbook-wifi"
#define IMPORT_BIN "/usr/local/bin/notbook-import-usb"
#define IMPORT_STAMP RUN_DIR "/usb-imported"
#define SYNC_URL_FILE RUN_DIR "/sync_url"
#define DEFAULT_SYNC_URL "rsync://10.0.2.2:8730/ebooks/"

#define MAX_SAVED_WIFI 16
#define MAX_SCAN_WIFI 8

#define NOTES_DIR "/data/notes"
#define NOTES_HALF_W 400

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
/* Atajos / textos chicos de la interfaz: Source Sans 3 */
#define FONT_HINT_R "/usr/share/fonts/source-sans/SourceSans3-Regular.otf"
#define FONT_HINT_B "/usr/share/fonts/source-sans/SourceSans3-Bold.otf"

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

typedef struct {
    char ssid[65];
    char psk[65];
} WifiNet;

#define MAX_OUTLINE 400
typedef struct {
    char title[200];
    int page;
    int depth;
} OutlineItem;

enum { MODE_LIBRARY = 0, MODE_READER = 1 };
enum { MODAL_NONE = 0, MODAL_SYNC, MODAL_NOTICE, MODAL_CONFIRM_POWER,
       MODAL_WIFI_LIST, MODAL_WIFI_PASS, MODAL_GOTO_PAGE, MODAL_CHAPTERS,
       MODAL_SYNC_URL };

typedef struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    TTF_Font *f_ui, *f_ui_b, *f_med, *f_med_b, *f_small, *f_small_b, *f_tiny;
    TTF_Font *f_h1, *f_h2, *f_initials;
    fz_context *mctx;

    Theme themes[4];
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

    /* Estado de energía / WiFi para la barra derecha */
    int battery_present;
    int battery_pct;
    int battery_charging;
    int wifi_up;

    /* Tipografía del lector (v2: tamaño e interlineado ajustables) */
    int font_size;
    int line_height;

    /* Notas en texto plano a media pantalla junto al lector (v2) */
    int notes_active;
    char notes[8192];
    size_t notes_len;
    size_t notes_cursor;

    /* Ir a página (G) y lista de capítulos (C) */
    char goto_buf[16];
    OutlineItem outline[MAX_OUTLINE];
    int noutline;
    int outline_sel;

    /* Pre-render de la página siguiente para cambios de página instantáneos */
    SDL_Texture *next_tex;
    int next_tex_w, next_tex_h, next_page;

    /* Modo snapshot para preview rápido en Docker (--shot) */
    int snapshot;
    /* Importación en caliente desde USB */
    time_t usb_stamp;
    int usb_pending;

    /* URL de sincronización configurable (A en biblioteca) */
    char sync_url[256];
    char sync_url_edit[256];

    /* IP de red y detección de cambios externos en /data/books */
    char net_ip[32];
    time_t books_stamp;

    WifiNet saved_wifi[MAX_SAVED_WIFI];
    int nsaved_wifi;
    char wifi_scan[MAX_SCAN_WIFI][65];
    int nwifi_scan;
    int wifi_sel;
    char wifi_pending_ssid[65];
    char wifi_pass[65];
    int wifi_was_active;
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
        .name = "Sepia", /* theme por defecto */
        .bg = {239, 224, 198, 255}, .panel = {229, 210, 178, 255},
        .fg = {58, 42, 26, 255}, .muted = {106, 84, 61, 255},
        .accent = {144, 63, 26, 255}, .border = {203, 178, 139, 255},
        .sel = {226, 203, 164, 255}
    };
    a->themes[1] = (Theme){
        .name = "Claro",
        .bg = {250, 250, 247, 255}, .panel = {239, 239, 234, 255},
        .fg = {30, 30, 30, 255}, .muted = {95, 95, 91, 255},
        .accent = {47, 93, 138, 255}, .border = {216, 216, 209, 255},
        .sel = {229, 234, 240, 255}
    };
    a->themes[2] = (Theme){
        .name = "Noche",
        .bg = {27, 27, 29, 255}, .panel = {37, 37, 40, 255},
        .fg = {216, 211, 199, 255}, .muted = {160, 154, 141, 255},
        .accent = {217, 164, 65, 255}, .border = {58, 58, 63, 255},
        .sel = {48, 48, 53, 255}
    };
    a->themes[3] = (Theme){
        .name = "Ámbar",
        .bg = {43, 30, 16, 255}, .panel = {56, 40, 21, 255},
        .fg = {242, 227, 198, 255}, .muted = {196, 170, 132, 255},
        .accent = {240, 178, 74, 255}, .border = {81, 60, 34, 255},
        .sel = {70, 51, 28, 255}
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

/* Caché de texturas de texto: evita re-renderizar glifos y crear/destruir
   texturas en cada frame (clave para que la UI sea fluida en el N270). */
#define TCACHE_SLOTS 512
#define TCACHE_RESET_AT 420
typedef struct {
    int used;
    unsigned hash;
    TTF_Font *font;
    Uint8 r, g, b, a;
    char *text;
    SDL_Texture *tex;
    int w, h;
} TextCacheEnt;
static TextCacheEnt g_tcache[TCACHE_SLOTS];
static int g_tcache_used = 0;

static void text_cache_clear(void) {
    for (int i = 0; i < TCACHE_SLOTS; i++) {
        if (!g_tcache[i].used) continue;
        if (g_tcache[i].tex) SDL_DestroyTexture(g_tcache[i].tex);
        free(g_tcache[i].text);
        memset(&g_tcache[i], 0, sizeof g_tcache[i]);
    }
    g_tcache_used = 0;
}

static SDL_Texture *text_cache_get(App *a, TTF_Font *font, const char *s, SDL_Color c,
                                   int *out_w, int *out_h) {
    unsigned h = 2166136261u;
    const unsigned char *p = (const unsigned char *)s;
    unsigned fbits = (unsigned)(uintptr_t)font;
    h = (h ^ fbits) * 16777619u;
    h = (h ^ fbits >> 8) * 16777619u;
    h = (h ^ ((unsigned)c.r << 24 | (unsigned)c.g << 16 | (unsigned)c.b << 8 | c.a)) * 16777619u;
    while (*p) { h ^= *p++; h *= 16777619u; }
    unsigned idx = h & (TCACHE_SLOTS - 1);
    while (g_tcache[idx].used) {
        TextCacheEnt *e = &g_tcache[idx];
        if (e->hash == h && e->font == font && e->r == c.r && e->g == c.g &&
            e->b == c.b && e->a == c.a && strcmp(e->text, s) == 0) {
            *out_w = e->w;
            *out_h = e->h;
            return e->tex;
        }
        idx = (idx + 1) & (TCACHE_SLOTS - 1);
        if (idx == (h & (TCACHE_SLOTS - 1))) break;
    }
    if (g_tcache_used >= TCACHE_RESET_AT) {
        text_cache_clear();
        idx = h & (TCACHE_SLOTS - 1);
    }
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, s, c);
    if (!surf) return NULL;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(a->ren, surf);
    int w = surf->w, hh = surf->h;
    SDL_FreeSurface(surf);
    if (!tex) return NULL;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    while (g_tcache[idx].used) idx = (idx + 1) & (TCACHE_SLOTS - 1);
    TextCacheEnt *e = &g_tcache[idx];
    e->used = 1;
    e->hash = h;
    e->font = font;
    e->r = c.r; e->g = c.g; e->b = c.b; e->a = c.a;
    e->text = strdup(s);
    e->tex = tex;
    e->w = w; e->h = hh;
    g_tcache_used++;
    *out_w = w;
    *out_h = hh;
    return tex;
}

/* align: 0 izq, 1 centro, 2 der */
static void draw_text(App *a, TTF_Font *font, const char *s, SDL_Color c, int x, int y, int maxw, int align) {
    if (!s || !*s || !font) return;
    char clipped[1200];
    if (maxw > 0) ellipsize(font, s, maxw, clipped, sizeof clipped);
    else snprintf(clipped, sizeof clipped, "%s", s);
    int w = 0, h = 0;
    SDL_Texture *tex = text_cache_get(a, font, clipped, c, &w, &h);
    if (!tex) return;
    int dx = x;
    if (align == 1) dx = x - w / 2;
    else if (align == 2) dx = x - w;
    SDL_Rect dst = {dx, y, w, h};
    SDL_RenderCopy(a->ren, tex, NULL, &dst);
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

static void battery_read(App *a) {
    int present = 0, pct = 0, charging = 0;
    glob_t g;
    if (glob("/sys/class/power_supply/BAT*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            char path[512], status[64] = "";
            snprintf(path, sizeof path, "%s/capacity", g.gl_pathv[i]);
            int cap = read_int_file(path, -1);
            if (cap < 0) {
                snprintf(path, sizeof path, "%s/energy_now", g.gl_pathv[i]);
                long long now = 0, full = 0;
                if (read_file(path, status, sizeof status) > 0) now = atoll(status);
                snprintf(path, sizeof path, "%s/energy_full", g.gl_pathv[i]);
                if (read_file(path, status, sizeof status) > 0) full = atoll(status);
                if (now > 0 && full > 0) cap = (int)(now * 100 / full);
            }
            snprintf(path, sizeof path, "%s/status", g.gl_pathv[i]);
            read_trimmed(path, status, sizeof status);
            if (cap >= 0) {
                present = 1;
                pct = cap > 100 ? 100 : cap;
                if (strcasecmp(status, "Charging") == 0 || strcasecmp(status, "Full") == 0)
                    charging = 1;
                break;
            }
        }
        globfree(&g);
    }
    a->battery_present = present;
    a->battery_pct = pct;
    a->battery_charging = charging;
}

static int wifi_is_active(void) {
    /* Si hay rfkill wlan, manda su estado (radio bloqueada = apagada aunque
       el módulo b43 siga cargado para controlar el LED). */
    glob_t g;
    if (glob("/sys/class/rfkill/rfkill*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            char path[512], type[32] = "";
            snprintf(path, sizeof path, "%s/type", g.gl_pathv[i]);
            read_trimmed(path, type, sizeof type);
            if (strcasecmp(type, "wlan") != 0) continue;
            snprintf(path, sizeof path, "%s/soft", g.gl_pathv[i]);
            int soft = read_int_file(path, 0);
            snprintf(path, sizeof path, "%s/hard", g.gl_pathv[i]);
            int hard = read_int_file(path, 0);
            globfree(&g);
            return (soft == 0 && hard == 0);
        }
        globfree(&g);
    }
    int active = 0;
    if (glob("/sys/class/net/wlan*", 0, NULL, &g) == 0) {
        active = g.gl_pathc > 0;
        globfree(&g);
    }
    if (!active && glob("/sys/class/net/wlp*", 0, NULL, &g) == 0) {
        active = g.gl_pathc > 0;
        globfree(&g);
    }
    return active;
}

static void refresh_net_ip(App *a) {
    char best[32] = "";
    char wlan[32] = "";
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP)) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
            char ip[INET_ADDRSTRLEN];
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip)) continue;
            if (strncmp(ip, "127.", 4) == 0) continue;
            if (strncmp(ifa->ifa_name, "wlan", 4) == 0 ||
                strncmp(ifa->ifa_name, "wlp", 3) == 0) {
                snprintf(wlan, sizeof wlan, "%s", ip);
                break;
            }
            if (!best[0] && (strncmp(ifa->ifa_name, "eth", 3) == 0 ||
                             strncmp(ifa->ifa_name, "en", 2) == 0))
                snprintf(best, sizeof best, "%s", ip);
        }
        freeifaddrs(ifs);
    }
    const char *ip = wlan[0] ? wlan : best;
    if (strcmp(a->net_ip, ip) != 0) {
        snprintf(a->net_ip, sizeof a->net_ip, "%s", ip);
        a->need_redraw = 1;
    }
}

static void update_power_state(App *a, int force) {
    int mains = ac_is_online();
    battery_read(a);
    refresh_net_ip(a);
    int plugged = mains || a->battery_charging;
    int wifi = wifi_is_active();
    if (force || plugged != a->ac_state) {
        a->ac_state = plugged;
        char cmd[160];
        snprintf(cmd, sizeof cmd, DISK_BIN " %s >/dev/null 2>&1", plugged ? "on" : "off");
        if (system(cmd) != -1) { /* hdparm puede no existir en QEMU */ }
        logmsg("alimentación: %s", plugged ? "AC (disco siempre activo)" : "batería");
    }
    if (force || wifi != a->wifi_up)
        a->wifi_up = wifi;
    a->need_redraw = 1;
}

/* ------------------------------------------------------------------ */
/* WiFi: redes guardadas y escaneo                                     */
/* ------------------------------------------------------------------ */

static int wifi_saved_index(App *a, const char *ssid) {
    for (int i = 0; i < a->nsaved_wifi; i++)
        if (strcmp(a->saved_wifi[i].ssid, ssid) == 0) return i;
    return -1;
}

static void load_saved_wifi(App *a) {
    a->nsaved_wifi = 0;
    char buf[4096];
    if (read_file(WIFI_FILE, buf, sizeof buf) <= 0) return;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *psk = tab + 1;
        char *cr = strchr(psk, '\r');
        if (cr) *cr = 0;
        if (!line[0] || a->nsaved_wifi >= MAX_SAVED_WIFI) continue;
        WifiNet *w = &a->saved_wifi[a->nsaved_wifi++];
        snprintf(w->ssid, sizeof w->ssid, "%s", line);
        snprintf(w->psk, sizeof w->psk, "%s", psk);
    }
}

static void write_saved_wifi(App *a) {
    char buf[MAX_SAVED_WIFI * 140 + 16];
    size_t off = 0;
    for (int i = 0; i < a->nsaved_wifi; i++) {
        off += (size_t)snprintf(buf + off, sizeof buf - off, "%s\t%s\n",
                                a->saved_wifi[i].ssid, a->saved_wifi[i].psk);
        if (off >= sizeof buf - 140) break;
    }
    write_atomic(WIFI_FILE, buf, off);
    a->dirty = 1;
}

static void wifi_save_net(App *a, const char *ssid, const char *psk) {
    if (!ssid || !ssid[0]) return;
    int idx = wifi_saved_index(a, ssid);
    if (idx < 0) {
        if (a->nsaved_wifi >= MAX_SAVED_WIFI) idx = MAX_SAVED_WIFI - 1;
        else idx = a->nsaved_wifi++;
        snprintf(a->saved_wifi[idx].ssid, sizeof a->saved_wifi[idx].ssid, "%s", ssid);
    }
    snprintf(a->saved_wifi[idx].psk, sizeof a->saved_wifi[idx].psk, "%s", psk ? psk : "");
    write_saved_wifi(a);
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
    char buf[160];
    int n = snprintf(buf, sizeof buf, "{\"theme\":%d,\"font_size\":%d,\"line_height\":%d}\n",
                     a->theme, a->font_size, a->line_height);
    write_atomic(SETTINGS_FILE, buf, n);
    a->dirty = 1;
}

static void load_settings(App *a) {
    char buf[256];
    a->theme = 0;
    a->font_size = 18;
    a->line_height = 175;
    if (read_file(SETTINGS_FILE, buf, sizeof buf) > 0) {
        long long v = 0;
        if (parse_json_long(buf, "theme", &v) == 0 && v >= 0 && v < 4) a->theme = (int)v;
        if (parse_json_long(buf, "font_size", &v) == 0 && v >= 10 && v <= 28)
            a->font_size = (int)v;
        if (parse_json_long(buf, "line_height", &v) == 0 && v >= 120 && v <= 200)
            a->line_height = (int)v;
    }
    snprintf(a->sync_url, sizeof a->sync_url, "%s", DEFAULT_SYNC_URL);
    char ubuf[256];
    if (read_file(SYNC_URL_FILE, ubuf, sizeof ubuf) > 0) {
        char *nl = strpbrk(ubuf, "\r\n");
        if (nl) *nl = 0;
        if (ubuf[0]) snprintf(a->sync_url, sizeof a->sync_url, "%s", ubuf);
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
             "body { background-color: #%02x%02x%02x !important; line-height: %.2f !important; }",
             t->fg.r, t->fg.g, t->fg.b, t->bg.r, t->bg.g, t->bg.b,
             (double)a->line_height / 100.0);
}

static int reader_layout_w(App *a) {
    return a->notes_active ? NOTES_HALF_W : CONTENT_W;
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
        fz_layout_document(ctx, doc, reader_layout_w(a), CONTENT_H, (float)a->font_size);
    } fz_catch(ctx) {
        snprintf(err, errsz, "%s", fz_caught_message(ctx));
        if (doc) { fz_drop_document(ctx, doc); doc = NULL; }
    }
    return doc;
}

static void close_reader_doc(App *a) {
    if (a->page_tex) { SDL_DestroyTexture(a->page_tex); a->page_tex = NULL; }
    if (a->next_tex) { SDL_DestroyTexture(a->next_tex); a->next_tex = NULL; }
    a->page_tex_w = a->page_tex_h = 0;
    a->next_tex_w = a->next_tex_h = 0;
    a->next_page = -1;
    if (a->doc) { fz_drop_document(a->mctx, a->doc); a->doc = NULL; }
}

static int render_page_texture(App *a, int page, SDL_Texture **out, int *out_w, int *out_h) {
    if (!a->doc) return -1;
    fz_context *ctx = a->mctx;
    fz_pixmap *pix = NULL;
    SDL_Texture *tex = NULL;
    fz_var(pix);
    int ok = -1;
    fz_try(ctx) {
        pix = fz_new_pixmap_from_page_number(ctx, a->doc, page, fz_identity, fz_device_rgb(ctx), 0);
        tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_RGB24,
                                SDL_TEXTUREACCESS_STREAMING, pix->w, pix->h);
        if (tex) {
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
            SDL_UpdateTexture(tex, NULL, pix->samples, pix->stride);
            *out = tex;
            *out_w = pix->w;
            *out_h = pix->h;
            ok = 0;
        }
    } fz_always(ctx) {
        if (pix) fz_drop_pixmap(ctx, pix);
    } fz_catch(ctx) {
        logmsg("error render página %d: %s", page + 1, fz_caught_message(ctx));
    }
    if (ok != 0 && tex) SDL_DestroyTexture(tex);
    return ok;
}

static int render_reader_page(App *a) {
    if (!a->doc) return -1;
    if (a->next_tex) { SDL_DestroyTexture(a->next_tex); a->next_tex = NULL; }
    a->next_page = -1;
    SDL_Texture *tex = NULL;
    int tw = 0, th = 0;
    if (render_page_texture(a, a->page, &tex, &tw, &th) != 0) return -1;
    if (a->page_tex) SDL_DestroyTexture(a->page_tex);
    a->page_tex = tex;
    a->page_tex_w = tw;
    a->page_tex_h = th;
    return 0;
}

static void prefetch_next_page(App *a) {
    if (a->mode != MODE_READER || !a->doc || a->notes_active) return;
    if (a->next_tex) return;
    int p = a->page + 1;
    if (p >= a->total) return;
    SDL_Texture *tex = NULL;
    int tw = 0, th = 0;
    if (render_page_texture(a, p, &tex, &tw, &th) == 0) {
        a->next_tex = tex;
        a->next_tex_w = tw;
        a->next_tex_h = th;
        a->next_page = p;
    }
}

static void show_notice(App *a, const char *title, const char *body) {
    snprintf(a->modal_title, sizeof a->modal_title, "%s", title);
    snprintf(a->modal_body, sizeof a->modal_body, "%s", body);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Enter para cerrar");
    a->modal = MODAL_NOTICE;
    a->osd[0] = 0;
    a->need_redraw = 1;
}

static void wifi_scan_and_show(App *a) {
    a->wifi_was_active = wifi_is_active();
    snprintf(a->modal_title, sizeof a->modal_title, "Redes WiFi");
    snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y buscando redes…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    draw_current(a);
    SDL_RenderPresent(a->ren);

    char cmd[256];
    snprintf(cmd, sizeof cmd, "%s scan > %s/wifi-scan.txt 2>/dev/null", WIFI_BIN, RUN_DIR);
    int st = system(cmd);
    (void)st;
    load_saved_wifi(a);
    a->nwifi_scan = 0;
    a->wifi_sel = 0;
    size_t len = 0;
    char *buf = read_whole_file(RUN_DIR "/wifi-scan.txt", &len);
    if (buf) {
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line && a->nwifi_scan < MAX_SCAN_WIFI;
             line = strtok_r(NULL, "\n", &save)) {
            char *cr = strchr(line, '\r');
            if (cr) *cr = 0;
            if (!line[0]) continue;
            int dup = 0;
            for (int i = 0; i < a->nwifi_scan; i++)
                if (strcmp(a->wifi_scan[i], line) == 0) { dup = 1; break; }
            if (dup) continue;
            snprintf(a->wifi_scan[a->nwifi_scan++], sizeof a->wifi_scan[0], "%s", line);
        }
        free(buf);
    }
    update_power_state(a, 1);
    if (a->nwifi_scan == 0) {
        if (!a->wifi_was_active) {
            char oc[256];
            snprintf(oc, sizeof oc, "%s off >/dev/null 2>&1", WIFI_BIN);
            if (system(oc) != -1) { /* apagar WiFi tras escaneo fallido */ }
        }
        update_power_state(a, 1);
        show_notice(a, "Redes WiFi",
                    "No se encontraron redes. Verificá que el WiFi esté disponible y reintentá con W.");
    } else {
        a->modal = MODAL_WIFI_LIST;
        a->need_redraw = 1;
    }
}

static void wifi_modal_close(App *a, int save_and_connect_hint) {
    if (!a->wifi_was_active) {
        char cmd[256];
        snprintf(cmd, sizeof cmd, "%s off >/dev/null 2>&1", WIFI_BIN);
        if (system(cmd) != -1) { /* apagar WiFi al cerrar si estaba apagada antes */ }
    }
    a->modal = MODAL_NONE;
    update_power_state(a, 1);
    if (save_and_connect_hint) {
        show_notice(a, "WiFi guardada",
                    "La red se guardó. Se conectará automáticamente al sincronizar con S.");
    } else {
        a->need_redraw = 1;
    }
}

static void wifi_connect_saved(App *a) {
    char ssid[65];
    snprintf(ssid, sizeof ssid, "%s", a->wifi_pending_ssid);
    snprintf(a->modal_title, sizeof a->modal_title, "Conectando WiFi");
    snprintf(a->modal_body, sizeof a->modal_body, "Probando conexión a «%s»…", ssid);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    draw_current(a);
    SDL_RenderPresent(a->ren);
    int st = system(WIFI_BIN " connect > " RUN_DIR "/wifi-connect.log 2>&1");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    a->modal = MODAL_NONE;
    if (rc == 0) {
        update_power_state(a, 1);
        char body[512];
        if (a->net_ip[0])
            snprintf(body, sizeof body,
                     "Conectado a «%s» · IP %s\nWiFi encendido · rsync://%s:8730/books/ · SMB \\\\%s\\books",
                     ssid, a->net_ip, a->net_ip, a->net_ip);
        else
            snprintf(body, sizeof body,
                     "Conectado a «%s». WiFi encendido (sin IP visible todavía).", ssid);
        show_notice(a, "WiFi conectado", body);
    } else {
        system(WIFI_BIN " off >/dev/null 2>&1");
        update_power_state(a, 1);
        show_notice(a, "No se pudo conectar",
                    "No se asoció o no obtuvo IP. Revisá la contraseña y el alcance de la red; probá de nuevo con W.");
    }
    a->need_redraw = 1;
}

static void open_settings(App *a) {
    snprintf(a->sync_url_edit, sizeof a->sync_url_edit, "%s", a->sync_url);
    a->modal = MODAL_SYNC_URL;
    a->need_redraw = 1;
}

static void save_settings_url(App *a) {
    char *p = a->sync_url_edit;
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strlen(p);
    while (n > 0 && (p[n-1] == ' ' || p[n-1] == '\t' || p[n-1] == '\r' || p[n-1] == '\n')) n--;
    if (n == 0) {
        snprintf(a->sync_url, sizeof a->sync_url, "%s", DEFAULT_SYNC_URL);
    } else {
        if (n >= sizeof a->sync_url) n = sizeof a->sync_url - 1;
        memcpy(a->sync_url, p, n);
        a->sync_url[n] = 0;
    }
    char buf[300];
    int len = snprintf(buf, sizeof buf, "%s\n", a->sync_url);
    write_atomic(SYNC_URL_FILE, buf, (size_t)len);
    a->dirty = 1;
    a->modal = MODAL_NONE;
    show_osd(a, "Servidor guardado");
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

static void reader_goto(App *a, int page) {
    if (!a->doc || a->total <= 0) return;
    if (page < 0) page = 0;
    if (page >= a->total) page = a->total - 1;
    if (page == a->page) return;
    a->page = page;
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void flatten_outline(App *a, fz_outline *o, int depth) {
    for (; o && a->noutline < MAX_OUTLINE; o = o->next) {
        if (o->title && o->title[0]) {
            OutlineItem *it = &a->outline[a->noutline++];
            snprintf(it->title, sizeof it->title, "%s", o->title);
            collapse_spaces(it->title);
            int pg = -1;
            fz_try(a->mctx) {
                /* En EPUB el campo page del outline viene sin resolver (-1,-1):
                   hay que resolver el uri/anchor con fz_resolve_link. */
                if (o->uri && o->uri[0]) {
                    float x = 0, y = 0;
                    fz_location loc = fz_resolve_link(a->mctx, a->doc, o->uri, &x, &y);
                    pg = fz_page_number_from_location(a->mctx, a->doc, loc);
                }
                if (pg < 0 && o->page.chapter >= 0)
                    pg = fz_page_number_from_location(a->mctx, a->doc, o->page);
            } fz_catch(a->mctx) {
                if (pg < 0) pg = 0;
            }
            if (pg < 0) pg = 0;
            it->page = pg;
            it->depth = depth;
        }
        if (o->down) flatten_outline(a, o->down, depth + 1);
    }
}

static void open_chapter_list(App *a) {
    if (!a->doc || a->mode != MODE_READER) return;
    a->noutline = 0;
    a->outline_sel = 0;
    fz_outline *outline = NULL;
    fz_try(a->mctx) {
        outline = fz_load_outline(a->mctx, a->doc);
    } fz_catch(a->mctx) {
        outline = NULL;
    }
    if (!outline) {
        show_notice(a, "Capítulos", "Este libro no tiene una lista de capítulos.");
        return;
    }
    flatten_outline(a, outline, 0);
    fz_drop_outline(a->mctx, outline);
    if (a->noutline == 0) {
        show_notice(a, "Capítulos", "Este libro no tiene una lista de capítulos.");
        return;
    }
    int best = 0;
    for (int i = 0; i < a->noutline; i++)
        if (a->outline[i].page <= a->page) best = i;
    a->outline_sel = best;
    a->modal = MODAL_CHAPTERS;
    a->need_redraw = 1;
}

static void open_goto_page(App *a) {
    if (!a->doc || a->mode != MODE_READER) return;
    a->goto_buf[0] = 0;
    a->modal = MODAL_GOTO_PAGE;
    a->need_redraw = 1;
}

static void goto_page_confirm(App *a) {
    if (!a->goto_buf[0]) { a->modal = MODAL_NONE; a->need_redraw = 1; return; }
    int n = atoi(a->goto_buf);
    a->modal = MODAL_NONE;
    reader_goto(a, n - 1);
    a->need_redraw = 1;
}

static void reader_relayout(App *a) {
    if (a->mode != MODE_READER || !a->doc) return;
    int idx = a->cur_book;
    save_progress(a);
    close_reader_doc(a);
    open_book(a, idx);
}

/* --- Notas en texto plano (v2), a media pantalla con el lector --- */

static void note_path(App *a, char *out, size_t sz) {
    if (a->cur_book >= 0 && a->cur_book < a->nbooks)
        snprintf(out, sz, "%s/%s.txt", NOTES_DIR, a->books[a->cur_book].id);
    else
        snprintf(out, sz, "%s/general.txt", NOTES_DIR);
}

static void notes_load(App *a) {
    char path[1200];
    mkdir(NOTES_DIR, 0755);
    note_path(a, path, sizeof path);
    int n = read_file(path, a->notes, sizeof a->notes);
    if (n < 0) n = 0;
    a->notes_len = (size_t)n;
    a->notes_cursor = a->notes_len;
}

static void notes_save(App *a) {
    char path[1200];
    mkdir(NOTES_DIR, 0755);
    note_path(a, path, sizeof path);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(a->notes, 1, a->notes_len, f);
    fclose(f);
    a->dirty = 1;
}

static void toggle_notes(App *a) {
    if (a->mode != MODE_READER) return;
    if (!a->notes_active) {
        if (a->cur_book < 0 || !a->doc) return;
        save_progress(a);
        close_reader_doc(a);
        a->notes_active = 1;
        notes_load(a);
        int idx = a->cur_book;
        open_book(a, idx);
    } else {
        notes_save(a);
        int idx = a->cur_book;
        save_progress(a);
        close_reader_doc(a);
        a->notes_active = 0;
        open_book(a, idx);
    }
    a->need_redraw = 1;
}

static void notes_insert(App *a, const char *s, size_t add) {
    if (add == 0) return;
    if (a->notes_len + add >= sizeof(a->notes) - 1) return;
    memmove(a->notes + a->notes_cursor + add, a->notes + a->notes_cursor,
            a->notes_len - a->notes_cursor + 1);
    memcpy(a->notes + a->notes_cursor, s, add);
    a->notes_len += add;
    a->notes_cursor += add;
    notes_save(a);
    a->need_redraw = 1;
}

static void notes_backspace(App *a) {
    if (a->notes_cursor == 0) return;
    size_t p = a->notes_cursor - 1;
    while (p > 0 && ((unsigned char)a->notes[p] & 0xC0) == 0x80) p--;
    size_t remove = a->notes_cursor - p;
    memmove(a->notes + p, a->notes + a->notes_cursor,
            a->notes_len - a->notes_cursor + 1);
    a->notes_len -= remove;
    a->notes_cursor = p;
    notes_save(a);
    a->need_redraw = 1;
}

static void notes_move_cursor(App *a, int dir) {
    if (dir < 0) {
        if (a->notes_cursor == 0) return;
        size_t p = a->notes_cursor - 1;
        while (p > 0 && ((unsigned char)a->notes[p] & 0xC0) == 0x80) p--;
        a->notes_cursor = p;
    } else {
        if (a->notes_cursor >= a->notes_len) return;
        size_t p = a->notes_cursor + 1;
        while (p < a->notes_len && ((unsigned char)a->notes[p] & 0xC0) == 0x80) p++;
        a->notes_cursor = p;
    }
    a->need_redraw = 1;
}

static void adjust_font_size(App *a, int delta) {
    int ns = a->font_size + delta;
    if (ns < 10) ns = 10;
    if (ns > 28) ns = 28;
    if (ns == a->font_size) {
        show_osd(a, "Texto %d", a->font_size);
        return;
    }
    a->font_size = ns;
    save_settings(a);
    reader_relayout(a);
    show_osd(a, "Texto %d", a->font_size);
}

static void cycle_line_height(App *a) {
    static const int steps[] = { 130, 145, 160, 175 };
    int n = (int)(sizeof(steps) / sizeof(steps[0]));
    int next = steps[0];
    for (int i = 0; i < n; i++) {
        if (steps[i] == a->line_height) { next = steps[(i + 1) % n]; break; }
    }
    a->line_height = next;
    save_settings(a);
    reader_relayout(a);
    show_osd(a, "Interlineado %.2f", (double)a->line_height / 100.0);
}

static void reader_next(App *a) {
    if (!a->doc || a->page >= a->total - 1) return;
    if (a->next_tex && a->next_page == a->page + 1 && !a->notes_active) {
        if (a->page_tex) SDL_DestroyTexture(a->page_tex);
        a->page_tex = a->next_tex;
        a->page_tex_w = a->next_tex_w;
        a->page_tex_h = a->next_tex_h;
        a->next_tex = NULL;
        a->next_page = -1;
        a->page++;
    } else {
        a->page++;
        render_reader_page(a);
    }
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
        a->theme = (a->theme + 1) % 4;
        save_settings(a);
        open_book(a, idx);
        if (a->mode == MODE_READER) show_osd(a, "Tema: %s", a->themes[a->theme].name);
    } else {
        a->theme = (a->theme + 1) % 4;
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
    snprintf(a->modal_hint, sizeof a->modal_hint, "Enter = Apagar      S = Suspender      Esc = Cancelar");
    a->modal = MODAL_CONFIRM_POWER;
    a->need_redraw = 1;
}

static void do_poweroff(App *a) {
    if (a->notes_active) notes_save(a);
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

    int st = system(SYNC_BIN " >/tmp/notbook-sync.log 2>&1");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    rescan_library(a, keep_id[0] ? keep_id : a->last_id);
    int added = a->nbooks - before;
    char body[512];
    if (rc == 0) {
        if (a->net_ip[0])
            snprintf(a->modal_body, sizeof a->modal_body,
                     "Biblioteca actualizada: %d libros (%+d nuevos).\nIP %s · rsync externo: rsync://%s:8730/books/",
                     a->nbooks, added, a->net_ip, a->net_ip);
        else
            snprintf(a->modal_body, sizeof a->modal_body,
                     "Biblioteca actualizada: %d libros (%+d nuevos).", a->nbooks, added);
    } else {
        snprintf(a->modal_body, sizeof a->modal_body,
                 "No se pudo sincronizar. Configurá el WiFi con W o revisá /etc/notbook/sync.conf.");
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
    if (a->notes_active) notes_save(a);
    if (a->mode == MODE_READER && a->doc) save_progress(a);
    if (strcmp(reason, "Suspensión manual") == 0) {
        snprintf(a->modal_title, sizeof a->modal_title, "Suspender");
        snprintf(a->modal_body, sizeof a->modal_body,
                 "Se guarda el estado y se suspende el equipo…");
    } else {
        snprintf(a->modal_title, sizeof a->modal_title, "Batería baja");
        snprintf(a->modal_body, sizeof a->modal_body,
                 "%s. Guardando estado y suspendiendo…", reason);
    }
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

    if (a->modal == MODAL_WIFI_LIST) {
        int extra = (a->wifi_was_active && a->wifi_up) ? 1 : 0;
        int rows = a->nwifi_scan + extra;
        int w = 640, h = 150 + rows * 38;
        if (h > 540) h = 540;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 28, 5, 32, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Redes WiFi", t->fg, x + 50, y + 22, w - 90, 0);
        draw_text(a, a->f_small, "Elegí una red para guardarla (se conecta sola al sincronizar)",
                  t->muted, x + 34, y + 66, w - 68, 0);
        int row_y = y + 96;
        for (int i = 0; i < a->nwifi_scan; i++) {
            int ry = row_y + i * 38;
            int selected = i == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, 32, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, a->wifi_scan[i], t->fg,
                      x + 42, ry + 5, w - 190, 0);
            if (wifi_saved_index(a, a->wifi_scan[i]) >= 0)
                draw_text(a, a->f_small, "guardada", t->accent,
                          x + w - 40, ry + 8, 110, 2);
        }
        if (extra) {
            int i = a->nwifi_scan;
            int ry = row_y + i * 38;
            int selected = i == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, 32, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, "Apagar WiFi",
                      t->accent, x + 42, ry + 5, w - 190, 0);
        }
        draw_text(a, a->f_small, "↑↓ Elegir   Enter Aceptar   Esc Cancelar",
                  t->accent, x + w / 2, y + h - 36, w - 60, 1);
        return;
    }

    if (a->modal == MODAL_WIFI_PASS) {
        int w = 640, h = 250;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 28, 5, 32, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Contraseña WiFi", t->fg, x + 50, y + 22, w - 90, 0);
        char netline[128];
        snprintf(netline, sizeof netline, "Red: %s", a->wifi_pending_ssid);
        draw_text(a, a->f_ui, netline, t->muted, x + 34, y + 72, w - 68, 0);
        int bx = x + 34, by = y + 108, bw = w - 68, bh = 42;
        fill_round_rect(a->ren, bx, by, bw, bh, 10, t->bg, 255);
        draw_outline_round(a->ren, bx, by, bw, bh, 10, t->accent, 255);
        if (a->wifi_pass[0]) {
            char masked[140] = "";
            size_t n = strlen(a->wifi_pass);
            if (n > 60) n = 60;
            for (size_t i = 0; i < n; i++) masked[i] = '*';
            masked[n] = '_';
            masked[n + 1] = 0;
            draw_text(a, a->f_ui, masked, t->fg, bx + 14, by + 9, bw - 28, 0);
        } else {
            draw_text(a, a->f_small, "Escribí la contraseña (Enter vacío = red abierta)",
                      t->muted, bx + 14, by + 12, bw - 28, 0);
        }
        draw_text(a, a->f_small, "Enter Guardar   Esc Cancelar",
                  t->accent, x + w / 2, y + h - 36, w - 60, 1);
        return;
    }

    if (a->modal == MODAL_GOTO_PAGE) {
        int w = 480, h = 190;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 26, 5, 30, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Ir a página", t->fg, x + 50, y + 20, w - 90, 0);
        char line[128];
        snprintf(line, sizeof line, "Número de página (1 – %d)", a->total);
        draw_text(a, a->f_small, line, t->muted, x + 34, y + 68, w - 68, 0);
        int bx = x + 34, by = y + 92, bw = w - 68, bh = 34;
        fill_round_rect(a->ren, bx, by, bw, bh, 8, t->bg, 255);
        draw_outline_round(a->ren, bx, by, bw, bh, 8, t->accent, 255);
        char shown[32];
        snprintf(shown, sizeof shown, "%s_", a->goto_buf);
        draw_text(a, a->f_ui, shown, t->fg, bx + 14, by + 5, bw - 28, 0);
        draw_text(a, a->f_small, "Enter Ir   Esc Cancelar",
                  t->accent, x + w / 2, y + h - 34, w - 60, 1);
        return;
    }

    if (a->modal == MODAL_CHAPTERS) {
        int w = 720, h = 500;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 24, 5, 28, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Capítulos", t->fg, x + 50, y + 18, w - 90, 0);
        int rows = 11;
        int row_h = 31;
        int list_y = y + 64;
        int first = 0;
        if (a->outline_sel >= rows / 2) first = a->outline_sel - rows / 2;
        if (first > a->noutline - rows) first = a->noutline - rows;
        if (first < 0) first = 0;
        for (int i = first; i < a->noutline && i < first + rows; i++) {
            OutlineItem *it = &a->outline[i];
            int ry = list_y + (i - first) * row_h;
            int sel = (i == a->outline_sel);
            if (sel)
                fill_round_rect(a->ren, x + 22, ry, w - 44, 26, 7, t->sel, 255);
            int ind = it->depth * 14;
            if (ind > 42) ind = 42;
            draw_text(a, sel ? a->f_ui_b : a->f_ui, it->title, t->fg,
                      x + 38 + ind, ry + 3, w - 180 - ind, 0);
            char pg[32];
            snprintf(pg, sizeof pg, "%d", it->page + 1);
            draw_text(a, a->f_small, pg, t->muted, x + w - 34, ry + 6, 50, 2);
        }
        draw_text(a, a->f_small, "↑↓ Elegir   Enter Ir al capítulo   Esc Cancelar",
                  t->accent, x + w / 2, y + h - 34, w - 60, 1);
        return;
    }

    if (a->modal == MODAL_SYNC_URL) {
        int w = 760, h = 206;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 26, 5, 30, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Servidor de sincronización", t->fg, x + 50, y + 20, w - 90, 0);
        draw_text(a, a->f_small, "URL de rsync (ej. rsync://192.168.0.10:8730/ebooks/)",
                  t->muted, x + 34, y + 68, w - 68, 0);
        int bx = x + 34, by = y + 92, bw = w - 68, bh = 34;
        fill_round_rect(a->ren, bx, by, bw, bh, 8, t->bg, 255);
        draw_outline_round(a->ren, bx, by, bw, bh, 8, t->accent, 255);
        char shown[300];
        snprintf(shown, sizeof shown, "%s_", a->sync_url_edit);
        draw_text(a, a->f_ui, shown, t->fg, bx + 14, by + 5, bw - 28, 0);
        draw_text(a, a->f_small, "Enter Guardar   Esc Cancelar",
                  t->accent, x + w / 2, y + h - 34, w - 60, 1);
        return;
    }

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

    draw_text(a, a->f_h1, "Biblioteca", t->fg, 20, 16, 0, 0);
    fill_round_rect(a->ren, 20, 62, 46, 4, 2, t->accent, 255);
    char count[128];
    if (a->query[0])
        snprintf(count, sizeof count, "%d de %d libros", a->nfiltered, a->nbooks);
    else
        snprintf(count, sizeof count, "%d libros", a->nbooks);
    draw_text(a, a->f_small, count, t->muted, 848, 38, 220, 2);
    fill_round_rect(a->ren, 20, 74, 828, 1, 0, t->border, 255);

    /* buscador */
    int sy = 86, sh = 32;
    fill_round_rect(a->ren, 20, sy, 828, sh, 8, t->panel, 255);
    if (a->search_active)
        draw_outline_round(a->ren, 20, sy, 828, sh, 8, t->accent, 255);
    else
        draw_outline_round(a->ren, 20, sy, 828, sh, 8, t->border, 120);
    if (a->query[0]) {
        char qtext[300];
        snprintf(qtext, sizeof qtext, "%s%s", a->query, a->search_active ? "_" : "");
        draw_text(a, a->f_ui, qtext, t->fg, 38, sy + 4, 740, 0);
        if (!a->search_active)
            draw_text(a, a->f_small, "Esc limpia", t->muted, 834, sy + 9, 150, 2);
    } else {
        draw_text(a, a->f_ui,
                  a->search_active ? "Escribí para buscar por título o autor…"
                                   : "Buscar por título o autor…   ( / )",
                  t->muted, 38, sy + 4, 740, 0);
    }

    /* grilla 4 x 2 */
    int col_w = 207, row_h = 194;
    int grid_y = 140;
    if (a->nfiltered == 0) {
        if (a->query[0]) {
            char msg[400];
            snprintf(msg, sizeof msg, "Sin resultados para «%s»", a->query);
            draw_text(a, a->f_ui, msg, t->fg, 434, 280, 760, 1);
            draw_text(a, a->f_small, "Esc limpia la búsqueda", t->muted, 434, 316, 600, 1);
        } else {
            draw_text(a, a->f_ui, "No hay libros en /data/books", t->fg, 434, 280, 760, 1);
            draw_text(a, a->f_small, "Poné EPUBs ahí o sincronizá con S", t->muted, 434, 316, 760, 1);
        }
    } else {
        int start = (a->sel / 8) * 8;
        for (int i = start; i < a->nfiltered && i < start + 8; i++) {
            Book *b = &a->books[a->filtered[i]];
            int slot = i - start;
            int col = slot % 4, row = slot / 4;
            int cx = 20 + col * col_w;
            int cy = grid_y + row * row_h;
            int selected = (i == a->sel);
            if (selected)
                fill_round_rect(a->ren, cx + 5, cy - 8, 197, 188, 12, t->sel, 255);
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
            draw_text(a, a->f_med_b, b->title, t->fg,
                      cx + col_w / 2, cy + COVER_H + 7, 195, 1);
            draw_text(a, a->f_small, b->author, t->muted,
                      cx + col_w / 2, cy + COVER_H + 27, 195, 1);
        }
    }

}

static void draw_notes_panel(App *a) {
    Theme *t = &a->themes[a->theme];
    int px = 428, py = 28, pw = 430, ph = 528;
    fill_round_rect(a->ren, px, py, pw, ph, 12, t->panel, 255);
    draw_outline_round(a->ren, px, py, pw, ph, 12, t->border, 255);
    draw_text(a, a->f_small_b, "NOTAS", t->accent, px + 18, py + 14, 80, 0);
    if (a->cur_book >= 0 && a->cur_book < a->nbooks) {
        char tline[300];
        snprintf(tline, sizeof tline, "· %s", a->books[a->cur_book].title);
        draw_text(a, a->f_small, tline, t->muted, px + 76, py + 14, pw - 96, 0);
    }

    char disp[8300];
    size_t dl = 0;
    memcpy(disp, a->notes, a->notes_cursor);
    dl = a->notes_cursor;
    disp[dl++] = '|';
    memcpy(disp + dl, a->notes + a->notes_cursor, a->notes_len - a->notes_cursor);
    dl += a->notes_len - a->notes_cursor;
    disp[dl] = 0;

    int maxw = pw - 36;
    int lineh = 23;
    int y0 = py + 48;
    int maxlines = (ph - 48 - 34) / lineh;
    int starts[256], lens[256];
    int nlines = 0;
    size_t i = 0;
    while (i < dl && nlines < 256) {
        size_t start = i;
        int w = 0;
        while (i < dl && disp[i] != '\n') {
            unsigned char c = (unsigned char)disp[i];
            int cl = 1;
            if ((c & 0xE0) == 0xC0) cl = 2;
            else if ((c & 0xF0) == 0xE0) cl = 3;
            else if ((c & 0xF8) == 0xF0) cl = 4;
            if (i + (size_t)cl > dl) cl = 1;
            char tmp[8];
            memcpy(tmp, disp + i, (size_t)cl);
            tmp[cl] = 0;
            int cw = 0, ch = 0;
            TTF_SizeUTF8(a->f_ui, tmp, &cw, &ch);
            if (w + cw > maxw && i > start) break;
            w += cw;
            i += (size_t)cl;
        }
        starts[nlines] = (int)start;
        lens[nlines] = (int)(i - start);
        nlines++;
        if (i < dl && disp[i] == '\n') i++;
        if (i == start && i < dl) i++;
    }
    int curline = 0;
    for (int j = 0; j < nlines; j++) {
        if ((size_t)starts[j] <= a->notes_cursor &&
            a->notes_cursor <= (size_t)(starts[j] + lens[j])) {
            curline = j;
            break;
        }
    }
    int first = 0;
    if (nlines > maxlines) {
        first = nlines - maxlines;
        if (curline < first) first = curline;
    }
    for (int j = first; j < nlines && j < first + maxlines; j++) {
        int len = lens[j];
        if (len > 580) len = 580;
        char line[600];
        memcpy(line, disp + starts[j], (size_t)len);
        line[len] = 0;
        draw_text(a, a->f_ui, line, t->fg, px + 18, y0 + (j - first) * lineh, 0, 0);
    }
    if (a->notes_len == 0 && nlines <= 1)
        draw_text(a, a->f_small, "Escribí tus notas acá…", t->muted, px + 18, y0, 0, 0);
    draw_text(a, a->f_small, "Se guarda solo · Esc vuelve al lector",
              t->muted, px + pw / 2, py + ph - 28, pw - 40, 1);
}

static void draw_reader(App *a) {
    Theme *t = &a->themes[a->theme];
    set_color(a->ren, t->bg, 255);
    SDL_RenderClear(a->ren);
    if (a->page_tex) {
        SDL_Rect dst = a->notes_active
            ? (SDL_Rect){ 16, PAGE_Y, NOTES_HALF_W, CONTENT_H }
            : (SDL_Rect){ PAGE_X, PAGE_Y, CONTENT_W, CONTENT_H };
        SDL_RenderCopy(a->ren, a->page_tex, NULL, &dst);
    } else {
        draw_text(a, a->f_ui, "Cargando página…", t->muted, WIN_W / 2, 280, 0, 1);
    }
    if (a->notes_active)
        draw_notes_panel(a);
    char nums[64];
    snprintf(nums, sizeof nums, "%d / %d", a->page + 1, a->total);
    if (a->notes_active)
        draw_text(a, a->f_small, "Notas · texto plano", t->muted, 16, 566, 420, 0);
    else if (a->cur_book >= 0 && a->cur_book < a->nbooks)
        draw_text(a, a->f_small, a->books[a->cur_book].title, t->muted, 16, 566, 620, 0);
    draw_text(a, a->f_small_b, nums, t->muted, 852, 566, 120, 2);
}

static void draw_icon_plug(SDL_Renderer *r, int x, int y, SDL_Color c) {
    fill_round_rect(r, x + 3, y + 5, 11, 7, 2, c, 255);
    fill_round_rect(r, x + 5, y + 1, 2, 5, 1, c, 255);
    fill_round_rect(r, x + 10, y + 1, 2, 5, 1, c, 255);
    fill_round_rect(r, x + 7, y + 12, 3, 4, 1, c, 255);
}

static void draw_icon_wifi(SDL_Renderer *r, int cx, int bottom, int on, SDL_Color c) {
    const double PI = 3.14159265358979;
    fill_round_rect(r, cx - 2, bottom - 4, 4, 4, 2, c, 255);
    int radii[3] = { 6, 11, 16 };
    for (int k = 0; k < 3; k++) {
        int rad = radii[k];
        int px = 0, py = 0;
        for (int a = -135; a <= -45; a += 9) {
            double rad2 = (double)a * PI / 180.0;
            int x = cx + (int)floor(cos(rad2) * rad);
            int y = (bottom - 4) + (int)floor(sin(rad2) * rad);
            if (a > -135) {
                set_color(r, c, 255);
                SDL_RenderDrawLine(r, px, py, x, y);
            }
            px = x; py = y;
        }
    }
    if (!on) {
        set_color(r, c, 255);
        SDL_RenderDrawLine(r, cx - 12, bottom - 18, cx + 12, bottom + 2);
        SDL_RenderDrawLine(r, cx - 11, bottom - 18, cx + 13, bottom + 2);
    }
}

typedef struct {
    int icon;
    const char *label;
    const char *key;
} SideKey;

enum {
    IC_NONE = 0, IC_PAGE, IC_TEXT, IC_LINE, IC_SUN, IC_THEME, IC_NOTES,
    IC_GOTO, IC_CHAPTERS, IC_POWER, IC_MOVE, IC_READ, IC_SEARCH, IC_SYNC,
    IC_WIFI, IC_CLOSE, IC_CURSOR, IC_ENTER, IC_BACKSPACE, IC_SETTINGS
};

static void ic_line(SDL_Renderer *r, int x1, int y1, int x2, int y2, SDL_Color c) {
    set_color(r, c, 255);
    SDL_RenderDrawLine(r, x1, y1, x2, y2);
}

static void ic_arrow(SDL_Renderer *r, int x1, int y1, int x2, int y2, SDL_Color c) {
    ic_line(r, x1, y1, x2, y2, c);
    double ang = atan2((double)(y2 - y1), (double)(x2 - x1));
    int h = 4;
    for (int s = -1; s <= 1; s += 2) {
        double a = ang + 3.14159265 + s * 0.65;
        ic_line(r, x2, y2, x2 + (int)floor(cos(a) * h), y2 + (int)floor(sin(a) * h), c);
    }
}

static void ic_arc(SDL_Renderer *r, int cx, int cy, int rad, int a0, int a1, SDL_Color c) {
    int px = 0, py = 0;
    for (int a = a0; a <= a1; a += 12) {
        double ar = (double)a * 3.14159265 / 180.0;
        int x = cx + (int)floor(cos(ar) * rad);
        int y = cy + (int)floor(sin(ar) * rad);
        if (a > a0) ic_line(r, px, py, x, y, c);
        px = x; py = y;
    }
}

static void ic_circle(SDL_Renderer *r, int cx, int cy, int rad, SDL_Color c) {
    ic_arc(r, cx, cy, rad, 0, 360, c);
}

static void ic_wifi_small(SDL_Renderer *r, int cx, int bottom, SDL_Color c) {
    fill_round_rect(r, cx - 1, bottom - 2, 3, 3, 1, c, 255);
    static const int radii[3] = { 3, 6, 9 };
    for (int k = 0; k < 3; k++) {
        int rad = radii[k];
        int px = 0, py = 0;
        for (int a = -135; a <= -45; a += 15) {
            double ar = (double)a * 3.14159265 / 180.0;
            int x = cx + (int)floor(cos(ar) * rad);
            int y = (bottom - 2) + (int)floor(sin(ar) * rad);
            if (a > -135) ic_line(r, px, py, x, y, c);
            px = x; py = y;
        }
    }
}

static void draw_icon_box(App *a, int icon, int x, int y) {
    Theme *t = &a->themes[a->theme];
    SDL_Color c = t->accent;
    int cx = x + 9, cy = y + 9;
    switch (icon) {
    case IC_PAGE:
        ic_line(a->ren, x + 8, y + 4, x + 3, y + 9, c);
        ic_line(a->ren, x + 3, y + 9, x + 8, y + 14, c);
        ic_line(a->ren, x + 10, y + 4, x + 15, y + 9, c);
        ic_line(a->ren, x + 15, y + 9, x + 10, y + 14, c);
        break;
    case IC_TEXT:
        ic_line(a->ren, x + 5, y + 14, x + 9, y + 4, c);
        ic_line(a->ren, x + 9, y + 4, x + 13, y + 14, c);
        ic_line(a->ren, x + 6, y + 11, x + 12, y + 11, c);
        break;
    case IC_LINE:
        ic_line(a->ren, x + 2, y + 4, x + 12, y + 4, c);
        ic_line(a->ren, x + 2, y + 9, x + 12, y + 9, c);
        ic_line(a->ren, x + 2, y + 14, x + 12, y + 14, c);
        ic_arrow(a->ren, x + 15, y + 14, x + 15, y + 4, c);
        break;
    case IC_SUN:
        ic_circle(a->ren, cx, cy, 3, c);
        for (int k = 0; k < 8; k++) {
            double ar = k * 3.14159265 / 4.0;
            int x1 = cx + (int)floor(cos(ar) * 5), y1 = cy + (int)floor(sin(ar) * 5);
            int x2 = cx + (int)floor(cos(ar) * 8), y2 = cy + (int)floor(sin(ar) * 8);
            ic_line(a->ren, x1, y1, x2, y2, c);
        }
        break;
    case IC_THEME:
        ic_circle(a->ren, cx, cy, 6, c);
        for (int dy = -5; dy <= 5; dy++) {
            int half = (int)floor(sqrt((double)(36 - dy * dy)));
            if (half > 0) ic_line(a->ren, cx - half + 1, cy + dy, cx, cy + dy, c);
        }
        break;
    case IC_NOTES:
        ic_line(a->ren, x + 5, y + 13, x + 13, y + 5, c);
        ic_line(a->ren, x + 7, y + 15, x + 15, y + 7, c);
        ic_line(a->ren, x + 5, y + 13, x + 4, y + 15, c);
        ic_line(a->ren, x + 4, y + 15, x + 7, y + 15, c);
        break;
    case IC_GOTO:
        draw_outline_round(a->ren, x + 3, y + 2, 10, 14, 2, c, 255);
        ic_line(a->ren, x + 5, y + 6, x + 10, y + 6, c);
        ic_line(a->ren, x + 5, y + 9, x + 9, y + 9, c);
        ic_arrow(a->ren, x + 10, y + 13, x + 16, y + 13, c);
        break;
    case IC_CHAPTERS:
        for (int k = 0; k < 3; k++) {
            fill_round_rect(a->ren, x + 2, y + 4 + k * 5, 3, 3, 1, c, 255);
            ic_line(a->ren, x + 7, y + 5 + k * 5, x + 16, y + 5 + k * 5, c);
        }
        break;
    case IC_POWER:
        ic_arc(a->ren, cx, cy + 1, 6, -60, 240, c);
        ic_line(a->ren, cx, y + 2, cx, y + 9, c);
        break;
    case IC_MOVE:
        ic_arrow(a->ren, cx, cy, cx, y + 2, c);
        ic_arrow(a->ren, cx, cy, cx, y + 16, c);
        ic_arrow(a->ren, cx, cy, x + 2, cy, c);
        ic_arrow(a->ren, cx, cy, x + 16, cy, c);
        break;
    case IC_READ:
        ic_line(a->ren, cx, y + 5, x + 2, y + 3, c);
        ic_line(a->ren, x + 2, y + 3, x + 2, y + 13, c);
        ic_line(a->ren, x + 2, y + 13, cx, y + 15, c);
        ic_line(a->ren, cx, y + 5, x + 16, y + 3, c);
        ic_line(a->ren, x + 16, y + 3, x + 16, y + 13, c);
        ic_line(a->ren, x + 16, y + 13, cx, y + 15, c);
        ic_line(a->ren, cx, y + 5, cx, y + 15, c);
        break;
    case IC_SEARCH:
        ic_circle(a->ren, x + 7, y + 7, 4, c);
        ic_line(a->ren, x + 10, y + 10, x + 15, y + 15, c);
        ic_line(a->ren, x + 11, y + 10, x + 16, y + 15, c);
        break;
    case IC_SYNC:
        ic_arc(a->ren, cx, cy, 5, -160, -20, c);
        ic_arc(a->ren, cx, cy, 5, 20, 160, c);
        ic_arrow(a->ren, cx + 5, cy - 2, cx + 3, cy - 6, c);
        ic_arrow(a->ren, cx - 5, cy + 2, cx - 3, cy + 6, c);
        break;
    case IC_WIFI:
        ic_wifi_small(a->ren, cx, cy + 6, c);
        break;
    case IC_CLOSE:
        ic_line(a->ren, x + 4, y + 4, x + 14, y + 14, c);
        ic_line(a->ren, x + 14, y + 4, x + 4, y + 14, c);
        break;
    case IC_CURSOR:
        ic_line(a->ren, x + 6, y + 4, x + 2, y + 9, c);
        ic_line(a->ren, x + 2, y + 9, x + 6, y + 14, c);
        ic_line(a->ren, x + 12, y + 4, x + 16, y + 9, c);
        ic_line(a->ren, x + 16, y + 9, x + 12, y + 14, c);
        break;
    case IC_ENTER:
        ic_line(a->ren, x + 14, y + 4, x + 14, y + 11, c);
        ic_line(a->ren, x + 14, y + 11, x + 4, y + 11, c);
        ic_line(a->ren, x + 4, y + 11, x + 8, y + 7, c);
        ic_line(a->ren, x + 4, y + 11, x + 8, y + 15, c);
        break;
    case IC_SETTINGS:
        ic_circle(a->ren, cx, cy, 4, c);
        ic_circle(a->ren, cx, cy, 1, c);
        for (int k = 0; k < 8; k++) {
            double ar = k * 3.14159265 / 4.0;
            int x1 = cx + (int)floor(cos(ar) * 5), y1 = cy + (int)floor(sin(ar) * 5);
            int x2 = cx + (int)floor(cos(ar) * 8), y2 = cy + (int)floor(sin(ar) * 8);
            ic_line(a->ren, x1, y1, x2, y2, c);
        }
        break;
    case IC_BACKSPACE:
        ic_line(a->ren, x + 6, y + 3, x + 15, y + 3, c);
        ic_line(a->ren, x + 15, y + 3, x + 15, y + 15, c);
        ic_line(a->ren, x + 15, y + 15, x + 6, y + 15, c);
        ic_line(a->ren, x + 6, y + 15, x + 2, y + 9, c);
        ic_line(a->ren, x + 2, y + 9, x + 6, y + 3, c);
        ic_line(a->ren, x + 7, y + 7, x + 11, y + 11, c);
        ic_line(a->ren, x + 11, y + 7, x + 7, y + 11, c);
        break;
    default: break;
    }
}

static void draw_shortcut_row(App *a, int x, int y, int w, int icon, const char *key, const char *label) {
    Theme *t = &a->themes[a->theme];
    draw_icon_box(a, icon, x + 10, y);
    draw_text(a, a->f_tiny, label, t->fg, x + 33, y + 3, w - 72, 0);
    draw_text(a, a->f_tiny, key, t->muted, x + w - 12, y + 3, 28, 2);
}

static void draw_sidebar(App *a) {
    Theme *t = &a->themes[a->theme];
    int x = SIDEBAR_X, y = 12, w = SIDEBAR_W, h = 576;
    int cx = x + w / 2;
    fill_round_rect(a->ren, x, y, w, h, 14, t->panel, 255);
    draw_outline_round(a->ren, x, y, w, h, 14, t->border, 255);

    /* Batería */
    char pct[16];
    if (a->battery_present) snprintf(pct, sizeof pct, "%d%%", a->battery_pct);
    else snprintf(pct, sizeof pct, "--%%");
    draw_text(a, a->f_h2, pct, t->fg, cx, 34, 0, 1);

    int bw = 64, bh = 16;
    int bx = cx - bw / 2, by = 72;
    draw_outline_round(a->ren, bx, by, bw, bh, 3, t->muted, 255);
    fill_round_rect(a->ren, bx + bw + 1, by + bh / 4, 4, bh / 2, 1, t->muted, 255);
    if (a->battery_present && a->battery_pct > 0) {
        int fw = (bw - 4) * a->battery_pct / 100;
        if (fw < 1) fw = 1;
        if (fw > bw - 4) fw = bw - 4;
        fill_round_rect(a->ren, bx + 2, by + 2, fw, bh - 4, 1,
                        a->battery_charging ? t->accent : t->fg, 255);
    }

    const char *plugtxt = a->ac_state ? "Enchufada" : "Batería";
    if (a->ac_state) {
        int tw = text_width(a->f_tiny, plugtxt);
        int total = 17 + 5 + tw;
        int sx = cx - total / 2;
        draw_icon_plug(a->ren, sx, 98, t->accent);
        draw_text(a, a->f_tiny, plugtxt, t->accent, sx + 22, 100, 0, 0);
    } else {
        draw_text(a, a->f_tiny, plugtxt, t->muted, cx, 100, 0, 1);
    }

    fill_round_rect(a->ren, x + 14, 124, w - 28, 1, 0, t->border, 255);

    /* WiFi */
    draw_icon_wifi(a->ren, cx, 150, a->wifi_up, a->wifi_up ? t->accent : t->muted);
    draw_text(a, a->f_tiny, a->wifi_up ? "WiFi activo" : "WiFi apagado",
              a->wifi_up ? t->accent : t->muted, cx, 158, 0, 1);
    if (a->net_ip[0])
        draw_text(a, a->f_tiny, a->net_ip, t->fg, cx, 173, 0, 1);

    fill_round_rect(a->ren, x + 14, 194, w - 28, 1, 0, t->border, 255);
    draw_text(a, a->f_tiny, "ATAJOS", t->muted, cx, 204, 0, 1);

    static const SideKey lib_keys[] = {
        { IC_MOVE, "Mover", "←→" }, { IC_READ, "Leer", "Enter" },
        { IC_SEARCH, "Buscar", "/" }, { IC_SYNC, "Sync", "S" },
        { IC_WIFI, "WiFi", "W" }, { IC_THEME, "Tema", "T" },
        { IC_SUN, "Brillo", "[ ]" }, { IC_SETTINGS, "Ajustes", "A" },
        { IC_POWER, "Apagar", "Q" }
    };
    static const SideKey reader_keys[] = {
        { IC_PAGE, "Página", "←→" }, { IC_TEXT, "Texto", "- +" },
        { IC_LINE, "Interlineado", "L" }, { IC_SUN, "Brillo", "[ ]" },
        { IC_THEME, "Tema", "T" }, { IC_NOTES, "Notas", "N" },
        { IC_GOTO, "Ir a pág.", "G" }, { IC_CHAPTERS, "Capítulos", "C" },
        { IC_POWER, "Apagar", "Q" }
    };
    static const SideKey notes_keys[] = {
        { IC_CLOSE, "Cerrar", "Esc" }, { IC_CURSOR, "Cursor", "←→" },
        { IC_ENTER, "Línea", "Enter" }, { IC_BACKSPACE, "Borrar", "Bksp" },
        { IC_SUN, "Brillo", "[ ]" }
    };
    const SideKey *keys;
    int nkeys;
    if (a->mode == MODE_LIBRARY) {
        keys = lib_keys; nkeys = (int)(sizeof(lib_keys) / sizeof(lib_keys[0]));
    } else if (a->notes_active) {
        keys = notes_keys; nkeys = (int)(sizeof(notes_keys) / sizeof(notes_keys[0]));
    } else {
        keys = reader_keys; nkeys = (int)(sizeof(reader_keys) / sizeof(reader_keys[0]));
    }
    int ry = 226;
    for (int i = 0; i < nkeys; i++) {
        draw_shortcut_row(a, x, ry + i * 27, w, keys[i].icon, keys[i].key, keys[i].label);
    }
}

static void draw_current(App *a) {
    if (a->mode == MODE_READER) draw_reader(a);
    else draw_library(a);
    draw_sidebar(a);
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
            } else if (k == SDLK_s) {
                a->modal = MODAL_NONE;
                suspend_now(a, "Suspensión manual");
            } else if (k == SDLK_ESCAPE || k == SDLK_n) {
                a->modal = MODAL_NONE;
                request_frame(a);
            }
        } else if (a->modal == MODAL_NOTICE) {
            if (is_enter(k) || k == SDLK_ESCAPE || k == SDLK_SPACE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            }
        } else if (a->modal == MODAL_WIFI_LIST) {
            if (k == SDLK_UP) {
                if (a->wifi_sel > 0) a->wifi_sel--;
                request_frame(a);
            } else if (k == SDLK_DOWN) {
                int maxsel = a->nwifi_scan - 1 + ((a->wifi_was_active && a->wifi_up) ? 1 : 0);
                if (a->wifi_sel < maxsel) a->wifi_sel++;
                request_frame(a);
            } else if (is_enter(k)) {
                int extra = (a->wifi_was_active && a->wifi_up) ? 1 : 0;
                if (extra && a->wifi_sel == a->nwifi_scan) {
                    char oc[256];
                    snprintf(oc, sizeof oc, "%s off >/dev/null 2>&1", WIFI_BIN);
                    if (system(oc) != -1) { /* apagar WiFi a pedido */ }
                    a->modal = MODAL_NONE;
                    a->wifi_was_active = 0;
                    update_power_state(a, 1);
                    show_osd(a, "WiFi apagado");
                    request_frame(a);
                } else if (a->nwifi_scan > 0) {
                    snprintf(a->wifi_pending_ssid, sizeof a->wifi_pending_ssid,
                             "%s", a->wifi_scan[a->wifi_sel]);
                    a->wifi_pass[0] = 0;
                    int idx = wifi_saved_index(a, a->wifi_pending_ssid);
                    if (idx >= 0)
                        snprintf(a->wifi_pass, sizeof a->wifi_pass, "%s", a->saved_wifi[idx].psk);
                    a->modal = MODAL_WIFI_PASS;
                    request_frame(a);
                }
            } else if (k == SDLK_ESCAPE) {
                wifi_modal_close(a, 0);
            }
        } else if (a->modal == MODAL_SYNC_URL) {
            if (k == SDLK_ESCAPE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            } else if (k == SDLK_BACKSPACE) {
                utf8_pop(a->sync_url_edit);
                request_frame(a);
            } else if (is_enter(k)) {
                save_settings_url(a);
            }
        } else if (a->modal == MODAL_WIFI_PASS) {
            if (k == SDLK_ESCAPE) {
                wifi_modal_close(a, 0);
            } else if (k == SDLK_BACKSPACE) {
                utf8_pop(a->wifi_pass);
                request_frame(a);
            } else if (is_enter(k)) {
                wifi_save_net(a, a->wifi_pending_ssid, a->wifi_pass);
                logmsg("wifi guardada: %s", a->wifi_pending_ssid);
                a->modal = MODAL_NONE;
                wifi_connect_saved(a);
            }
        } else if (a->modal == MODAL_GOTO_PAGE) {
            if (k == SDLK_ESCAPE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            } else if (k == SDLK_BACKSPACE) {
                utf8_pop(a->goto_buf);
                request_frame(a);
            } else if (is_enter(k)) {
                goto_page_confirm(a);
            }
        } else if (a->modal == MODAL_SYNC_URL) {
            if (k == SDLK_ESCAPE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            } else if (k == SDLK_BACKSPACE) {
                utf8_pop(a->sync_url_edit);
                request_frame(a);
            } else if (is_enter(k)) {
                save_settings_url(a);
            }
        } else if (a->modal == MODAL_CHAPTERS) {
            if (k == SDLK_ESCAPE) {
                a->modal = MODAL_NONE;
                request_frame(a);
            } else if (k == SDLK_UP) {
                if (a->outline_sel > 0) a->outline_sel--;
                request_frame(a);
            } else if (k == SDLK_DOWN) {
                if (a->outline_sel < a->noutline - 1) a->outline_sel++;
                request_frame(a);
            } else if (k == SDLK_PAGEUP) {
                a->outline_sel -= 8;
                if (a->outline_sel < 0) a->outline_sel = 0;
                request_frame(a);
            } else if (k == SDLK_PAGEDOWN) {
                a->outline_sel += 8;
                if (a->outline_sel >= a->noutline) a->outline_sel = a->noutline - 1;
                request_frame(a);
            } else if (is_enter(k)) {
                if (a->noutline > 0) {
                    int pg = a->outline[a->outline_sel].page;
                    a->modal = MODAL_NONE;
                    reader_goto(a, pg);
                    request_frame(a);
                }
            }
        }
        return;
    }

    if (a->mode == MODE_READER && a->notes_active) {
        if (k == SDLK_ESCAPE || k == SDLK_n) toggle_notes(a);
        else if (k == SDLK_BACKSPACE) notes_backspace(a);
        else if (is_enter(k)) notes_insert(a, "\n", 1);
        else if (k == SDLK_LEFT) notes_move_cursor(a, -1);
        else if (k == SDLK_RIGHT) notes_move_cursor(a, 1);
        else if (k == SDLK_LEFTBRACKET) adjust_brightness(a, -10);
        else if (k == SDLK_RIGHTBRACKET) adjust_brightness(a, 10);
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
        else if (k == SDLK_w) wifi_scan_and_show(a);
        else if (k == SDLK_a) open_settings(a);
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
    else if (k == SDLK_n)
        toggle_notes(a);
    else if (k == SDLK_g)
        open_goto_page(a);
    else if (k == SDLK_c)
        open_chapter_list(a);
    else if (k == SDLK_l)
        cycle_line_height(a);
    else if (k == SDLK_MINUS)
        adjust_font_size(a, -1);
    else if (k == SDLK_EQUALS || k == SDLK_PLUS)
        adjust_font_size(a, 1);
    else if (k == SDLK_t)
        toggle_theme(a);
    else if (k == SDLK_q)
        modal_confirm_power(a);
    else if (k == SDLK_LEFTBRACKET)
        adjust_brightness(a, -10);
    else if (k == SDLK_RIGHTBRACKET)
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
        if (a->modal == MODAL_GOTO_PAGE) {
            for (const char *p = ev->text.text; *p; p++) {
                if (*p >= '0' && *p <= '9' && strlen(a->goto_buf) < 6) {
                    size_t n = strlen(a->goto_buf);
                    a->goto_buf[n] = *p;
                    a->goto_buf[n + 1] = 0;
                }
            }
            request_frame(a);
        } else if (a->modal == MODAL_SYNC_URL) {
            size_t used = strlen(a->sync_url_edit);
            size_t add = strlen(ev->text.text);
            if (used + add < sizeof(a->sync_url_edit) - 1) {
                memcpy(a->sync_url_edit + used, ev->text.text, add);
                a->sync_url_edit[used + add] = 0;
                request_frame(a);
            }
        } else if (a->modal == MODAL_NONE && a->mode == MODE_READER && a->notes_active) {
            notes_insert(a, ev->text.text, strlen(ev->text.text));
        } else if (a->modal == MODAL_NONE && a->mode == MODE_LIBRARY && a->search_active) {
            size_t used = strlen(a->query);
            size_t add = strlen(ev->text.text);
            if (used + add < sizeof(a->query) - 1) {
                memcpy(a->query + used, ev->text.text, add);
                a->query[used + add] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            }
        } else if (a->modal == MODAL_WIFI_PASS) {
            size_t used = strlen(a->wifi_pass);
            size_t add = strlen(ev->text.text);
            if (used + add < sizeof(a->wifi_pass) - 1) {
                memcpy(a->wifi_pass + used, ev->text.text, add);
                a->wifi_pass[used + add] = 0;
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
    if (a->snapshot) {
        a->win = SDL_CreateWindow("notbook-preview", 0, 0, WIN_W, WIN_H, SDL_WINDOW_HIDDEN);
        if (!a->win) {
            logmsg("SDL_CreateWindow: %s", SDL_GetError());
            return -1;
        }
        a->ren = SDL_CreateRenderer(a->win, -1, SDL_RENDERER_SOFTWARE);
        if (!a->ren) a->ren = SDL_CreateRenderer(a->win, -1, 0);
    } else {
        a->win = SDL_CreateWindow("notbook", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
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
    }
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
    a->f_small = open_font(FONT_HINT_R, 12, 0);
    if (!a->f_small) a->f_small = open_font(FONT_UI, 12, 0);
    a->f_small_b = open_font(FONT_HINT_B, 12, 1);
    if (!a->f_small_b) a->f_small_b = open_font(FONT_UI, 12, 1);
    a->f_tiny = open_font(FONT_HINT_R, 11, 0);
    if (!a->f_tiny) a->f_tiny = open_font(FONT_UI, 11, 0);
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

static int save_frame_bmp(App *a, const char *path) {
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, WIN_W, WIN_H, 24, SDL_PIXELFORMAT_RGB24);
    if (!surf) { logmsg("snapshot: no pude crear surface: %s", SDL_GetError()); return -1; }
    int rc = SDL_RenderReadPixels(a->ren, NULL, SDL_PIXELFORMAT_RGB24, surf->pixels, surf->pitch);
    if (rc != 0) {
        logmsg("snapshot: RenderReadPixels: %s", SDL_GetError());
        SDL_FreeSurface(surf);
        return -1;
    }
    rc = SDL_SaveBMP(surf, path);
    if (rc != 0) logmsg("snapshot: SaveBMP %s: %s", path, SDL_GetError());
    SDL_FreeSurface(surf);
    return rc == 0 ? 0 : -1;
}

static int do_snapshot(App *a, const char *state, int theme, int page, int book, const char *path) {
    if (theme >= 0 && theme < 4) a->theme = theme;
    /* Estado de energía simulado para el preview si no hay sysfs */
    if (!a->battery_present) {
        a->battery_present = 1;
        a->battery_pct = 73;
        a->battery_charging = 0;
        a->ac_state = 0;
    }
    a->wifi_up = 0;
    if (!strcmp(state, "wifi")) {
        static const char *nets[] = { "Casa", "Vecino_2.4G", "Movistar_5G", "Laburo", "Cafe Centro" };
        for (int i = 0; i < 5; i++)
            snprintf(a->wifi_scan[i], sizeof a->wifi_scan[0], "%s", nets[i]);
        a->nwifi_scan = 5;
        a->wifi_sel = 0;
        a->nsaved_wifi = 1;
        snprintf(a->saved_wifi[0].ssid, sizeof a->saved_wifi[0].ssid, "Casa");
        a->saved_wifi[0].psk[0] = 0;
        a->wifi_up = 1;
        a->wifi_was_active = 1;
        a->modal = MODAL_WIFI_LIST;
    } else if (!strcmp(state, "library")) {
        if (a->nfiltered > 0) a->sel = 0;
    } else if (a->nbooks > 0) {
        if (book < 0 || book >= a->nbooks) book = 0;
        open_book(a, book);
        if (page > 1 && a->doc) {
            if (page > a->total) page = a->total;
            a->page = page - 1;
            render_reader_page(a);
        }
        if (!strcmp(state, "notes")) {
            toggle_notes(a);
            if (a->notes_len == 0) {
                const char *sample =
                    "Ideas para el capítulo\n\n"
                    "- La lectura necesita silencio.\n"
                    "- Probar texto 18 e interlineado 1.75.\n"
                    "- Comparar con la versión en papel.";
                snprintf(a->notes, sizeof a->notes, "%s", sample);
                a->notes_len = strlen(a->notes);
                a->notes_cursor = a->notes_len;
            }
        } else if (!strcmp(state, "chapters")) {
            open_chapter_list(a);
        } else if (!strcmp(state, "goto")) {
            open_goto_page(a);
            snprintf(a->goto_buf, sizeof a->goto_buf, "42");
        } else if (!strcmp(state, "power")) {
            modal_confirm_power(a);
        } else if (!strcmp(state, "settings")) {
            open_settings(a);
        }
    }
    a->need_redraw = 1;
    draw_current(a);
    SDL_RenderPresent(a->ren);
    int rc = save_frame_bmp(a, path);
    logmsg("snapshot %s state=%s theme=%d: %s", path, state, a->theme, rc == 0 ? "ok" : "error");
    return rc;
}

int main(int argc, char **argv) {
    const char *shot_path = NULL;
    const char *shot_state = "library";
    int shot_theme = -1, shot_page = 0, shot_book = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot_path = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) shot_state = argv[++i];
        else if (!strcmp(argv[i], "--theme") && i + 1 < argc) shot_theme = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--page") && i + 1 < argc) shot_page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--book") && i + 1 < argc) shot_book = atoi(argv[++i]);
    }
    App app;
    memset(&app, 0, sizeof app);
    app.cur_book = -1;
    app.snapshot = shot_path != NULL;
    app.ac_state = -1;
    app.last_flush_ms = SDL_GetTicks();
    app.next_power_ms = app.last_flush_ms;

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    ensure_dirs();
    init_themes(&app);
    load_settings(&app);
    load_saved_wifi(&app);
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
    if (app.snapshot) {
        app.brightness = brightness_get();
    } else {
        app.brightness = brightness_set(brightness_get());
        update_power_state(&app, 1);
    }

    rescan_library(&app, app.last_id);
    logmsg("biblioteca: %d libros", app.nbooks);

    if (app.snapshot) {
        int rc = do_snapshot(&app, shot_state, shot_theme, shot_page, shot_book, shot_path);
        close_reader_doc(&app);
        free_books(&app);
        free(app.filtered);
        if (app.mctx) fz_drop_context(app.mctx);
        text_cache_clear();
        if (app.ren) SDL_DestroyRenderer(app.ren);
        if (app.win) SDL_DestroyWindow(app.win);
        TTF_Quit();
        SDL_Quit();
        return rc == 0 ? 0 : 1;
    }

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
    {
        struct stat ust;
        if (stat(IMPORT_STAMP, &ust) == 0) app.usb_stamp = ust.st_mtime;
        if (stat(BOOKS_DIR, &ust) == 0) app.books_stamp = ust.st_mtime;
    }
    request_frame(&app);
    int first_frame = 1;
    /* Primer arranque tras instalar, o instalación sin libros: levantar WiFi.
       Si hay redes guardadas intenta conectar/sincronizar sola; si no, abre
       el selector de redes. */
    int first_boot = (access(RUN_DIR "/.firstboot", F_OK) == 0);
    if (first_boot) {
        unlink(RUN_DIR "/.firstboot");
        unlink("/data/state/.firstboot");
    }
    if (first_boot || app.nbooks == 0) {
        if (app.nsaved_wifi > 0) trigger_sync(&app);
        else wifi_scan_and_show(&app);
    }

    while (!g_quit) {
        Uint32 now = SDL_GetTicks();
        struct stat ust;
        if (stat(IMPORT_STAMP, &ust) == 0 && ust.st_mtime != app.usb_stamp) {
            app.usb_stamp = ust.st_mtime;
            app.usb_pending = 1;
        }
        if (stat(BOOKS_DIR, &ust) == 0 && ust.st_mtime != app.books_stamp) {
            app.books_stamp = ust.st_mtime;
            app.usb_pending = 1;
        }
        if (app.usb_pending && app.modal == MODAL_NONE && app.mode == MODE_LIBRARY) {
            char keep_id[65] = "";
            if (app.nfiltered > 0 && app.sel >= 0 && app.sel < app.nfiltered)
                snprintf(keep_id, sizeof keep_id, "%s", app.books[app.filtered[app.sel]].id);
            rescan_library(&app, keep_id[0] ? keep_id : app.last_id);
            if (stat(BOOKS_DIR, &ust) == 0) app.books_stamp = ust.st_mtime;
            app.usb_pending = 0;
            show_osd(&app, "Biblioteca actualizada: %d libros", app.nbooks);
            request_frame(&app);
        }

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
        /* Mientras esperamos la próxima tecla, dejamos pre-renderizada la
           página siguiente (la pantalla ya está presentada). */
        if (app.modal == MODAL_NONE && app.mode == MODE_READER && app.doc &&
            !app.notes_active && !app.next_tex)
            prefetch_next_page(&app);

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
    if (app.notes_active) notes_save(&app);
    if (app.mode == MODE_READER && app.doc) save_progress(&app);
    flush_now(&app);
    close_reader_doc(&app);
    free_books(&app);
    free(app.filtered);
    if (app.mctx) fz_drop_context(app.mctx);
    text_cache_clear();
    if (app.ren) SDL_DestroyRenderer(app.ren);
    if (app.win) SDL_DestroyWindow(app.win);
    TTF_Quit();
    SDL_Quit();
    return 0;
}
