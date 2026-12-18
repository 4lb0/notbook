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
#include <fcntl.h>
#include <glob.h>
#include <ifaddrs.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#if defined(__i386__) || defined(__x86_64__)
#include <sys/io.h>
#define NB_HAS_IOPORT 1
#else
#define NB_HAS_IOPORT 0
#endif
#include <netinet/in.h>
#include <arpa/inet.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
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
#include "bookmeta.h"
#include "pdfjpx.h"

#define WIN_W 1024
#define WIN_H 600
#define NOTBOOK_VERSION "0.4"
#ifndef NOTBOOK_BUILD_ID
#define NOTBOOK_BUILD_ID "dev"
#endif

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
#define COVERS_SHARE_DIR "/usr/share/notbook/covers"
#define COVERS_DATA_DIR "/data/state/covers"
#define CACHE_DIR RUN_DIR "/cache"
#define CACHE_SHARE_DIR "/usr/share/notbook/cache"
#define CACHE_DATA_DIR "/data/state/cache"
#define DIRTY_DIR RUN_DIR "/.dirty"
#define LAYOUT_VERSION 1
#define WARM_MAX_BYTES (64LL * 1024 * 1024)
#define INDEX_FILE RUN_DIR "/index.tsv"
#define SETTINGS_FILE RUN_DIR "/settings.json"
#define LAST_FILE RUN_DIR "/last"
#define BRIGHTNESS_FILE RUN_DIR "/brightness"
#define WIFI_FILE RUN_DIR "/wifi.tsv"
#define WIFI_CURRENT RUN_DIR "/wifi-current"
#define WIFI_OFF_MARK RUN_DIR "/wifi_off"
#define FLUSH_BIN "/usr/local/bin/notbook-flush"
#define SYNC_BIN "/usr/local/bin/notbook-sync"
#define DISK_BIN "/usr/local/bin/notbook-disk"
#define WIFI_BIN "/usr/local/bin/notbook-wifi"
#define IMPORT_BIN "/usr/local/bin/notbook-import-usb"
#define TIMESYNC_BIN "/usr/local/bin/notbook-timesync"
#define NOTBOOK_TZ "ART3" /* Argentina UTC-3 (POSIX invierte el signo) */
#define IMPORT_STAMP RUN_DIR "/usb-imported"
#define SYNC_URL_FILE RUN_DIR "/sync_url"
#define DEFAULT_SYNC_URL "rsync://10.0.2.2:8730/ebooks/"

#define MAX_SAVED_WIFI 16
#define MAX_SCAN_WIFI 8


#define FLUSH_INTERVAL_MS 120000
#define BATTERY_POLL_MS 30000
#define DIM_IDLE_MS 60000
#define BLANK_IDLE_MS 300000
#define LIBRARY_SUSPEND_IDLE_MS 300000
#define DIM_PERCENT 35
#define LOW_BATTERY_PCT 10
#define OSD_MS 1600
#define ADJUST_DEBOUNCE_MS 300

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
    char src[1024]; /* ruta real de lectura (SquashFS para libros incluidos) */
    char title[512];
    char author[512];
    char sortkey[512];
    char folded[1024];
    long long bookmark;
    int page;
    int total;
    int has_progress;
    long long read_at;
    int is_pdf; /* documento de layout fijo (no CSS/layout/acelerador de EPUB) */
    int is_new; /* detectado en caliente (sync/USB) en esta sesión */
    long long fsize, fmtime;
    int layout_fs, layout_lh, layout_ver;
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

typedef struct {
    fz_document *doc;
    char id[65];
    int font_size, line_height, theme;
    unsigned stamp;
    int noutline;
    int outline_loaded;
    OutlineItem outline[MAX_OUTLINE];
} DocCacheEnt;

/* Prefetch en segundo plano de la página vecina de un PDF. Un proceso
   auxiliar persistente (fork+exec del mismo binario, modo --pdf-prefetch)
   mantiene su propio documento/contexto MuPDF caliente y recibe páginas por
   pipe; escribe el pixmap BGRA en memoria compartida (memfd). El hilo de UI
   sólo sube el resultado a una textura SDL. Si hay que cancelar un render en
   curso se mata al auxiliar con SIGKILL (cancela al instante incluso un
   JPXDecode lento) y se respawnea en el próximo pedido; si está ocioso se
   conserva para reutilizar su contexto entre páginas. */
typedef struct {
    unsigned magic;
    int ok;
    int done;
    int kind;            /* 1 = página, 2 = outline */
    int w, h, stride;
    int page;
    int zoom;
    int len;             /* bytes de outline */
} PdfShmHeader;
#define PDF_SHM_MAGIC 0x4e425044u
#define PDF_SHM_DATA_OFF 64
#define PDF_MAX_ZOOM 200
#define PDF_MAX_W (CONTENT_W * 2)
#define PDF_MAX_H (CONTENT_H * 2)
#define PDF_MAX_PIXELS ((size_t)PDF_MAX_W * (size_t)PDF_MAX_H)
#define PDF_SHM_OUTLINE_MAX ((size_t)MAX_OUTLINE * 260 + 32)
#define PDF_SHM_OUTLINE_OFF (PDF_SHM_DATA_OFF + PDF_MAX_PIXELS * 4)
#define PDF_SHM_TOTAL (PDF_SHM_OUTLINE_OFF + PDF_SHM_OUTLINE_MAX)

typedef struct {
    pid_t pid;           /* proceso auxiliar; <=0 si no hay */
    int to_child_w;      /* pipe de comandos (padre -> auxiliar) */
    int from_child_r;    /* pipe de resultados (auxiliar -> padre) */
    void *shm;
    size_t shm_size;
    char path[1024];     /* PDF del auxiliar actual */
    int job_active;      /* hay un pedido sin resultado */
    int job_kind;        /* 1 = página, 2 = outline */
    int job_page;
    int job_zoom;
    int job_explicit;    /* pedido explícito de navegación/zoom */
    int failed_page;
    char failed_path[1024];
    int child_reaped;    /* reap_children() cosechó al auxiliar */
    int child_status;
} PdfWorker;

enum { MODE_LIBRARY = 0, MODE_READER = 1 };
enum { MODAL_NONE = 0, MODAL_SYNC, MODAL_NOTICE, MODAL_CONFIRM_POWER,
       MODAL_WIFI_LIST, MODAL_WIFI_PASS, MODAL_WIFI_SAVED, MODAL_GOTO_PAGE,
       MODAL_CHAPTERS, MODAL_SYNC_URL };
enum { ADJUST_NONE = 0, ADJUST_FONT_SIZE, ADJUST_LINE_HEIGHT };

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
    int suppress_search_key;
    int sel;

    int mode;
    int cur_book;
    fz_document *doc;
    int doc_is_pdf; /* el documento abierto es PDF (render fijo, sin reflow) */
    int doc_fs, doc_lh; /* layout real del documento abierto */
    int page, total;
    SDL_Texture *page_tex;
    int page_tex_w, page_tex_h;
    int page_tex_zoom; /* zoom al que fue rasterizada page_tex (PDF) */
    /* PDF: zoom de página (porcentaje; 100 = encajar en el área) y scroll
       vertical dentro de la textura ampliada. */
    int pdf_zoom;
    int pdf_scroll_y;
    /* Pedido PDF asíncrono en curso (navegación explícita o zoom):
       pending_page == -1 si no hay nada pendiente. Mientras está activo se
       sigue mostrando la página/raster anterior y la UI responde. */
    int pending_page;
    int pending_zoom;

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
    pid_t flush_pid;
    Uint32 last_flush_ms;
    Uint32 next_power_ms;
    int need_redraw;
    int first_present_pending; /* primer present KMSDRM: doble frame */
    int screen_state; /* 0 normal, 1 atenuada, 2 apagada */
    Uint32 last_input_ms;
    Uint32 suppress_text_until; /* tecla que despertó pantalla no debe escribir */

    /* Estado de energía / WiFi para la barra derecha */
    int battery_present;
    int battery_pct;
    int battery_charging;
    int wifi_up;
    int wifi_hard_blocked;
    int wifi_searching;
    int wifi_physical_off;
    int wifi_button_pending;

    /* Tipografía del lector (v2: tamaño e interlineado ajustables) */
    int font_size;
    int line_height;
    /* Ajuste diferido con debounce: los valores reales recién se actualizan
       al vencer el plazo; hasta entonces se muestra el valor pendiente. */
    int adjust_pending;
    int adjust_last_kind;
    int pending_font_size;
    int pending_line_height;
    Uint32 adjust_deadline_ms;

    /* Ir a página (G) y lista de capítulos (C) */
    char goto_buf[16];
    OutlineItem outline[MAX_OUTLINE];
    int noutline;
    int outline_sel;
    int outline_pending; /* PDF: cargar outline tras el primer frame en reposo */
    int outline_loaded;  /* el outline actual ya se intentó/cargó (aunque vacío) */
    Uint32 outline_at;

    /* Pre-render de páginas vecinas para cambios de página instantáneos */
    SDL_Texture *next_tex;
    int next_tex_w, next_tex_h, next_page, next_tex_zoom;
    SDL_Texture *prev_tex;
    int prev_tex_w, prev_tex_h, prev_page, prev_tex_zoom;
    SDL_Texture *spare_tex;
    int spare_tex_w, spare_tex_h;
    /* Caché acotada de texturas de zoom de la página actual (un slot por
       nivel 100/125/150/200): volver a un zoom ya rasterizado es instantáneo. */
    SDL_Texture *zoom_tex[4];
    int zoom_tex_w[4], zoom_tex_h[4], zoom_tex_zoom[4];
    fz_pixmap *page_pix; /* pixmap reutilizable (mismo tamaño que la página) */
    int page_dir;        /* última dirección de avance: +1 adelante, -1 atrás */
    int prefetch_waiting;
    Uint32 prefetch_at;

    /* Caché de la barra lateral (se redibuja sólo cuando cambia su estado) */
    SDL_Texture *sidebar_tex;
    int sidebar_w, sidebar_h;
    int sidebar_valid;
    int sb_mode, sb_theme, sb_pdf, sb_present, sb_pct, sb_charging, sb_ac, sb_wifi;
    char sb_ip[32];
    int sb_clock_on;
    char sb_clock_date[16], sb_clock_time[16];

    /* Reloj local opcional en la barra lateral (tecla F) */
    int clock_show;
    char clock_date[16], clock_time[16];

    /* Caché en memoria de documentos abiertos recientemente (cambio de libro) */
    DocCacheEnt doc_cache[2];
    unsigned doc_cache_clock;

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

    /* Capítulo actual según el outline del EPUB */
    char chapter[200];

    /* Calentado de page cache del EPUB diferido al primer frame */
    int warm_pending;
    char warm_path[1024];
    int sidebar_disabled;

    PdfWorker pdf_worker;
    PdfJpxCache jpx_cache;

    WifiNet saved_wifi[MAX_SAVED_WIFI];
    int nsaved_wifi;
    char wifi_scan[MAX_SCAN_WIFI][65];
    int nwifi_scan;
    int wifi_sel;
    int wifi_saved_sel;
    char wifi_pending_ssid[65];
    char wifi_pass[65];
    char wifi_ssid[65];
    int wifi_was_active;
} App;

static volatile sig_atomic_t g_quit = 0;
static const char *book_src_path(const Book *b);
static void pdf_worker_cancel(App *a, int drop_doc);
static void pdf_worker_poll(App *a);
static void pdf_worker_shutdown(App *a);
static int pdf_prefetch_child(const char *path, int shm_fd, int cmd_fd, int wake_fd);
static void update_chapter(App *a);
static void save_outline_cache(App *a, const char *id);
static void load_outline(App *a);
static void show_notice(App *a, const char *title, const char *body);
static int pdf_async_available(App *a);
static void recycle_tex(App *a, SDL_Texture *tex, int w, int h);
static int g_pdf_wake_fd = -1;

/* SDL2 KMSDRM no implementa WaitEventTimeout bloqueante: cae en un polling de
   1 ms (miles de wakeups/s y ~5-15% CPU ocioso). Esperamos con poll() sobre
   los dispositivos de teclado y dejamos que SDL_PollEvent procese los eventos. */
#define MAX_INPUT_FDS 16
static int g_input_fds[MAX_INPUT_FDS];
static int g_ninput_fds = 0;
static int g_rfkill_fd = -1;
static int g_rfkill_changed = 0;
static int g_uevent_fd = -1;
static int g_power_changed = 0;
static int g_books_fd = -1;   /* inotify /data/books */
static int g_run_fd = -1;     /* inotify /run/notbook (usb-imported) */
static int g_books_changed = 0;
static int g_import_changed = 0;
static int g_net_fd = -1;     /* rtnetlink: enlaces/IP */
static int g_net_changed = 0;
static volatile sig_atomic_t g_wake_signal = 0;

static int evbit_set(const unsigned long *bits, int code) {
    return (bits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL;
}

static void open_input_fds(void) {
    g_ninput_fds = 0;
    for (int n = 0; n < 32 && g_ninput_fds < MAX_INPUT_FDS; n++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/input/event%d", n);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long evbits[(EV_MAX / (8 * sizeof(long))) + 1];
        unsigned long keybits[(KEY_MAX / (8 * sizeof(long))) + 1];
        memset(evbits, 0, sizeof evbits);
        memset(keybits, 0, sizeof keybits);
        if (ioctl(fd, EVIOCGBIT(0, sizeof evbits), evbits) < 0 ||
            !evbit_set(evbits, EV_KEY) ||
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits), keybits) < 0 ||
            (!evbit_set(keybits, KEY_A) && !evbit_set(keybits, KEY_ENTER))) {
            close(fd);
            continue;
        }
        g_input_fds[g_ninput_fds++] = fd;
    }
    /* /dev/rfkill avisa por poll() los cambios de radio (botón físico o
       software), sin agregar sondeo periódico al equipo en reposo. */
    g_rfkill_fd = open("/dev/rfkill", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    /* Los uevent de power_supply avisan enchufe/desenchufe al instante. */
    g_uevent_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                         NETLINK_KOBJECT_UEVENT);
    if (g_uevent_fd >= 0) {
        struct sockaddr_nl sa;
        memset(&sa, 0, sizeof sa);
        sa.nl_family = AF_NETLINK;
        sa.nl_groups = 1;
        if (bind(g_uevent_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
            close(g_uevent_fd);
            g_uevent_fd = -1;
        }
    }
    /* Cambios de la biblioteca (rsync/SMB/USB) y sello de importación sin
       sondear /data (HDD) cada 5 s: inotify despierta sólo ante cambios. */
    g_books_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_books_fd >= 0 &&
        inotify_add_watch(g_books_fd, BOOKS_DIR,
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM |
                          IN_CLOSE_WRITE | IN_ATTRIB) < 0) {
        close(g_books_fd);
        g_books_fd = -1;
    }
    g_run_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_run_fd >= 0 &&
        inotify_add_watch(g_run_fd, RUN_DIR,
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM |
                          IN_CLOSE_WRITE | IN_ATTRIB) < 0) {
        close(g_run_fd);
        g_run_fd = -1;
    }
    /* Estado de enlace/IP de wlan0 por netlink (sin polling). */
    g_net_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                      NETLINK_ROUTE);
    if (g_net_fd >= 0) {
        struct sockaddr_nl sa;
        memset(&sa, 0, sizeof sa);
        sa.nl_family = AF_NETLINK;
        sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
        if (bind(g_net_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
            close(g_net_fd);
            g_net_fd = -1;
        }
    }
}

static void input_wait(int timeout_ms) {
    struct pollfd pfds[MAX_INPUT_FDS + 6];
    int nfds = g_ninput_fds;
    for (int i = 0; i < g_ninput_fds; i++) {
        pfds[i].fd = g_input_fds[i];
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }
    int rfkill_pos = -1;
    if (g_rfkill_fd >= 0) {
        rfkill_pos = nfds;
        pfds[nfds].fd = g_rfkill_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int uevent_pos = -1;
    if (g_uevent_fd >= 0) {
        uevent_pos = nfds;
        pfds[nfds].fd = g_uevent_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int wake_pos = -1;
    if (g_pdf_wake_fd >= 0) {
        wake_pos = nfds;
        pfds[nfds].fd = g_pdf_wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int books_pos = -1, run_pos = -1, net_pos = -1;
    if (g_books_fd >= 0) {
        books_pos = nfds;
        pfds[nfds].fd = g_books_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (g_run_fd >= 0) {
        run_pos = nfds;
        pfds[nfds].fd = g_run_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (g_net_fd >= 0) {
        net_pos = nfds;
        pfds[nfds].fd = g_net_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int r = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (r > 0) {
        /* Un dispositivo de entrada que desaparece (uinput destruido, teclado
           USB desconectado) deja el fd en HUP/ERR: si se queda en poll(),
           el loop gira al 100% de CPU. Cerrarlo y quitarlo de la lista. */
        int keep = 0;
        for (int i = 0; i < g_ninput_fds; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(g_input_fds[i]);
                continue;
            }
            if (pfds[i].revents & POLLIN) {
                char buf[512];
                ssize_t n;
                while ((n = read(g_input_fds[i], buf, sizeof buf)) > 0) {}
                if (n < 0 && (errno == ENODEV || errno == EIO)) {
                    close(g_input_fds[i]);
                    continue;
                }
            }
            g_input_fds[keep++] = g_input_fds[i];
        }
        g_ninput_fds = keep;
        if (rfkill_pos >= 0 && (pfds[rfkill_pos].revents & POLLIN)) {
            struct {
                uint32_t idx;
                uint8_t type, op, soft, hard;
            } __attribute__((packed)) ev;
            while (read(g_rfkill_fd, &ev, sizeof ev) > 0) g_rfkill_changed = 1;
        }
        if (uevent_pos >= 0 && (pfds[uevent_pos].revents & POLLIN)) {
            char buf[1024];
            ssize_t n;
            while ((n = recv(g_uevent_fd, buf, sizeof buf, 0)) > 0) {
                if (memmem(buf, (size_t)n, "power_supply", 12))
                    g_power_changed = 1;
            }
        }
        if (wake_pos >= 0 && (pfds[wake_pos].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[64];
            while (read(g_pdf_wake_fd, buf, sizeof buf) > 0) {}
        }
        if (books_pos >= 0 && (pfds[books_pos].revents & POLLIN)) {
            char buf[4096];
            while (read(g_books_fd, buf, sizeof buf) > 0) {}
            g_books_changed = 1;
        }
        if (run_pos >= 0 && (pfds[run_pos].revents & POLLIN)) {
            char buf[4096] __attribute__((aligned(4)));
            ssize_t n;
            while ((n = read(g_run_fd, buf, sizeof buf)) > 0) {
                size_t off = 0;
                while (off + sizeof(struct inotify_event) <= (size_t)n) {
                    struct inotify_event *ie = (struct inotify_event *)(buf + off);
                    if (ie->len > 0 && strcmp(ie->name, "usb-imported") == 0)
                        g_import_changed = 1;
                    off += sizeof(struct inotify_event) + ie->len;
                }
            }
        }
        if (net_pos >= 0 && (pfds[net_pos].revents & POLLIN)) {
            char buf[4096];
            while (recv(g_net_fd, buf, sizeof buf, 0) > 0) {}
            g_net_changed = 1;
        }
    }
}

static void on_term_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static void on_wake_signal(int sig) {
    (void)sig;
    g_wake_signal = 1;
}

static void install_term_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* sin SA_RESTART: interrumpe poll() al instante */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_wake_signal;
    sigaction(SIGUSR1, &sa, NULL);
}

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static void logmsg(const char *fmt, ...) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%4ld.%03ld] ", (long)ts.tv_sec,
            (long)(ts.tv_nsec / 1000000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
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

/* Marca explícita de archivos cambiados en tmpfs para que notbook-flush
   copie sólo lo modificado, sin depender de mtime (reloj/RTC) ni de
   granularidad de segundos. La marca se crea después de escribir el archivo. */
static void mark_dirty_rel(const char *rel) {
    if (!rel || !rel[0]) return;
    char name[256];
    size_t j = 0;
    for (const char *p = rel; *p && j + 1 < sizeof name; p++)
        name[j++] = (*p == '/' || *p == '^') ? '^' : *p;
    name[j] = 0;
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", DIRTY_DIR, name);
    if (access(path, F_OK) == 0) return;
    /* Crear la marca con contenido completo de forma atómica: un flush
       concurrente puede escanear .dirty mientras escribimos. El temporal
       empieza con '.' y el glob shell de notbook-flush no lo ve. */
    static unsigned seq = 0;
    char tmppath[1200];
    snprintf(tmppath, sizeof tmppath, "%s/.mk.%ld.%u", DIRTY_DIR, (long)getpid(), seq++);
    int fd = open(tmppath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char line[300];
    int len = snprintf(line, sizeof line, "%s\n", rel);
    ssize_t wr = write(fd, line, (size_t)len);
    close(fd);
    if (wr != (ssize_t)len || rename(tmppath, path) != 0)
        unlink(tmppath);
}

static void mark_dirty_path(const char *path) {
    size_t plen = strlen(RUN_DIR);
    if (strncmp(path, RUN_DIR "/", plen + 1) == 0)
        mark_dirty_rel(path + plen + 1);
}

static int write_atomic(const char *path, const char *data, size_t len) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = (fwrite(data, 1, len, f) == len);
    /* /run/notbook es tmpfs: fsync no aporta durabilidad y sólo agrega
       syscalls en cada cambio de página. Sí se sincroniza fuera de /run. */
    if (strncmp(path, RUN_DIR "/", strlen(RUN_DIR) + 1) != 0) {
        fflush(f);
        fsync(fileno(f));
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) { unlink(tmp); return -1; }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    mark_dirty_path(path);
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

static int ends_pdf(const char *name) {
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".pdf") == 0;
}

/* EPUB (reflow con CSS) o PDF (layout fijo con MuPDF). */
static int ends_book(const char *name) {
    return ends_epub(name) || ends_pdf(name);
}

/* Busca un archivo de caché en /run/notbook/cache, /usr/share/notbook/cache
   (SquashFS de solo lectura, libros incluidos) o /data/state/cache. Las
   cachés de libros incluidos se prefieren en SquashFS para no despertar el
   HDD de datos. Devuelve 0 y la ruta encontrada si existe. */
static int find_cache_file(const char *name, char *out, size_t sz) {
    static const char *dirs[] = { CACHE_DIR, CACHE_SHARE_DIR, CACHE_DATA_DIR };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(out, sz, "%s/%s", dirs[i], name);
        if (access(out, R_OK) == 0) return 0;
    }
    out[0] = 0;
    return -1;
}

static void layout_sig(App *a, char *out, size_t sz) {
    snprintf(out, sz, "%d-%d-v%d", a->font_size, a->line_height, LAYOUT_VERSION);
}

/* El outline de un PDF no depende de fuente/interlineado (layout fijo):
   usa una firma propia para compartir la caché/precómputo entre ajustes. */
static void outline_sig(App *a, char *out, size_t sz) {
    if (a->cur_book >= 0 && a->cur_book < a->nbooks && a->books[a->cur_book].is_pdf)
        snprintf(out, sz, "pdf-v1");
    else
        layout_sig(a, out, sz);
}

/* El acelerador de MuPDF guarda el conteo de páginas por capítulo y lo
   invalida si cambia cualquier byte del CSS (incluidos sólo colores del
   tema). El layout no depende del tema, así que se comparte un único
   acelerador por fuente/interlineado y al abrirlo se ajusta el checksum
   del CSS al tema actual (ver open_accel_doc). */
static void accel_sig(App *a, char *out, size_t sz) {
    snprintf(out, sz, "%d-%d-v%d", a->font_size, a->line_height, LAYOUT_VERSION);
}

static uint32_t css_crc32(const char *s) {
    uint32_t crc = 0xffffffffu;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        crc ^= *p;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}

static uint32_t read_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void cache_file_name(const char *id, const char *sig, const char *ext, char *out, size_t sz) {
    snprintf(out, sz, "%s.%s.%s", id, sig, ext);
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
    if (cp >= 0x0300 && cp <= 0x036F) return 0; /* marcas combinantes (NFD) */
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
    if (rad <= 0) {
        SDL_Rect rr = {x, y, w, h};
        SDL_RenderFillRect(r, &rr);
        return;
    }
    for (int dy = 0; dy < rad; dy++) {
        int d = rad - dy;
        int inset = rad - (int)floor(sqrt((double)(rad * rad - d * d)));
        SDL_Rect top = {x + inset, y + dy, w - 2 * inset, 1};
        SDL_Rect bot = {x + inset, y + h - 1 - dy, w - 2 * inset, 1};
        SDL_RenderFillRect(r, &top);
        SDL_RenderFillRect(r, &bot);
    }
    int mid_h = h - 2 * rad;
    if (mid_h > 0) {
        SDL_Rect mid = {x, y + rad, w, mid_h};
        SDL_RenderFillRect(r, &mid);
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

/* Caché de anchos de texto: evita TTF_SizeUTF8 (shaping) en cada frame. */
#define WCACHE_SLOTS 512
#define WCACHE_RESET_AT 420
typedef struct {
    int used;
    unsigned hash;
    TTF_Font *font;
    char *text;
    int w;
} WidthCacheEnt;
static WidthCacheEnt g_wcache[WCACHE_SLOTS];
static int g_wcache_used = 0;

static void width_cache_clear(void) {
    for (int i = 0; i < WCACHE_SLOTS; i++) {
        if (!g_wcache[i].used) continue;
        free(g_wcache[i].text);
        memset(&g_wcache[i], 0, sizeof g_wcache[i]);
    }
    g_wcache_used = 0;
}

static int text_width(TTF_Font *f, const char *s) {
    int w = 0, h = 0;
    if (!s || !*s) return 0;
    unsigned hash = 2166136261u;
    unsigned fbits = (unsigned)(uintptr_t)f;
    hash = (hash ^ fbits) * 16777619u;
    hash = (hash ^ (fbits >> 8)) * 16777619u;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) { hash ^= *p++; hash *= 16777619u; }
    unsigned slot = hash & (WCACHE_SLOTS - 1);
    unsigned start = slot;
    while (g_wcache[slot].used) {
        WidthCacheEnt *e = &g_wcache[slot];
        if (e->hash == hash && e->font == f && strcmp(e->text, s) == 0)
            return e->w;
        slot = (slot + 1) & (WCACHE_SLOTS - 1);
        if (slot == start) break;
    }
    TTF_SizeUTF8(f, s, &w, &h);
    if (g_wcache_used >= WCACHE_RESET_AT) {
        width_cache_clear();
        slot = hash & (WCACHE_SLOTS - 1);
    }
    while (g_wcache[slot].used) slot = (slot + 1) & (WCACHE_SLOTS - 1);
    WidthCacheEnt *e = &g_wcache[slot];
    e->used = 1;
    e->hash = hash;
    e->font = f;
    e->text = strdup(s);
    e->w = w;
    g_wcache_used++;
    return w;
}

static void ellipsize(TTF_Font *f, const char *s, int maxw, char *out, size_t outsz) {
    if (maxw <= 0 || text_width(f, s) <= maxw) {
        snprintf(out, outsz, "%s", s);
        return;
    }
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", s);
    size_t bounds[1030];
    size_t len = strlen(tmp);
    int n = 0;
    for (size_t i = 0; i < len && n < 1029; ) {
        bounds[n++] = i;
        i++;
        while (i < len && ((unsigned char)tmp[i] & 0xC0) == 0x80) i++;
    }
    if (n == 0) { snprintf(out, outsz, "…"); return; }
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        char candidate[1100];
        size_t plen = bounds[mid];
        memcpy(candidate, tmp, plen);
        memcpy(candidate + plen, "…", 4); /* incluye NUL */
        if (text_width(f, candidate) <= maxw) lo = mid;
        else hi = mid - 1;
    }
    size_t plen = bounds[lo];
    if (plen + 4 > outsz) plen = outsz - 4;
    memcpy(out, tmp, plen);
    memcpy(out + plen, "…", 4);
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
static void width_cache_clear(void);

static void text_cache_clear(void) {
    for (int i = 0; i < TCACHE_SLOTS; i++) {
        if (!g_tcache[i].used) continue;
        if (g_tcache[i].tex) SDL_DestroyTexture(g_tcache[i].tex);
        free(g_tcache[i].text);
        memset(&g_tcache[i], 0, sizeof g_tcache[i]);
    }
    g_tcache_used = 0;
    width_cache_clear();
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

static int ac_is_online(void);
static int g_default_brightness = -1;

static int brightness_get(void) {
    char buf[32];
    if (read_file(BRIGHTNESS_FILE, buf, sizeof buf) > 0) {
        int v = atoi(buf);
        if (v < 5) v = 5;
        if (v > 100) v = 100;
        return v;
    }
    /* Brillo inicial si el usuario nunca lo ajustó: 15% enchufado, 5% en
       batería. Una vez ajustado se guarda BRIGHTNESS_FILE y no se toca más. */
    if (g_default_brightness < 0)
        g_default_brightness = ac_is_online() ? 15 : 5;
    return g_default_brightness;
}

static int brightness_set(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    if (pct != brightness_get()) {
        char buf[32];
        int n = snprintf(buf, sizeof buf, "%d\n", pct);
        if (write_atomic(BRIGHTNESS_FILE, buf, n) != 0)
            logmsg("aviso: no pude guardar brillo %d%%", pct);
    }
    apply_brightness_sysfs(pct);
    return pct;
}

/* Apagado/encendido del backlight (FB_BLANK_POWERDOWN). El panel LVDS de la
   HP Mini admite bl_power=4; apaga sólo la retroiluminación y el scanout KMS
   sigue listo para el próximo frame, sin reabrir SDL/DRM. */
static void set_backlight_power(int val) {
    glob_t g;
    if (glob("/sys/class/backlight/*", 0, NULL, &g) != 0) return;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/bl_power", g.gl_pathv[i]);
        FILE *f = fopen(path, "w");
        if (f) { fprintf(f, "%d\n", val); fclose(f); }
    }
    globfree(&g);
}

/* Estado de la pantalla por inactividad: 0 normal, 1 atenuada (35%, mín 5%),
   2 retroiluminación apagada. Cualquier tecla despierta sin ejecutar la acción
   de esa tecla. */
static void screen_set_state(App *a, int st) {
    if (a->screen_state == st) return;
    if (st == 2) {
        set_backlight_power(4);
        logmsg("pantalla: apagada por inactividad");
    } else {
        set_backlight_power(0);
        int pct = brightness_get();
        if (st == 1) {
            pct = pct * DIM_PERCENT / 100;
            if (pct < 5) pct = 5;
            logmsg("pantalla: atenuada por inactividad (%d%%)", pct);
        } else if (a->screen_state != 0) {
            logmsg("pantalla: encendida");
        }
        apply_brightness_sysfs(pct);
    }
    a->screen_state = st;
}

static void screen_wake(App *a) {
    a->last_input_ms = SDL_GetTicks();
    if (a->screen_state != 0) screen_set_state(a, 0);
}

static void screen_update_idle(App *a, Uint32 now) {
    Uint32 idle = now - a->last_input_ms;
    if (a->screen_state == 0 && idle >= DIM_IDLE_MS)
        screen_set_state(a, idle >= BLANK_IDLE_MS ? 2 : 1);
    else if (a->screen_state == 1 && idle >= BLANK_IDLE_MS)
        screen_set_state(a, 2);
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

/* HP Mini 110: el slide físico apaga WLAD (GPIO 0x4b8 bit 6) y el EC
   actualiza 0x83 (WLAN/BLUE a 0 y BUST a 0). Eso detiene el core de b43 y
   el LED queda azul por hardware. Para conservar el LED ámbar/rojo, la app
   re-habilita WLAD y WLAN/BLUE dejando BUST=0 (estado físico apagado) y
   sondea BUST para detectar cuándo el slide vuelve a on. */
#if NB_HAS_IOPORT
static int g_nb_ioport_state = 0; /* 0 sin inicializar, 1 ok, -1 error */
static int nb_ioport_init(void) {
    if (g_nb_ioport_state) return g_nb_ioport_state > 0 ? 0 : -1;
    if (ioperm(0x62, 1, 1) != 0 || ioperm(0x66, 1, 1) != 0 ||
        ioperm(0x4b8, 1, 1) != 0) {
        g_nb_ioport_state = -1;
        return -1;
    }
    g_nb_ioport_state = 1;
    return 0;
}

static int nb_ec_wait_ibf(void) {
    for (int i = 0; i < 100000; i++)
        if (!(inb(0x66) & 0x02)) return 0;
    return -1;
}

static int nb_ec_read(int reg) {
    if (nb_ioport_init() != 0) return -1;
    if (nb_ec_wait_ibf() != 0) return -1;
    outb(0x80, 0x66);
    if (nb_ec_wait_ibf() != 0) return -1;
    outb((unsigned char)reg, 0x62);
    for (int i = 0; i < 100000; i++)
        if (inb(0x66) & 0x01) return inb(0x62);
    return -1;
}

static int nb_ec_write(int reg, int val) {
    if (nb_ioport_init() != 0) return -1;
    if (nb_ec_wait_ibf() != 0) return -1;
    outb(0x81, 0x66);
    if (nb_ec_wait_ibf() != 0) return -1;
    outb((unsigned char)reg, 0x62);
    if (nb_ec_wait_ibf() != 0) return -1;
    outb((unsigned char)val, 0x62);
    nb_ec_wait_ibf();
    return 0;
}

static int wifi_physical_switch_on(void) {
    int ec = nb_ec_read(0x83);
    if (ec < 0) return 1;
    return (ec & 0x10) != 0; /* BUST: estado del slide físico */
}

static int wifi_hw_override_on(void) {
    int ec = nb_ec_read(0x83);
    if (ec < 0) return -1;
    if (nb_ec_write(0x83, ec | 0x0C) != 0) return -1; /* WLAN + BLUE */
    outb((unsigned char)(inb(0x4b8) | 0x40), 0x4b8);   /* WLAD=1 */
    return 0;
}
#else
static int wifi_physical_switch_on(void) { return 1; }
static int wifi_hw_override_on(void) { return -1; }
#endif

static int wifi_hard_blocked_now(void) {
    glob_t g;
    if (glob("/sys/class/rfkill/rfkill*", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            char path[512], type[32] = "";
            snprintf(path, sizeof path, "%s/type", g.gl_pathv[i]);
            read_trimmed(path, type, sizeof type);
            if (strcasecmp(type, "wlan") != 0) continue;
            snprintf(path, sizeof path, "%s/hard", g.gl_pathv[i]);
            int hard = read_int_file(path, 0);
            globfree(&g);
            return hard != 0;
        }
        globfree(&g);
    }
    return 0;
}

static int wifi_is_active(void) {
    /* Apagado manual "suave": la radio queda habilitada para que el LED
       pueda mostrarse rojo, pero la app lo trata como WiFi apagado. */
    if (access(WIFI_OFF_MARK, F_OK) == 0) return 0;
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

static int wifi_link_up(void) {
    const char *pats[] = { "/sys/class/net/wlan*", "/sys/class/net/wlp*" };
    for (size_t k = 0; k < 2; k++) {
        glob_t g;
        if (glob(pats[k], 0, NULL, &g) != 0) continue;
        int up = 0;
        for (size_t i = 0; i < g.gl_pathc && !up; i++) {
            char path[512], st[32] = "";
            snprintf(path, sizeof path, "%s/operstate", g.gl_pathv[i]);
            read_trimmed(path, st, sizeof st);
            if (strcmp(st, "up") == 0) up = 1;
        }
        globfree(&g);
        if (up) return 1;
    }
    return 0;
}

static void refresh_wifi_ssid(App *a) {
    char buf[96] = "";
    if (wifi_link_up() && read_file(WIFI_CURRENT, buf, sizeof buf) > 0) {
        char *nl = strpbrk(buf, "\r\n");
        if (nl) *nl = 0;
    }
    if (strcmp(buf, a->wifi_ssid) != 0) {
        snprintf(a->wifi_ssid, sizeof a->wifi_ssid, "%s", buf);
        a->need_redraw = 1;
    }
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
                if (!(ifa->ifa_flags & IFF_RUNNING)) continue;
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

static pid_t spawn_async(const char *path, const char *arg) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        if (arg) execl(path, path, arg, (char *)NULL);
        else execl(path, path, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* Proceso desacoplado en segundo plano (NTP): sin stdio ni fds heredados
   de SDL/evdev para no retener recursos de la UI. */
static pid_t spawn_detached(const char *path) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 256) maxfd = 256;
        for (int i = 3; i < (int)maxfd; i++) close(i);
        execl(path, path, (char *)NULL);
        _exit(127);
    }
    return pid;
}

/* Sincronización de hora al iniciar/conectar la WiFi, con AC o batería; el
   script hace lock/throttle, ntpd corre con timeout y actualiza el RTC. */
static void timesync_try(App *a) {
    if (!a || !a->wifi_up) return;
    if (spawn_detached(TIMESYNC_BIN) > 0)
        logmsg("hora: sincronización NTP en segundo plano");
}

static void update_power_state(App *a, int force) {
    int old_present = a->battery_present, old_pct = a->battery_pct;
    int old_charging = a->battery_charging, old_wifi = a->wifi_up;
    int old_ac = a->ac_state;
    char old_ip[32];
    int had_ip;
    snprintf(old_ip, sizeof old_ip, "%s", a->net_ip);
    had_ip = old_ip[0] != 0;
    int mains = ac_is_online();
    battery_read(a);
    refresh_wifi_ssid(a);
    refresh_net_ip(a);
    int plugged = mains || a->battery_charging;
    int wifi = wifi_is_active();
    a->wifi_hard_blocked = wifi_hard_blocked_now();
    if (force || plugged != a->ac_state) {
        a->ac_state = plugged;
        /* hdparm puede tardar en un HDD: no bloquear la UI. */
        if (spawn_async(DISK_BIN, plugged ? "on" : "off") < 0)
            logmsg("aviso: no pude aplicar política de disco");
        logmsg("alimentación: %s", plugged ? "AC (disco siempre activo)" : "batería");
    }
    if (force || wifi != a->wifi_up)
        a->wifi_up = wifi;
    int changed = (old_present != a->battery_present) || (old_pct != a->battery_pct) ||
                  (old_charging != a->battery_charging) || (old_wifi != a->wifi_up) ||
                  (old_ac != a->ac_state) || strcmp(old_ip, a->net_ip) != 0;
    if (force || changed) a->need_redraw = 1;
    /* Recién enchufada o WiFi que recién obtiene IP: sincronizar la hora
       (también en batería; el script acota intentos y actualiza el RTC). */
    if ((plugged && old_ac == 0 && a->wifi_up) ||
        (!had_ip && a->net_ip[0] && a->wifi_up))
        timesync_try(a);
}

/* ------------------------------------------------------------------ */
/* WiFi: redes guardadas y escaneo                                     */
/* ------------------------------------------------------------------ */

static int wifi_saved_index(App *a, const char *ssid) {
    for (int i = 0; i < a->nsaved_wifi; i++)
        if (strcmp(a->saved_wifi[i].ssid, ssid) == 0) return i;
    return -1;
}

static int wifi_list_selectable(const App *a) {
    return a->nwifi_scan + (a->wifi_ssid[0] ? 1 : 0) +
           (a->nsaved_wifi > 0 ? 1 : 0) + (a->wifi_up ? 1 : 0);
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

static void wifi_delete_saved(App *a, int idx) {
    if (idx < 0 || idx >= a->nsaved_wifi) return;
    for (int i = idx; i < a->nsaved_wifi - 1; i++)
        a->saved_wifi[i] = a->saved_wifi[i + 1];
    a->nsaved_wifi--;
    if (a->nsaved_wifi > 0)
        memset(&a->saved_wifi[a->nsaved_wifi], 0, sizeof(a->saved_wifi[0]));
    write_saved_wifi(a);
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
    if (parse_json_long(buf, "read_at", &bm) == 0) b->read_at = bm;
    else {
        struct stat st;
        if (stat(path, &st) == 0) b->read_at = (long long)st.st_mtime;
    }
    long long v = 0;
    if (parse_json_long(buf, "fs", &v) == 0) b->layout_fs = (int)v;
    if (parse_json_long(buf, "lh", &v) == 0) b->layout_lh = (int)v;
    if (parse_json_long(buf, "lv", &v) == 0) b->layout_ver = (int)v;
    if (b->page < 0) b->page = 0;
    if (b->total < 0) b->total = 0;
    b->has_progress = ok;
}

static void save_settings(App *a) {
    char buf[160];
    int n = snprintf(buf, sizeof buf,
                     "{\"theme\":%d,\"font_size\":%d,\"line_height\":%d,\"clock\":%d}\n",
                     a->theme, a->font_size, a->line_height, a->clock_show);
    write_atomic(SETTINGS_FILE, buf, n);
    a->dirty = 1;
}

static void load_settings(App *a) {
    char buf[256];
    a->theme = 0;
    a->font_size = 18;
    a->line_height = 175;
    a->clock_show = 0; /* oculta por defecto; compatible con settings viejos */
    if (read_file(SETTINGS_FILE, buf, sizeof buf) > 0) {
        long long v = 0;
        if (parse_json_long(buf, "theme", &v) == 0 && v >= 0 && v < 4) a->theme = (int)v;
        if (parse_json_long(buf, "font_size", &v) == 0 && v >= 10 && v <= 28)
            a->font_size = (int)v;
        if (parse_json_long(buf, "line_height", &v) == 0 && v >= 120 && v <= 200)
            a->line_height = (int)v;
        if (parse_json_long(buf, "clock", &v) == 0 && (v == 0 || v == 1))
            a->clock_show = (int)v;
    }
    a->pending_font_size = a->font_size;
    a->pending_line_height = a->line_height;
    a->adjust_pending = 0;
    a->adjust_last_kind = ADJUST_NONE;
    a->adjust_deadline_ms = 0;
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

static void reap_children(App *a) {
    int st;
    pid_t p;
    while ((p = waitpid(-1, &st, WNOHANG)) > 0) {
        if (p == a->pdf_worker.pid) {
            a->pdf_worker.child_reaped = 1;
            a->pdf_worker.child_status = st;
            continue;
        }
        if (p == a->flush_pid) {
            a->flush_pid = -1;
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                logmsg("aviso: flush en segundo plano falló (status=%d)", st);
                a->dirty = 1;
            }
        }
    }
}

static void wait_flush_child(App *a) {
    if (a->flush_pid > 0) {
        int st;
        while (waitpid(a->flush_pid, &st, 0) < 0 && errno == EINTR) {}
        a->flush_pid = -1;
    }
}

static int flush_now(App *a) {
    wait_flush_child(a);
    int st = system(FLUSH_BIN " >/dev/null 2>&1");
    int ok = (st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (ok) a->dirty = 0;
    else logmsg("aviso: flush falló (status=%d)", st);
    a->last_flush_ms = SDL_GetTicks();
    return ok ? 0 : -1;
}

/* Volcado periódico en segundo plano: no congela la lectura mientras el
   HDD escribe. El script usa flock para no pisarse con otro flush. */
static void flush_async(App *a) {
    if (a->flush_pid > 0) return;
    pid_t pid = spawn_async(FLUSH_BIN, NULL);
    if (pid > 0) {
        a->flush_pid = pid;
        a->dirty = 0;
        a->last_flush_ms = SDL_GetTicks();
    } else {
        logmsg("aviso: no pude lanzar flush en segundo plano");
    }
}

static void save_progress(App *a) {
    if (!a->doc || a->cur_book < 0 || a->cur_book >= a->nbooks) return;
    Book *b = &a->books[a->cur_book];
    if (a->doc_fs <= 0) { a->doc_fs = a->font_size; a->doc_lh = a->line_height; }
    fz_bookmark bm = 0;
    if (!a->doc_is_pdf) {
        /* En PDF el progreso es la página directa: no hace falta resolver
           bookmark en MuPDF en cada cambio de página. */
        fz_try(a->mctx) {
            fz_location loc = fz_location_from_page_number(a->mctx, a->doc, a->page);
            bm = fz_make_bookmark(a->mctx, a->doc, loc);
        } fz_catch(a->mctx) {
            logmsg("no se pudo calcular bookmark: %s", fz_caught_message(a->mctx));
        }
    }
    b->bookmark = (long long)bm;
    b->page = a->page;
    b->total = a->total;
    b->has_progress = 1;
    b->read_at = (long long)time(NULL);
    b->layout_fs = a->doc_fs;
    b->layout_lh = a->doc_lh;
    b->layout_ver = LAYOUT_VERSION;
    char path[1200], json[320];
    progress_path(b->id, path, sizeof path);
    int n = snprintf(json, sizeof json,
                     "{\"bookmark\":%lld,\"page\":%d,\"total\":%d,\"read_at\":%lld,"
                     "\"fs\":%d,\"lh\":%d,\"lv\":%d}\n",
                     (long long)bm, a->page, a->total, b->read_at,
                     a->doc_fs, a->doc_lh, LAYOUT_VERSION);
    write_atomic(path, json, n);
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/* Biblioteca                                                          */
/* ------------------------------------------------------------------ */

static CacheEnt *load_cache(int *count, int *legacy) {
    *count = 0;
    if (legacy) *legacy = 0;
    size_t len = 0;
    char *buf = read_whole_file(INDEX_FILE, &len);
    if (!buf) return NULL;
    char *body = buf;
    size_t hlen = strlen(BOOKMETA_INDEX_HEADER);
    if (len > hlen && memcmp(buf, BOOKMETA_INDEX_HEADER, hlen) == 0 && buf[hlen] == '\n') {
        body = buf + hlen + 1;
    } else if (legacy) {
        *legacy = 1;
    }
    CacheEnt *arr = NULL;
    int cap = 0, n = 0;
    char *save = NULL;
    for (char *line = strtok_r(body, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!*line) continue;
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
    off += snprintf(buf + off, cap - off, "%s\n", BOOKMETA_INDEX_HEADER);
    for (int i = 0; i < a->nbooks; i++) {
        Book *b = &a->books[i];
        char title[512], author[512];
        sanitize_field(b->title, title, sizeof title);
        sanitize_field(b->author, author, sizeof author);
        off += snprintf(buf + off, cap - off, "%s\t%lld\t%lld\t%s\t%s\t%s\n",
                        b->id, b->fsize, b->fmtime, b->path, title, author);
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

/* Metadatos de EPUB (vía OPF, ver bookmeta.c) o PDF/otros (vía MuPDF).
   En x86 fz_lookup_metadata corrompe UTF-8 en EPUB, por eso el OPF manda
   para .epub y MuPDF se usa para PDF. */
static void read_epub_meta(App *a, const char *path, char *title, char *author) {
    fz_context *ctx = a->mctx;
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
static void present_current(App *a, int draw_first);

static int cmp_books_alpha(const Book *a, const Book *b) {
    int c = strcmp(a->sortkey, b->sortkey);
    if (c) return c;
    c = strcasecmp(a->author, b->author);
    if (c) return c;
    return strcmp(a->title, b->title);
}

static int cmp_books(const void *pa, const void *pb) {
    const Book *a = pa, *b = pb;
    /* Nuevos detectados en caliente primero; después los abiertos/leyendo
       (más reciente primero) y al final los nunca abiertos alfabéticamente.
       El grupo de nuevos se ordena alfabético. */
    if (a->is_new != b->is_new)
        return a->is_new ? -1 : 1;
    if (a->is_new) return cmp_books_alpha(a, b);
    int a_open = (a->read_at > 0 || a->has_progress);
    int b_open = (b->read_at > 0 || b->has_progress);
    if (a_open != b_open)
        return a_open ? -1 : 1;
    if (a_open && a->read_at != b->read_at)
        return a->read_at > b->read_at ? -1 : 1;
    return cmp_books_alpha(a, b);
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

typedef struct {
    char base[256];
    char id[65];
    long long size;
} BundledEnt;

/* Índice precomputado en SquashFS (/usr/share/notbook/index.tsv): permite
   identificar libros incluidos por sha256 aunque el mtime de /data/books
   difiera (copias viejas/sync), sin releer el HDD para hashear. */
static BundledEnt *load_bundled_index(int *count) {
    *count = 0;
    size_t len = 0;
    char *buf = read_whole_file("/usr/share/notbook/index.tsv", &len);
    if (!buf) return NULL;
    char *body = buf;
    size_t hlen = strlen(BOOKMETA_INDEX_HEADER);
    if (len > hlen && memcmp(buf, BOOKMETA_INDEX_HEADER, hlen) == 0 && buf[hlen] == '\n')
        body = buf + hlen + 1;
    BundledEnt *arr = NULL;
    int cap = 0, n = 0;
    char *sv = NULL;
    for (char *line = strtok_r(body, "\n", &sv); line; line = strtok_r(NULL, "\n", &sv)) {
        if (!*line) continue;
        char *f[4];
        int nf = 0;
        char *p = line;
        int ok = 1;
        for (; nf < 4; nf++) {
            f[nf] = p;
            char *tab = strchr(p, '\t');
            if (!tab) { if (nf < 3) ok = 0; break; }
            *tab = 0;
            p = tab + 1;
        }
        if (!ok) continue;
        char *base = strrchr(f[3], '/');
        base = base ? base + 1 : f[3];
        if (!base[0]) continue;
        if (n >= cap) {
            int nc = cap ? cap * 2 : 32;
            BundledEnt *na = realloc(arr, sizeof(BundledEnt) * (size_t)nc);
            if (!na) break;
            arr = na;
            cap = nc;
        }
        BundledEnt *e = &arr[n++];
        memset(e, 0, sizeof *e);
        snprintf(e->id, sizeof e->id, "%s", f[0]);
        e->size = atoll(f[1]);
        snprintf(e->base, sizeof e->base, "%s", base);
    }
    free(buf);
    *count = n;
    return arr;
}

static const BundledEnt *find_bundled(const BundledEnt *arr, int n,
                                      const char *base, long long size) {
    for (int i = 0; i < n; i++)
        if (arr[i].size == size && strcmp(arr[i].base, base) == 0)
            return &arr[i];
    return NULL;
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

    /* Recordar rutas de la biblioteca anterior para marcar como nuevos sólo
       los libros detectados en un rescan en caliente (sync/USB). Al arrancar
       old_count=0 y no se marca ninguno: rige el orden normal. */
    int old_count = a->nbooks;
    char (*old_paths)[1024] = NULL;
    if (old_count > 0) {
        old_paths = malloc(sizeof(*old_paths) * (size_t)old_count);
        if (old_paths) {
            for (int i = 0; i < old_count; i++)
                snprintf(old_paths[i], sizeof old_paths[i], "%s", a->books[i].path);
        } else {
            old_count = 0;
        }
    }

    free_books(a);
    free(a->filtered);
    a->filtered = NULL;
    a->nfiltered = 0;

    int ncache = 0;
    int legacy_cache = 0;
    CacheEnt *cache = load_cache(&ncache, &legacy_cache);
    int nbundled = 0;
    BundledEnt *bundled_ids = load_bundled_index(&nbundled);

    DIR *d = opendir(BOOKS_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!ends_book(de->d_name)) continue;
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
            b->fsize = (long long)st.st_size;
            b->fmtime = (long long)st.st_mtime;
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
            snprintf(b->src, sizeof b->src, "%s", path);
            b->is_pdf = ends_pdf(path);
            const char *base = strrchr(path, '/');
            base = base ? base + 1 : path;
            if (!found) {
                if (sha256_file(path, b->id) != 0) {
                    logmsg("no pude hashear %s", path);
                    continue;
                }
            }
            /* Libro incluido: usar la copia SquashFS si es idéntica. Antes se
               exigía mismo mtime; en el sistema instalado /data/books suele
               conservar mtimes distintos. Ahora también se acepta si el
               sha256 del índice coincide con el del índice de build. */
            char bundled[1200];
            snprintf(bundled, sizeof bundled, "/mnt/live/ro/data/books/%s", base);
            struct stat bst;
            if (stat(bundled, &bst) == 0 && S_ISREG(bst.st_mode) &&
                (long long)bst.st_size == (long long)st.st_size) {
                int same = ((long long)bst.st_mtime == (long long)st.st_mtime);
                if (!same) {
                    const BundledEnt *be = find_bundled(bundled_ids, nbundled, base, (long long)st.st_size);
                    if (be && strcmp(be->id, b->id) == 0) same = 1;
                }
                if (same) snprintf(b->src, sizeof b->src, "%s", bundled);
            }
            if (found && legacy_cache) {
                /* Índice anterior a la extracción OPF: regenerar sólo títulos
                   y autores desde el EPUB (conserva id/hash/portadas). */
                char t[512] = "", au[512] = "";
                read_epub_meta(a, book_src_path(b), t, au);
                sanitize_field(t, t, sizeof t);
                sanitize_field(au, au, sizeof au);
                author_cleanup(au);
                if (!t[0] || !au[0] || strcmp(au, "Sin autor") == 0)
                    fill_from_filename(path, t, au);
                if (t[0]) snprintf(b->title, sizeof b->title, "%s", t);
                if (au[0]) snprintf(b->author, sizeof b->author, "%s", au);
            }
            if (!found) {
                read_epub_meta(a, book_src_path(b), b->title, b->author);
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
            if (old_count > 0) {
                int was = 0;
                for (int i = 0; i < old_count; i++) {
                    if (strcmp(old_paths[i], b->path) == 0) { was = 1; break; }
                }
                b->is_new = !was;
            }
            load_progress(b);
            a->nbooks++;
        }
        closedir(d);
    } else {
        logmsg("no puedo abrir %s: %s", BOOKS_DIR, strerror(errno));
    }
    free(old_paths);
    free(cache);
    free(bundled_ids);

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

/* Una página vacía (típica página 0 de EPUB/PDF) renderiza un pixmap casi
   uniforme o casi todo blanco. Se rechaza para no mostrarla ni cachearla como
   portada válida. El escaneo es sobre 100x150 píxeles y ocurre una sola vez
   por portada al cargarla/generarla, nunca por frame. */
static int surface_is_blank(SDL_Surface *s) {
    if (!s || s->w <= 0 || s->h <= 0) return 1;
    if (SDL_LockSurface(s) != 0) return 0;
    int bpp = s->format->BytesPerPixel;
    long long total = (long long)s->w * s->h;
    long long white = 0;
    long long sum_r = 0, sum_g = 0, sum_b = 0;
    long long sum_sq = 0;
    for (int y = 0; y < s->h; y++) {
        const unsigned char *row = (const unsigned char *)s->pixels + (size_t)y * s->pitch;
        for (int x = 0; x < s->w; x++) {
            Uint8 r = 0, g = 0, b = 0;
            if (bpp == 3) {
                r = row[x * 3 + 0];
                g = row[x * 3 + 1];
                b = row[x * 3 + 2];
            } else if (bpp == 4) {
                Uint32 px;
                memcpy(&px, row + x * 4, sizeof px);
                SDL_GetRGB(px, s->format, &r, &g, &b);
            } else {
                continue;
            }
            if (r >= 240 && g >= 240 && b >= 240) white++;
            sum_r += r; sum_g += g; sum_b += b;
            sum_sq += (long long)r * r + (long long)g * g + (long long)b * b;
        }
    }
    SDL_UnlockSurface(s);
    if (white * 1000 >= total * 995) return 1; /* >= 99.5% casi blanco */
    long long n = total * 3;
    if (n > 0) {
        long long S = sum_r + sum_g + sum_b;
        /* Varianza media de los canales; < 36 => desvío típico < 6. */
        if (sum_sq * n - S * S < 36 * n * n) return 1;
    }
    return 0;
}

static unsigned cover_utf8_next(const unsigned char **pp) {
    const unsigned char *p = *pp;
    unsigned cp;
    if (!*p) return 0;
    if (*p < 0x80) { cp = *p++; }
    else if ((*p & 0xE0) == 0xC0 && p[1]) {
        cp = ((unsigned)(p[0] & 0x1F) << 6) | (p[1] & 0x3F); p += 2;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
        cp = ((unsigned)(p[0] & 0x0F) << 12) | ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        p += 3;
    } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        cp = ((unsigned)(p[0] & 0x07) << 18) | ((unsigned)(p[1] & 0x3F) << 12) |
             ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        p += 4;
    } else { cp = '?'; p++; }
    *pp = p;
    return cp;
}

static void cover_utf8_append(char *out, size_t sz, size_t *o, unsigned cp) {
    if (cp < 0x80) {
        if (*o + 1 < sz) out[(*o)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*o + 2 < sz) {
            out[(*o)++] = (char)(0xC0 | (cp >> 6));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (*o + 3 < sz) {
            out[(*o)++] = (char)(0xE0 | (cp >> 12));
            out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[(*o)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (*o + 4 < sz) {
        out[(*o)++] = (char)(0xF0 | (cp >> 18));
        out[(*o)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    }
    out[*o] = 0;
}

static unsigned cover_upper_cp(unsigned cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 0x20;
    if (cp == 0xFF) return 0x178;
    if (cp == 0xDF) return 'S'; /* ß */
    if (cp >= 0x0100 && cp <= 0x0137 && (cp & 1)) return cp - 1;
    if (cp >= 0x0139 && cp <= 0x0148 && !(cp & 1)) return cp - 1;
    if (cp >= 0x014A && cp <= 0x0177 && (cp & 1)) return cp - 1;
    if (cp >= 0x0179 && cp <= 0x017E && !(cp & 1)) return cp - 1;
    if (cp == 0x0131) return 'I';
    if (cp == 0x017F) return 'S';
    if (cp >= 0x1E00 && cp <= 0x1EFF && (cp & 1)) return cp - 1;
    return cp;
}

/* Compone letra mayúscula + marca combinante (títulos NFD) a la forma NFC
   equivalente para que la inicial con tilde/diéresis se vea igual que NFC. */
static unsigned cover_compose_marks(unsigned up, const unsigned char **pp) {
    for (;;) {
        const unsigned char *q = *pp;
        unsigned mark = cover_utf8_next(&q);
        if (mark < 0x0300 || mark > 0x036F) { *pp = q; break; }
        *pp = q;
        unsigned comp = up;
        if (mark == 0x0301) {
            switch (up) {
                case 'A': comp = 0xC1; break; case 'E': comp = 0xC9; break;
                case 'I': comp = 0xCD; break; case 'O': comp = 0xD3; break;
                case 'U': comp = 0xDA; break; case 'Y': comp = 0xDD; break;
                case 'C': comp = 0x106; break; case 'N': comp = 0x143; break;
                case 'S': comp = 0x15A; break; case 'Z': comp = 0x179; break;
            }
        } else if (mark == 0x0300) {
            switch (up) {
                case 'A': comp = 0xC0; break; case 'E': comp = 0xC8; break;
                case 'I': comp = 0xCC; break; case 'O': comp = 0xD2; break;
                case 'U': comp = 0xD9; break;
            }
        } else if (mark == 0x0302) {
            switch (up) {
                case 'A': comp = 0xC2; break; case 'E': comp = 0xCA; break;
                case 'I': comp = 0xCE; break; case 'O': comp = 0xD4; break;
                case 'U': comp = 0xDB; break;
            }
        } else if (mark == 0x0303) {
            switch (up) {
                case 'A': comp = 0xC3; break; case 'N': comp = 0xD1; break;
                case 'O': comp = 0xD5; break;
            }
        } else if (mark == 0x0308) {
            switch (up) {
                case 'A': comp = 0xC4; break; case 'E': comp = 0xCB; break;
                case 'I': comp = 0xCF; break; case 'O': comp = 0xD6; break;
                case 'U': comp = 0xDC; break; case 'Y': comp = 0x178; break;
            }
        } else if (mark == 0x030A) {
            if (up == 'A') comp = 0xC5;
        } else if (mark == 0x0327) {
            switch (up) {
                case 'C': comp = 0xC7; break; case 'S': comp = 0x15E; break;
                case 'T': comp = 0x162; break;
            }
        }
        up = comp;
    }
    return up;
}

static int cover_skip_cp(unsigned cp) {
    if (cp <= ' ' || cp == 0xA0) return 1;
    if (cp < 0x80) return !((cp >= '0' && cp <= '9') ||
                            (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'));
    if (cp >= 0x2010 && cp <= 0x2027) return 1; /* guiones, comillas, puntos */
    if (cp >= 0x2030 && cp <= 0x205E) return 1;
    if (cp == 0xAB || cp == 0xBB || cp == 0xA1 || cp == 0xBF) return 1;
    if (cp == 0xFEFF) return 1;
    return 0;
}

/* Primera letra del título en mayúscula, respetando UTF-8 NFC/NFD. */
static void cover_initial(const char *title, char *out, size_t outsz) {
    if (outsz) out[0] = 0;
    if (!title || !outsz) return;
    const unsigned char *p = (const unsigned char *)title;
    unsigned cp = 0;
    while (*p) {
        const unsigned char *before = p;
        cp = cover_utf8_next(&p);
        if (!cover_skip_cp(cp)) break;
        if (p == before) break;
        cp = 0;
    }
    if (!cp) cp = '?';
    cp = cover_upper_cp(cp);
    cp = cover_compose_marks(cp, &p);
    size_t o = 0;
    cover_utf8_append(out, outsz, &o, cp);
}

static void cover_keep_surface(App *a, Book *b, SDL_Surface *s) {
    if (b->cover) { SDL_DestroyTexture(b->cover); b->cover = NULL; }
    b->cover = SDL_CreateTextureFromSurface(a->ren, s);
    if (b->cover) SDL_SetTextureBlendMode(b->cover, SDL_BLENDMODE_NONE);
}

/* Paleta fija de 6 colores legibles sobre blanco en los 4 temas; se asigna
   cíclicamente según la letra base A-Z de la inicial. */
static SDL_Color cover_ink_for_initial(const char *initial) {
    static const SDL_Color palette[6] = {
        {178, 45, 43, 255},   /* rojo */
        {176, 84, 10, 255},   /* naranja */
        {34, 122, 74, 255},   /* verde */
        {35, 92, 153, 255},   /* azul */
        {105, 62, 160, 255},  /* violeta */
        {158, 45, 126, 255},  /* magenta */
    };
    char folded[32] = "";
    fold_utf8(initial, folded, sizeof folded);
    for (const char *p = folded; *p; p++) {
        char c = *p;
        if (c >= 'a' && c <= 'z') return palette[(c - 'a') % 6];
        if (c >= 'A' && c <= 'Z') return palette[(c - 'A') % 6];
    }
    unsigned h = 0;
    for (const unsigned char *p = (const unsigned char *)initial; *p; p++)
        h = h * 31u + *p;
    return palette[h % 6];
}

/* Genera una portada placeholder 100x150 (fondo blanco, inicial del título
   en uno de 6 colores fijos para que sirva igual en los 4 temas), la guarda
   como BMP en la caché y la deja lista en b->cover. */
static void install_placeholder_cover(App *a, Book *b) {
    char initial[16];
    cover_initial(b->title, initial, sizeof initial);
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, COVER_W, COVER_H, 24, SDL_PIXELFORMAT_RGB24);
    if (!surf) return;
    SDL_FillRect(surf, NULL, SDL_MapRGB(surf->format, 255, 255, 255));
    if (a->f_initials && initial[0]) {
        SDL_Color ink = cover_ink_for_initial(initial);
        SDL_Surface *glyph = TTF_RenderUTF8_Blended(a->f_initials, initial, ink);
        if (!glyph) {
            char folded[32] = "";
            fold_utf8(initial, folded, sizeof folded);
            if (folded[0] >= 'a' && folded[0] <= 'z') folded[0] = (char)(folded[0] - 32);
            if (folded[0]) glyph = TTF_RenderUTF8_Blended(a->f_initials, folded, ink);
        }
        if (glyph) {
            SDL_Surface *g32 = SDL_ConvertSurfaceFormat(glyph, SDL_PIXELFORMAT_RGBA32, 0);
            SDL_FreeSurface(glyph);
            if (g32 && SDL_LockSurface(g32) == 0) {
                int minx = g32->w, miny = g32->h, maxx = -1, maxy = -1;
                for (int y = 0; y < g32->h; y++) {
                    const unsigned char *row = (const unsigned char *)g32->pixels + (size_t)y * g32->pitch;
                    for (int x = 0; x < g32->w; x++) {
                        if (row[x * 4 + 3] > 16) {
                            if (x < minx) minx = x;
                            if (x > maxx) maxx = x;
                            if (y < miny) miny = y;
                            if (y > maxy) maxy = y;
                        }
                    }
                }
                if (maxx >= minx && maxy >= miny && SDL_LockSurface(surf) == 0) {
                    int bw = maxx - minx + 1, bh = maxy - miny + 1;
                    int ox = (COVER_W - bw) / 2 - minx;
                    int oy = (COVER_H - bh) / 2 - miny;
                    for (int y = 0; y < g32->h; y++) {
                        const unsigned char *srow = (const unsigned char *)g32->pixels + (size_t)y * g32->pitch;
                        int ty = y + oy;
                        if (ty < 0 || ty >= COVER_H) continue;
                        unsigned char *drow = (unsigned char *)surf->pixels + (size_t)ty * surf->pitch;
                        for (int x = 0; x < g32->w; x++) {
                            int tx = x + ox;
                            if (tx < 0 || tx >= COVER_W) continue;
                            unsigned al = srow[x * 4 + 3];
                            if (!al) continue;
                            const unsigned char *sp = srow + x * 4;
                            unsigned char *dp = drow + tx * 3;
                            for (int c = 0; c < 3; c++)
                                dp[c] = (unsigned char)((sp[c] * al + 255 * (255 - al)) / 255);
                        }
                    }
                    SDL_UnlockSurface(surf);
                }
                SDL_UnlockSurface(g32);
            }
            if (g32) SDL_FreeSurface(g32);
        }
    }
    char path[1200];
    cover_path(b->id, path, sizeof path);
    if (SDL_SaveBMP(surf, path) == 0) mark_dirty_path(path);
    cover_keep_surface(a, b, surf);
    SDL_FreeSurface(surf);
    a->dirty = 1;
}

/* 1 = textura lista, 0 = sin caché, 2 = había caché pero era blank. */
static int load_cover_cache(App *a, Book *b) {
    char path[1200], name[96];
    snprintf(name, sizeof name, "%s.bmp", b->id);
    static const char *dirs[] = { COVERS_DIR, COVERS_SHARE_DIR, COVERS_DATA_DIR };
    int saw_blank = 0;
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof path, "%s/%s", dirs[i], name);
        if (access(path, R_OK) != 0) continue;
        SDL_Surface *s = SDL_LoadBMP(path);
        if (!s) continue;
        if (surface_is_blank(s)) {
            SDL_FreeSurface(s);
            saw_blank = 1;
            continue;
        }
        cover_keep_surface(a, b, s);
        SDL_FreeSurface(s);
        if (b->cover) return 1;
    }
    return saw_blank ? 2 : 0;
}

/* Precarga en texturas las portadas incluidas en SquashFS (23 pequeños BMP)
   una sola vez tras el primer frame: evita seek/wakeups del HDD al recorrer
   la biblioteca más tarde. Devuelve la cantidad cargada. */
static int preload_share_covers(App *a) {
    int loaded = 0;
    for (int i = 0; i < a->nbooks; i++) {
        Book *b = &a->books[i];
        if (b->cover || b->cover_tried) continue;
        char path[1200], name[96];
        snprintf(name, sizeof name, "%s.bmp", b->id);
        snprintf(path, sizeof path, "%s/%s", COVERS_SHARE_DIR, name);
        if (access(path, R_OK) != 0) continue;
        SDL_Surface *s = SDL_LoadBMP(path);
        if (!s) continue;
        if (surface_is_blank(s)) {
            SDL_FreeSurface(s);
            /* Portada blanca en la caché incluida: descartarla. Si ya hay un
               placeholder/portada válida en /run o /data, usarla; si no,
               generar el placeholder persistido en /run/notbook/covers. */
            if (load_cover_cache(a, b) != 1) install_placeholder_cover(a, b);
            if (b->cover) {
                b->cover_tried = 1;
                loaded++;
            }
            continue;
        }
        cover_keep_surface(a, b, s);
        SDL_FreeSurface(s);
        if (b->cover) {
            b->cover_tried = 1;
            loaded++;
        }
    }
    return loaded;
}

/* Pre-renderiza en caché los títulos/autores de la biblioteca una vez tras el
   primer frame: evita hitches de TTF al pasar de página en la grilla. */
static void preload_library_texts(App *a) {
    if (a->nbooks <= 0 || a->nbooks > 64 || !a->f_med_b || !a->f_small) return;
    Theme *t = &a->themes[a->theme];
    char clipped[1100];
    int w = 0, h = 0;
    for (int i = 0; i < a->nbooks; i++) {
        Book *b = &a->books[i];
        ellipsize(a->f_med_b, b->title, 195, clipped, sizeof clipped);
        text_cache_get(a, a->f_med_b, clipped, t->fg, &w, &h);
        ellipsize(a->f_small, b->author, 195, clipped, sizeof clipped);
        text_cache_get(a, a->f_small, clipped, t->muted, &w, &h);
    }
}

static void generate_cover(App *a, Book *b) {
    char path[1200];
    cover_path(b->id, path, sizeof path);
    int cached = load_cover_cache(a, b);
    if (cached == 1) return;
    if (cached == 2) {
        /* Había un BMP cacheado en blanco/casi uniforme: se descarta y se
           reemplaza directamente por el placeholder persistido. */
        install_placeholder_cover(a, b);
        return;
    }
    fz_context *ctx = a->mctx;
    fz_document *doc = NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    fz_device *dev = NULL;
    SDL_Surface *blank_surf = NULL;
    fz_var(doc);
    fz_var(page);
    fz_var(pix);
    fz_var(dev);
    fz_try(ctx) {
        doc = fz_open_document(ctx, book_src_path(b));
        if (!b->is_pdf) fz_layout_document(ctx, doc, 300, 450, 20);
        if (fz_count_pages(ctx, doc) < 1) fz_throw(ctx, FZ_ERROR_GENERIC, "sin páginas");
        page = fz_load_page(ctx, doc, 0);
        if (b->is_pdf) {
            /* PDF: página 1 encajada en 100x150 preservando aspecto y
               centrada sobre fondo blanco (el pixmap mide siempre la
               portada completa). */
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
            fz_device *inner = fz_new_draw_device(ctx, fz_identity, pix);
            dev = inner;
            dev = pdfjpx_wrap_device(ctx, inner);
            fz_run_page(ctx, page, dev, m, NULL);
            fz_close_device(ctx, dev);
            fz_drop_device(ctx, dev);
            dev = NULL;
        } else {
            pix = fz_new_pixmap_from_page(ctx, page,
                    fz_scale((float)COVER_W / 300.0f, (float)COVER_H / 450.0f),
                    fz_device_rgb(ctx), 0);
        }
        SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, pix->w, pix->h, 24, SDL_PIXELFORMAT_RGB24);
        if (surf) {
            for (int y = 0; y < pix->h; y++) {
                unsigned char *src = pix->samples + y * pix->stride;
                unsigned char *dst = (unsigned char *)surf->pixels + y * surf->pitch;
                memcpy(dst, src, (size_t)pix->w * 3);
            }
            int is_blank = surface_is_blank(surf);
            if (is_blank) {
                blank_surf = surf; /* se libera fuera de fz_try */
            } else {
                if (SDL_SaveBMP(surf, path) == 0) mark_dirty_path(path);
                cover_keep_surface(a, b, surf);
                SDL_FreeSurface(surf);
                a->dirty = 1;
            }
        }
    } fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (pix) fz_drop_pixmap(ctx, pix);
        if (page) fz_drop_page(ctx, page);
        if (doc) fz_drop_document(ctx, doc);
    } fz_catch(ctx) {
        logmsg("portada: %s: %s", b->title, fz_caught_message(ctx));
    }
    if (blank_surf) SDL_FreeSurface(blank_surf);
    if (!b->cover) install_placeholder_cover(a, b);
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
    (void)a;
    return CONTENT_W;
}

/* Libros incluidos: si la copia en SquashFS coincide en tamaño/mtime con la
   de /data, se lee desde SquashFS (/mnt/live/ro) en vez del HDD de datos. */
static const char *book_src_path(const Book *b) {
    return b->src[0] ? b->src : b->path;
}

/* Calienta la página cache del kernel con el EPUB completo (acotado) para que
   los próximos capítulos no despierten el HDD tras un spindown. */
static void warm_epub_cache(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return;
    long long bytes = (long long)st.st_size;
    if (bytes > WARM_MAX_BYTES) bytes = WARM_MAX_BYTES;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    posix_fadvise(fd, 0, (off_t)bytes, POSIX_FADV_WILLNEED);
    close(fd);
}

/* Abre el EPUB con un acelerador de MuPDF. El formato de acelerador 1.28.7
   (cabecera de 36 bytes, versión 0x00010001) guarda en el offset 24 el CRC32
   del CSS; se reemplaza en memoria por el del tema actual para reutilizar el
   layout sin reflow completo al cambiar de tema. Si el formato no coincide
   se pasa sin tocar y MuPDF decide (y cae a layout normal si no sirve). */
static fz_document *open_accel_doc(App *a, const char *src, const char *accel_path, const char *css) {
    FILE *f = fopen(accel_path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 36 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    unsigned char *data = malloc((size_t)sz);
    if (!data) { fclose(f); return NULL; }
    size_t got = fread(data, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(data); return NULL; }
    if (read_le32(data) == 0xacce1e7au &&
        read_le32(data + 4) == 0x62755065u &&
        read_le32(data + 8) == 0x00010001u) {
        uint32_t sum = css_crc32(css);
        data[24] = (unsigned char)(sum & 0xff);
        data[25] = (unsigned char)((sum >> 8) & 0xff);
        data[26] = (unsigned char)((sum >> 16) & 0xff);
        data[27] = (unsigned char)((sum >> 24) & 0xff);
    }
    fz_context *ctx = a->mctx;
    fz_document *doc = NULL;
    fz_buffer *abuf = NULL;
    fz_stream *astream = NULL;
    fz_stream *stream = NULL;
    fz_var(doc); fz_var(abuf); fz_var(astream); fz_var(stream);
    fz_try(ctx) {
        abuf = fz_new_buffer_from_copied_data(ctx, data, (size_t)sz);
        astream = fz_open_buffer(ctx, abuf);
        stream = fz_open_file(ctx, src);
        doc = fz_open_accelerated_document_with_stream(ctx, src, stream, astream);
    } fz_always(ctx) {
        if (stream) fz_drop_stream(ctx, stream);
        if (astream) fz_drop_stream(ctx, astream);
        if (abuf) fz_drop_buffer(ctx, abuf);
    } fz_catch(ctx) {
        doc = NULL;
    }
    free(data);
    return doc;
}

static fz_document *open_layout_doc(App *a, Book *b, char *err, size_t errsz) {
    fz_context *ctx = a->mctx;
    char css[512];
    char sig[32], name[160], accel_path[1200];
    const char *src = book_src_path(b);
    fz_document *doc = NULL;
    fz_var(doc);
    err[0] = 0;
    if (b->is_pdf) {
        /* PDF: layout fijo propio del archivo. No se aplica CSS ni
           fz_layout_document ni acelerador de layout de EPUB. */
        fz_try(ctx) {
            doc = fz_open_document(ctx, src);
            if (fz_needs_password(ctx, doc)) fz_throw(ctx, FZ_ERROR_GENERIC, "documento protegido");
        } fz_catch(ctx) {
            snprintf(err, errsz, "%s", fz_caught_message(ctx));
            if (doc) { fz_drop_document(ctx, doc); doc = NULL; }
        }
        return doc;
    }
    build_css(a, css, sizeof css);
    accel_sig(a, sig, sizeof sig);
    cache_file_name(b->id, sig, "accel", name, sizeof name);
    int has_accel = (find_cache_file(name, accel_path, sizeof accel_path) == 0);
    if (!has_accel) {
        /* compatibilidad con cachés anteriores por tema (tema Sepia) */
        char leg[180];
        snprintf(leg, sizeof leg, "%s.%d-%d-t0-v%d.accel",
                 b->id, a->font_size, a->line_height, LAYOUT_VERSION);
        if (find_cache_file(leg, accel_path, sizeof accel_path) == 0) has_accel = 1;
    }
    fz_try(ctx) {
        if (has_accel) {
            fz_try(ctx) {
                doc = open_accel_doc(a, src, accel_path, css);
            } fz_catch(ctx) {
                doc = NULL;
            }
        }
        if (!doc) doc = fz_open_document(ctx, src);
        if (fz_needs_password(ctx, doc)) fz_throw(ctx, FZ_ERROR_GENERIC, "documento protegido");
        fz_style_document(ctx, doc, 1, css);
        fz_layout_document(ctx, doc, reader_layout_w(a), CONTENT_H, (float)a->font_size);
    } fz_catch(ctx) {
        snprintf(err, errsz, "%s", fz_caught_message(ctx));
        if (doc) { fz_drop_document(ctx, doc); doc = NULL; }
    }
    return doc;
}

static void drop_tex(SDL_Texture **tex, int *w, int *h) {
    if (*tex) SDL_DestroyTexture(*tex);
    *tex = NULL;
    if (w) *w = 0;
    if (h) *h = 0;
}

static void clear_page_neighbors(App *a) {
    drop_tex(&a->next_tex, &a->next_tex_w, &a->next_tex_h);
    drop_tex(&a->prev_tex, &a->prev_tex_w, &a->prev_tex_h);
    a->next_page = -1;
    a->prev_page = -1;
    a->next_tex_zoom = 100;
    a->prev_tex_zoom = 100;
}

static int zoom_slot(int zoom) {
    switch (zoom) {
    case 100: return 0;
    case 125: return 1;
    case 150: return 2;
    case 200: return 3;
    default: return -1;
    }
}

static void zoom_cache_clear(App *a) {
    for (int i = 0; i < 4; i++) {
        drop_tex(&a->zoom_tex[i], &a->zoom_tex_w[i], &a->zoom_tex_h[i]);
        a->zoom_tex_zoom[i] = 100;
    }
}

static void close_reader_views(App *a) {
    pdf_worker_cancel(a, 1);
    a->outline_pending = 0;
    a->outline_loaded = 0;
    a->pending_page = -1;
    a->pending_zoom = a->pdf_zoom;
    a->page_tex_zoom = 100;
    zoom_cache_clear(a);
    drop_tex(&a->page_tex, &a->page_tex_w, &a->page_tex_h);
    clear_page_neighbors(a);
    drop_tex(&a->spare_tex, &a->spare_tex_w, &a->spare_tex_h);
    if (a->page_pix) { fz_drop_pixmap(a->mctx, a->page_pix); a->page_pix = NULL; }
}

static void close_reader_doc(App *a) {
    close_reader_views(a);
    if (a->doc) { fz_drop_document(a->mctx, a->doc); a->doc = NULL; }
}

static void doc_cache_clear(App *a) {
    for (int i = 0; i < 2; i++) {
        if (a->doc_cache[i].doc) fz_drop_document(a->mctx, a->doc_cache[i].doc);
        a->doc_cache[i].doc = NULL;
        a->doc_cache[i].id[0] = 0;
        a->doc_cache[i].noutline = 0;
        a->doc_cache[i].outline_loaded = 0;
    }
}

static fz_document *doc_cache_take(App *a, Book *b) {
    for (int i = 0; i < 2; i++) {
        if (!a->doc_cache[i].doc) continue;
        if (strcmp(a->doc_cache[i].id, b->id) != 0) continue;
        if (b->is_pdf ||
            (a->doc_cache[i].font_size == a->font_size &&
             a->doc_cache[i].line_height == a->line_height &&
             a->doc_cache[i].theme == a->theme)) {
            fz_document *d = a->doc_cache[i].doc;
            a->doc_cache[i].doc = NULL;
            a->doc_cache[i].id[0] = 0;
            /* reutilizar también el outline resuelto sin tocar disco */
            a->noutline = a->doc_cache[i].noutline;
            if (a->noutline > MAX_OUTLINE) a->noutline = MAX_OUTLINE;
            if (a->noutline > 0)
                memcpy(a->outline, a->doc_cache[i].outline,
                       sizeof(OutlineItem) * (size_t)a->noutline);
            a->outline_loaded = a->doc_cache[i].outline_loaded;
            return d;
        }
        fz_drop_document(a->mctx, a->doc_cache[i].doc);
        a->doc_cache[i].doc = NULL;
        a->doc_cache[i].id[0] = 0;
        a->doc_cache[i].noutline = 0;
        a->doc_cache[i].outline_loaded = 0;
    }
    return NULL;
}

/* Guarda el documento actual en la caché LRU (2 libros) al volver a la
   biblioteca, para que cambiar entre libros recientes sea instantáneo. */
static void stash_reader_doc(App *a) {
    if (!a->doc) { close_reader_views(a); return; }
    close_reader_views(a);
    Book *b = (a->cur_book >= 0 && a->cur_book < a->nbooks) ? &a->books[a->cur_book] : NULL;
    if (!b) { fz_drop_document(a->mctx, a->doc); a->doc = NULL; return; }
    int slot = -1;
    for (int i = 0; i < 2; i++) {
        if (a->doc_cache[i].doc && strcmp(a->doc_cache[i].id, b->id) == 0) {
            fz_drop_document(a->mctx, a->doc_cache[i].doc);
            slot = i;
            break;
        }
        if (!a->doc_cache[i].doc && slot < 0) slot = i;
    }
    if (slot < 0) {
        slot = (a->doc_cache[0].stamp <= a->doc_cache[1].stamp) ? 0 : 1;
        fz_drop_document(a->mctx, a->doc_cache[slot].doc);
    }
    a->doc_cache[slot].doc = a->doc;
    snprintf(a->doc_cache[slot].id, sizeof a->doc_cache[slot].id, "%s", b->id);
    a->doc_cache[slot].font_size = a->font_size;
    a->doc_cache[slot].line_height = a->line_height;
    a->doc_cache[slot].theme = a->theme;
    a->doc_cache[slot].stamp = ++a->doc_cache_clock;
    a->doc_cache[slot].noutline = a->noutline;
    a->doc_cache[slot].outline_loaded = a->outline_loaded;
    if (a->noutline > 0)
        memcpy(a->doc_cache[slot].outline, a->outline,
               sizeof(OutlineItem) * (size_t)a->noutline);
    a->doc = NULL;
}

/* Renderiza una página en una textura existente (si coincide el tamaño) o
   crea una nueva. Reutiliza un único pixmap para evitar malloc/free de ~1 MB
   en cada cambio de página. */
/* Escala de rasterizado de una página PDF: encaja en el área de lectura y
   aplica el zoom, con un tope duro de 4096 px por lado. */
static float pdf_page_scale(fz_rect rect, int zoom) {
    float bw = rect.x1 - rect.x0, bh = rect.y1 - rect.y0;
    if (bw <= 0 || bh <= 0) return 0;
    float sx = (float)CONTENT_W / bw, sy = (float)CONTENT_H / bh;
    float scale = (sx < sy ? sx : sy) * (float)(zoom > 0 ? zoom : 100) / 100.0f;
    float mw = bw * scale, mh = bh * scale;
    float maxd = mw > mh ? mw : mh;
    if (maxd > 4096.0f) scale *= 4096.0f / maxd;
    return scale;
}

static int render_page_into(App *a, int page, SDL_Texture **tex, int *out_w, int *out_h,
                            int *tex_w, int *tex_h) {
    if (!a->doc) return -1;
    fz_context *ctx = a->mctx;
    fz_page *fpage = NULL;
    fz_device *dev = NULL;
    int ok = -1;
    fz_var(fpage);
    fz_var(dev);
    fz_try(ctx) {
        fpage = fz_load_page(ctx, a->doc, page);
        fz_rect rect = fz_bound_page(ctx, fpage);
        int is_pdf = a->doc_is_pdf;
        fz_irect bbox;
        int pw, ph;
        if (is_pdf) {
            /* PDF de layout fijo: encajar la página en CONTENT_W x CONTENT_H
               preservando el aspecto, centrada sobre fondo blanco (el PDF es
               una página rasterizada; los colores del tema tiñen la UI y el
               marco alrededor de la hoja). */
            float bw = rect.x1 - rect.x0, bh = rect.y1 - rect.y0;
            if (bw <= 0 || bh <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            float scale = pdf_page_scale(rect, a->pdf_zoom);
            if (scale <= 0.0f) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            pw = (int)floorf(bw * scale + 0.5f);
            ph = (int)floorf(bh * scale + 0.5f);
            if (pw < 1) pw = 1;
            if (ph < 1) ph = 1;
            if (a->pdf_zoom <= 100) {
                if (pw > CONTENT_W) pw = CONTENT_W;
                if (ph > CONTENT_H) ph = CONTENT_H;
            }
            bbox = fz_irect_from_rect(fz_make_rect(0, 0, (float)pw, (float)ph));
            if (bbox.x1 - bbox.x0 != pw) pw = bbox.x1 - bbox.x0;
            if (bbox.y1 - bbox.y0 != ph) ph = bbox.y1 - bbox.y0;
        } else {
            bbox = fz_round_rect(rect);
            pw = bbox.x1 - bbox.x0;
            ph = bbox.y1 - bbox.y0;
        }
        if (pw <= 0 || ph <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
        if (!a->page_pix || a->page_pix->w != pw || a->page_pix->h != ph ||
            a->page_pix->x != bbox.x0 || a->page_pix->y != bbox.y0) {
            if (a->page_pix) { fz_drop_pixmap(ctx, a->page_pix); a->page_pix = NULL; }
            /* BGRA de 4 bytes: coincide con SDL_PIXELFORMAT_ARGB8888 en x86 y
               evita la conversión RGB24->RGBA en texturas GLES2/llvmpipe. */
            a->page_pix = fz_new_pixmap_with_bbox(ctx, fz_device_bgr(ctx), bbox, NULL, 1);
        }
        fz_pixmap *pix = a->page_pix;
        fz_clear_pixmap_with_value(ctx, pix, 0xFF);
        fz_matrix page_ctm = fz_identity;
        if (is_pdf) {
            float bw = rect.x1 - rect.x0, bh = rect.y1 - rect.y0;
            float scale = pdf_page_scale(rect, a->pdf_zoom);
            if (scale <= 0.0f) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            fz_matrix m = fz_scale(scale, scale);
            m.e = (float)pw / 2.0f - (rect.x0 + bw / 2.0f) * scale;
            m.f = (float)ph / 2.0f - (rect.y0 + bh / 2.0f) * scale;
            page_ctm = m;
        }
        fz_device *inner = fz_new_draw_device(ctx, fz_identity, pix);
        dev = inner;
        if (is_pdf) dev = pdfjpx_wrap_device(ctx, inner);
        fz_run_page(ctx, fpage, dev, page_ctm, NULL);
        fz_close_device(ctx, dev);
        fz_drop_device(ctx, dev);
        dev = NULL;
        fz_drop_page(ctx, fpage);
        fpage = NULL;

        if (!*tex || *tex_w != pix->w || *tex_h != pix->h) {
            if (*tex) SDL_DestroyTexture(*tex);
            *tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_ARGB8888,
                                     SDL_TEXTUREACCESS_STREAMING, pix->w, pix->h);
            if (!*tex) fz_throw(ctx, FZ_ERROR_GENERIC, "SDL_CreateTexture falló");
            SDL_SetTextureBlendMode(*tex, SDL_BLENDMODE_NONE);
            *tex_w = pix->w;
            *tex_h = pix->h;
        }
        SDL_UpdateTexture(*tex, NULL, pix->samples, pix->stride);
        if (out_w) *out_w = pix->w;
        if (out_h) *out_h = pix->h;
        ok = 0;
    } fz_always(ctx) {
        if (dev) fz_drop_device(ctx, dev);
        if (fpage) fz_drop_page(ctx, fpage);
    } fz_catch(ctx) {
        logmsg("error render página %d: %s", page + 1, fz_caught_message(ctx));
    }
    return ok;
}

static int render_reader_page(App *a) {
    if (!a->doc) return -1;
    clear_page_neighbors(a);
    a->prev_page = -1;
    if (render_page_into(a, a->page, &a->page_tex, &a->page_tex_w, &a->page_tex_h,
                         &a->page_tex_w, &a->page_tex_h) != 0)
        return -1;
    if (a->doc_is_pdf)
        a->page_tex_zoom = a->pdf_zoom > 0 ? a->pdf_zoom : 100;
    return 0;
}

static void flatten_outline_doc(fz_context *ctx, fz_document *doc,
                                fz_outline *o, int depth, OutlineItem *arr,
                                int *count) {
    for (; o && *count < MAX_OUTLINE; o = o->next) {
        if (o->title && o->title[0]) {
            OutlineItem *it = &arr[(*count)++];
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
        if (o->down) flatten_outline_doc(ctx, doc, o->down, depth + 1, arr, count);
    }
}

static int pdf_write_cmd(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static void pdf_child_notify(int fd, char c) {
    for (;;) {
        ssize_t n = write(fd, &c, 1);
        if (n == 1) return;
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

static void pdf_worker_stop(PdfWorker *w) {
    if (w->pid > 0) {
        if (!w->child_reaped) {
            kill(w->pid, SIGKILL);
            int st;
            while (waitpid(w->pid, &st, 0) < 0 && errno == EINTR) {}
        }
        w->child_reaped = 0;
        w->pid = -1;
    }
    if (w->to_child_w > 0) {
        close(w->to_child_w);
        w->to_child_w = -1;
    }
    if (w->from_child_r > 0) {
        if (g_pdf_wake_fd == w->from_child_r) g_pdf_wake_fd = -1;
        close(w->from_child_r);
        w->from_child_r = -1;
    }
    if (w->shm) {
        munmap(w->shm, w->shm_size);
        w->shm = NULL;
        w->shm_size = 0;
    }
    w->path[0] = 0;
    w->job_active = 0;
    w->job_kind = 0;
    w->job_page = -1;
    w->job_zoom = 100;
    w->job_explicit = 0;
}

/* Proceso auxiliar persistente (--pdf-prefetch): recibe "page zoom\n" o
   "outline\n" por pipe, renderiza la página o serializa el outline, y deja
   el resultado en la memoria compartida. No toca SDL ni la UI. */
static int pdf_prefetch_child(const char *path, int shm_fd, int cmd_fd,
                              int wake_fd) {
    void *map = mmap(NULL, PDF_SHM_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED,
                     shm_fd, 0);
    close(shm_fd);
    if (map == MAP_FAILED) {
        close(cmd_fd);
        close(wake_fd);
        return 2;
    }
    PdfShmHeader *hdr = (PdfShmHeader *)map;
    memset(hdr, 0, sizeof *hdr);
    hdr->magic = PDF_SHM_MAGIC;
    fz_context *ctx = fz_new_context(NULL, NULL, 32 << 20);
    if (!ctx) {
        munmap(map, PDF_SHM_TOTAL);
        close(cmd_fd);
        close(wake_fd);
        return 2;
    }
    fz_set_warning_callback(ctx, mupdf_quiet_cb, NULL);
    fz_set_error_callback(ctx, mupdf_quiet_cb, NULL);
    fz_register_document_handlers(ctx);
    fz_install_load_system_font_funcs(ctx, load_system_font, NULL,
                                      load_fallback_font);
    PdfJpxCache jpx_cache;
    memset(&jpx_cache, 0, sizeof jpx_cache);
    fz_set_user_context(ctx, &jpx_cache);
    fz_document *doc = NULL;
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
    } fz_catch(ctx) {
        doc = NULL;
    }
    if (!doc) {
        pdfjpx_cache_clear(ctx, &jpx_cache);
        fz_drop_context(ctx);
        munmap(map, PDF_SHM_TOTAL);
        close(cmd_fd);
        close(wake_fd);
        return 3;
    }
    char cmdbuf[64];
    size_t cmdlen = 0;
    for (;;) {
        char c;
        ssize_t n = read(cmd_fd, &c, 1);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (c != '\n') {
            if (cmdlen + 1 < sizeof cmdbuf) cmdbuf[cmdlen++] = c;
            continue;
        }
        cmdbuf[cmdlen] = 0;
        cmdlen = 0;
        if (strncmp(cmdbuf, "outline", 7) == 0) {
            hdr->kind = 2;
            hdr->ok = 0;
            hdr->len = 0;
            hdr->page = -1;
            hdr->zoom = 0;
            __atomic_store_n(&hdr->done, 0, __ATOMIC_RELEASE);
            OutlineItem *items = calloc(MAX_OUTLINE, sizeof(OutlineItem));
            int nitems = 0;
            if (items) {
                fz_outline *outline = NULL;
                fz_try(ctx) {
                    outline = fz_load_outline(ctx, doc);
                } fz_catch(ctx) {
                    outline = NULL;
                }
                if (outline) {
                    flatten_outline_doc(ctx, doc, outline, 0, items, &nitems);
                    fz_drop_outline(ctx, outline);
                }
                char *obuf = (char *)map + PDF_SHM_OUTLINE_OFF;
                size_t off = 0;
                for (int i = 0; i < nitems; i++) {
                    int wr = snprintf(obuf + off, PDF_SHM_OUTLINE_MAX - off,
                                      "%d\t%d\t%s\n", items[i].page,
                                      items[i].depth, items[i].title);
                    if (wr < 0 || (size_t)wr >= PDF_SHM_OUTLINE_MAX - off) break;
                    off += (size_t)wr;
                }
                if (off < PDF_SHM_OUTLINE_MAX) {
                    obuf[off] = 0;
                    hdr->len = (int)off;
                    hdr->ok = 1;
                }
                free(items);
            }
            __atomic_store_n(&hdr->done, 1, __ATOMIC_RELEASE);
            pdf_child_notify(wake_fd, hdr->ok ? '1' : '0');
            continue;
        }
        int page = 0, zoom = 100;
        if (sscanf(cmdbuf, "%d %d", &page, &zoom) != 2 || page < 0 ||
            zoom < 25 || zoom > PDF_MAX_ZOOM) {
            hdr->kind = 0;
            hdr->ok = 0;
            __atomic_store_n(&hdr->done, 1, __ATOMIC_RELEASE);
            pdf_child_notify(wake_fd, '0');
            continue;
        }
        int ok = 0;
        fz_page *pg = NULL;
        fz_device *dev = NULL;
        fz_pixmap *pix = NULL;
        fz_var(pg);
        fz_var(dev);
        fz_var(pix);
        hdr->kind = 1;
        hdr->ok = 0;
        __atomic_store_n(&hdr->done, 0, __ATOMIC_RELEASE);
        hdr->page = page;
        hdr->zoom = zoom;
        fz_try(ctx) {
            pg = fz_load_page(ctx, doc, page);
            fz_rect rect = fz_bound_page(ctx, pg);
            float bw = rect.x1 - rect.x0, bh = rect.y1 - rect.y0;
            if (bw <= 0 || bh <= 0) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            float scale = pdf_page_scale(rect, zoom);
            if (scale <= 0.0f) fz_throw(ctx, FZ_ERROR_GENERIC, "página vacía");
            int pw = (int)floorf(bw * scale + 0.5f);
            int ph = (int)floorf(bh * scale + 0.5f);
            if (pw < 1) pw = 1;
            if (ph < 1) ph = 1;
            if (zoom <= 100) {
                if (pw > CONTENT_W) pw = CONTENT_W;
                if (ph > CONTENT_H) ph = CONTENT_H;
            }
            fz_irect bbox = fz_irect_from_rect(fz_make_rect(0, 0, (float)pw, (float)ph));
            if (bbox.x1 - bbox.x0 != pw) pw = bbox.x1 - bbox.x0;
            if (bbox.y1 - bbox.y0 != ph) ph = bbox.y1 - bbox.y0;
            if (pw <= 0 || ph <= 0 || pw > PDF_MAX_W || ph > PDF_MAX_H ||
                (size_t)pw * (size_t)ph > PDF_MAX_PIXELS)
                fz_throw(ctx, FZ_ERROR_GENERIC, "página demasiado grande");
            pix = fz_new_pixmap_with_bbox(ctx, fz_device_bgr(ctx), bbox, NULL, 1);
            fz_clear_pixmap_with_value(ctx, pix, 0xFF);
            fz_matrix m = fz_scale(scale, scale);
            m.e = (float)pw / 2.0f - (rect.x0 + bw / 2.0f) * scale;
            m.f = (float)ph / 2.0f - (rect.y0 + bh / 2.0f) * scale;
            fz_device *inner = fz_new_draw_device(ctx, fz_identity, pix);
            dev = inner;
            dev = pdfjpx_wrap_device(ctx, inner);
            fz_run_page(ctx, pg, dev, m, NULL);
            fz_close_device(ctx, dev);
            fz_drop_device(ctx, dev);
            dev = NULL;
            fz_drop_page(ctx, pg);
            pg = NULL;
            if (pix->w != pw || pix->h != ph || pix->n != 4)
                fz_throw(ctx, FZ_ERROR_GENERIC, "pixmap inesperado");
            unsigned char *dst = (unsigned char *)map + PDF_SHM_DATA_OFF;
            for (int y = 0; y < pix->h; y++)
                memcpy(dst + (size_t)y * (size_t)pw * 4,
                       pix->samples + (size_t)y * (size_t)pix->stride,
                       (size_t)pw * 4);
            hdr->w = pw;
            hdr->h = ph;
            hdr->stride = pw * 4;
            hdr->ok = 1;
            ok = 1;
        } fz_always(ctx) {
            if (dev) fz_drop_device(ctx, dev);
            if (pg) fz_drop_page(ctx, pg);
            if (pix) fz_drop_pixmap(ctx, pix);
        } fz_catch(ctx) {
        }
        __atomic_store_n(&hdr->done, 1, __ATOMIC_RELEASE);
        pdf_child_notify(wake_fd, ok ? '1' : '0');
    }
    if (doc) fz_drop_document(ctx, doc);
    pdfjpx_cache_clear(ctx, &jpx_cache);
    fz_drop_context(ctx);
    munmap(map, PDF_SHM_TOTAL);
    close(cmd_fd);
    close(wake_fd);
    return 0;
}

static void pdf_worker_cancel(App *a, int drop_doc) {
    PdfWorker *w = &a->pdf_worker;
    if (w->job_active || drop_doc)
        pdf_worker_stop(w);
    w->failed_page = -1;
    w->failed_path[0] = 0;
}

static SDL_Texture *pdf_shm_to_texture(App *a, PdfShmHeader *hdr, int *out_w, int *out_h) {
    int pw = hdr->w, ph = hdr->h;
    SDL_Texture *tex = a->spare_tex;
    int tw = a->spare_tex_w, th = a->spare_tex_h;
    if (!tex || tw != pw || th != ph) {
        if (tex) SDL_DestroyTexture(tex);
        tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_ARGB8888,
                                SDL_TEXTUREACCESS_STREAMING, pw, ph);
        if (tex) {
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
            tw = pw;
            th = ph;
        } else {
            tw = th = 0;
        }
    }
    unsigned char *samples = (unsigned char *)a->pdf_worker.shm + PDF_SHM_DATA_OFF;
    if (tex && SDL_UpdateTexture(tex, NULL, samples, hdr->stride) == 0) {
        a->spare_tex = NULL;
        a->spare_tex_w = a->spare_tex_h = 0;
        *out_w = pw;
        *out_h = ph;
        return tex;
    }
    if (tex) {
        a->spare_tex = tex;
        a->spare_tex_w = tw;
        a->spare_tex_h = th;
    }
    return NULL;
}

static void pdf_commit_pending(App *a, SDL_Texture *new_tex, int nw, int nh,
                               int target_page, int target_zoom) {
    int old_page = a->page;
    int old_tex_zoom = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
    float center = 0.5f;
    int same_page_zoom = (target_page == old_page);
    if (same_page_zoom) {
        int disp_h = a->page_tex_h;
        if (a->pending_page == old_page && a->pending_zoom != old_tex_zoom)
            disp_h = (int)floorf((float)a->page_tex_h * (float)a->pending_zoom /
                                 (float)old_tex_zoom + 0.5f);
        if (disp_h > CONTENT_H) {
            int sy = a->pdf_scroll_y;
            if (sy < 0) sy = 0;
            if (sy > disp_h - CONTENT_H) sy = disp_h - CONTENT_H;
            center = ((float)sy + (float)CONTENT_H / 2.0f) / (float)disp_h;
        }
    }
    if (target_page != old_page) {
        zoom_cache_clear(a);
        drop_tex(&a->next_tex, &a->next_tex_w, &a->next_tex_h);
        a->next_page = -1;
        a->next_tex_zoom = 100;
        drop_tex(&a->prev_tex, &a->prev_tex_w, &a->prev_tex_h);
        a->prev_page = -1;
        a->prev_tex_zoom = 100;
        if (target_page == old_page + 1) {
            if (a->page_tex) {
                a->prev_tex = a->page_tex;
                a->prev_tex_w = a->page_tex_w;
                a->prev_tex_h = a->page_tex_h;
                a->prev_tex_zoom = old_tex_zoom;
                a->prev_page = old_page;
            }
            a->page_dir = 1;
        } else if (target_page == old_page - 1) {
            if (a->page_tex) {
                a->next_tex = a->page_tex;
                a->next_tex_w = a->page_tex_w;
                a->next_tex_h = a->page_tex_h;
                a->next_tex_zoom = old_tex_zoom;
                a->next_page = old_page;
            }
            a->page_dir = -1;
        } else {
            if (a->page_tex) recycle_tex(a, a->page_tex, a->page_tex_w, a->page_tex_h);
            a->page_dir = target_page > old_page ? 1 : -1;
        }
        a->page_tex = new_tex;
        a->page_tex_w = nw;
        a->page_tex_h = nh;
        a->page_tex_zoom = target_zoom;
        a->page = target_page;
        a->pdf_zoom = target_zoom;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        update_chapter(a);
        save_progress(a);
    } else {
        if (a->page_tex) {
            int os = zoom_slot(old_tex_zoom);
            if (os >= 0) {
                drop_tex(&a->zoom_tex[os], &a->zoom_tex_w[os], &a->zoom_tex_h[os]);
                a->zoom_tex[os] = a->page_tex;
                a->zoom_tex_w[os] = a->page_tex_w;
                a->zoom_tex_h[os] = a->page_tex_h;
                a->zoom_tex_zoom[os] = old_tex_zoom;
            }
        }
        a->page_tex = new_tex;
        a->page_tex_w = nw;
        a->page_tex_h = nh;
        a->page_tex_zoom = target_zoom;
        a->pdf_zoom = target_zoom;
        if (target_zoom <= 100) {
            a->pdf_scroll_y = 0;
        } else {
            int maxy = nh > CONTENT_H ? nh - CONTENT_H : 0;
            int ny = (int)(center * (float)nh - (float)CONTENT_H / 2.0f);
            if (ny < 0) ny = 0;
            if (ny > maxy) ny = maxy;
            a->pdf_scroll_y = ny;
        }
        a->prefetch_waiting = 0;
    }
    a->pending_page = -1;
    a->pending_zoom = target_zoom;
    a->need_redraw = 1;
}

static void pdf_apply_outline_text(App *a, const char *text, int len) {
    a->noutline = 0;
    if (!text || len <= 0) return;
    char *buf = malloc((size_t)len + 1);
    if (!buf) return;
    memcpy(buf, text, (size_t)len);
    buf[len] = 0;
    char *p = buf;
    while (*p && a->noutline < MAX_OUTLINE) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (*p) {
            char *t1 = strchr(p, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            if (t1 && t2) {
                *t1 = 0;
                *t2 = 0;
                OutlineItem *it = &a->outline[a->noutline++];
                it->page = atoi(p);
                it->depth = atoi(t1 + 1);
                snprintf(it->title, sizeof it->title, "%s", t2 + 1);
            }
        }
        if (!e) break;
        p = e + 1;
    }
    free(buf);
}

static void pdf_recover_pending(App *a, const char *why) {
    if (a->pending_page < 0) return;
    int tp = a->pending_page;
    int tz = a->pending_zoom > 0 ? a->pending_zoom : a->pdf_zoom;
    a->pending_page = -1;
    a->pending_zoom = a->pdf_zoom;
    logmsg("pdf: pedido pendiente falló (%s), render de respaldo página %d", why, tp + 1);
    if (a->mode != MODE_READER || !a->doc || !a->doc_is_pdf ||
        tp < 0 || tp >= a->total) {
        a->need_redraw = 1;
        return;
    }
    int old_page = a->page;
    int old_zoom = a->pdf_zoom > 0 ? a->pdf_zoom : 100;
    int old_tex_zoom = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
    if (tz < 100 || tz > PDF_MAX_ZOOM) tz = old_zoom;
    float center = 0.5f;
    if (tp == old_page && a->page_tex && old_tex_zoom > 0) {
        int disp_h = a->page_tex_h;
        if (tz != old_tex_zoom)
            disp_h = (int)floorf((float)a->page_tex_h * (float)tz /
                                 (float)old_tex_zoom + 0.5f);
        if (disp_h > CONTENT_H) {
            int sy = a->pdf_scroll_y;
            if (sy < 0) sy = 0;
            if (sy > disp_h - CONTENT_H) sy = disp_h - CONTENT_H;
            center = ((float)sy + (float)CONTENT_H / 2.0f) / (float)disp_h;
        }
    }
    zoom_cache_clear(a);
    a->pending_zoom = tz;
    if (tp == old_page) {
        a->pdf_zoom = tz;
        a->prefetch_waiting = 0;
        if (render_reader_page(a) == 0) {
            if (tz <= 100) {
                a->pdf_scroll_y = 0;
            } else {
                int h = a->page_tex_h;
                int maxy = h > CONTENT_H ? h - CONTENT_H : 0;
                int ny = (int)(center * (float)h - (float)CONTENT_H / 2.0f);
                if (ny < 0) ny = 0;
                if (ny > maxy) ny = maxy;
                a->pdf_scroll_y = ny;
            }
            save_progress(a);
        } else {
            a->pdf_zoom = old_zoom;
            a->pending_zoom = old_zoom;
            show_notice(a, "Error", "No se pudo renderizar la página.");
        }
    } else {
        a->page = tp;
        a->pdf_zoom = tz;
        a->pdf_scroll_y = 0;
        a->page_dir = tp > old_page ? 1 : -1;
        a->prefetch_waiting = 0;
        update_chapter(a);
        if (render_reader_page(a) == 0) {
            save_progress(a);
        } else {
            a->page = old_page;
            a->pdf_zoom = old_zoom;
            a->pending_zoom = old_zoom;
            update_chapter(a);
            show_notice(a, "Error", "No se pudo renderizar la página.");
        }
    }
    a->need_redraw = 1;
}

static void pdf_worker_poll(App *a) {
    PdfWorker *w = &a->pdf_worker;
    if (!w->job_active) return;
    PdfShmHeader *hdr = w->shm ? (PdfShmHeader *)w->shm : NULL;
    int done = hdr && __atomic_load_n(&hdr->done, __ATOMIC_ACQUIRE);
    if (!done) {
        int gone = 0;
        if (w->child_reaped) {
            gone = 1;
        } else if (w->pid > 0) {
            int st = 0;
            pid_t r = waitpid(w->pid, &st, WNOHANG);
            if (r == w->pid) {
                w->pid = -1;
                gone = 1;
            } else if (r < 0 && errno == ECHILD) {
                w->pid = -1;
                gone = 1;
            } else if (r < 0 && errno != EINTR) {
                gone = 1;
            }
        } else {
            gone = 1;
        }
        if (!gone) return;
        int kind = w->job_kind;
        int rp = w->job_page;
        int was_explicit = w->job_explicit;
        char rpath[1024];
        snprintf(rpath, sizeof rpath, "%s", w->path);
        pdf_worker_stop(w);
        if (kind == 2) {
            a->outline_pending = 0;
            load_outline(a);
            update_chapter(a);
            a->need_redraw = 1;
        } else if (was_explicit && a->pending_page >= 0) {
            pdf_recover_pending(a, "el auxiliar terminó");
        } else if (rp >= 0) {
            w->failed_page = rp;
            snprintf(w->failed_path, sizeof w->failed_path, "%s", rpath);
        }
        return;
    }
    int jk = w->job_kind;
    int was_explicit = w->job_explicit;
    int req_page = w->job_page;
    int req_zoom = w->job_zoom;
    char rpath[1024];
    snprintf(rpath, sizeof rpath, "%s", w->path);
    int kind = (hdr && hdr->magic == PDF_SHM_MAGIC && hdr->kind == jk) ? hdr->kind : 0;
    if (kind == 0) {
        /* Respuesta corrupta o de tipo inesperado: descartar al auxiliar. */
        pdf_worker_stop(w);
        if (jk == 2) {
            a->outline_pending = 0;
            load_outline(a);
            update_chapter(a);
            a->need_redraw = 1;
        } else if (was_explicit && a->pending_page >= 0) {
            pdf_recover_pending(a, "respuesta inválida del auxiliar");
        } else if (req_page >= 0) {
            w->failed_page = req_page;
            snprintf(w->failed_path, sizeof w->failed_path, "%s", rpath);
        }
        return;
    }
    if (kind == 2) {
        if (jk == 2 && hdr->ok && hdr->len >= 0 &&
            (size_t)hdr->len <= PDF_SHM_OUTLINE_MAX) {
            pdf_apply_outline_text(a, (const char *)w->shm + PDF_SHM_OUTLINE_OFF, hdr->len);
            a->outline_pending = 0;
            a->outline_loaded = 1;
            if (a->cur_book >= 0 && a->cur_book < a->nbooks)
                save_outline_cache(a, a->books[a->cur_book].id);
            update_chapter(a);
            a->need_redraw = 1;
        } else {
            a->outline_pending = 0;
            load_outline(a);
            update_chapter(a);
            a->need_redraw = 1;
        }
    } else if (kind == 1) {
        int hdr_ok = hdr->ok && hdr->w > 0 && hdr->h > 0 &&
                     hdr->w <= PDF_MAX_W && hdr->h <= PDF_MAX_H &&
                     hdr->stride == hdr->w * 4 &&
                     hdr->page == req_page && hdr->zoom == req_zoom &&
                     hdr->zoom >= 25 && hdr->zoom <= PDF_MAX_ZOOM &&
                     (size_t)hdr->w * (size_t)hdr->h <= PDF_MAX_PIXELS;
        if (was_explicit) {
            int apply = hdr_ok && a->mode == MODE_READER && a->doc &&
                        a->doc_is_pdf && a->pending_page >= 0 &&
                        hdr->page == a->pending_page &&
                        hdr->zoom == a->pending_zoom &&
                        hdr->page >= 0 && hdr->page < a->total;
            if (apply) {
                int nw = 0, nh = 0;
                SDL_Texture *tex = pdf_shm_to_texture(a, hdr, &nw, &nh);
                if (tex) {
                    pdf_commit_pending(a, tex, nw, nh, hdr->page, hdr->zoom);
                    w->failed_page = -1;
                    w->failed_path[0] = 0;
                } else {
                    pdf_recover_pending(a, "no se pudo subir la textura");
                }
            } else {
                pdf_recover_pending(a, "resultado no coincide con el pedido");
            }
        } else {
            int want = -1;
            if (a->mode == MODE_READER && a->doc && a->doc_is_pdf &&
                a->pdf_zoom <= 100 && a->pending_page < 0) {
                want = a->page_dir >= 0 ? a->page + 1 : a->page - 1;
                if (want < 0 || want >= a->total) want = -1;
            }
            if (hdr_ok && want >= 0 && hdr->page == want && hdr->zoom == 100) {
                int nw = 0, nh = 0;
                SDL_Texture *tex = pdf_shm_to_texture(a, hdr, &nw, &nh);
                if (tex) {
                    if (a->page_dir >= 0) {
                        drop_tex(&a->next_tex, &a->next_tex_w, &a->next_tex_h);
                        a->next_tex = tex;
                        a->next_tex_w = nw;
                        a->next_tex_h = nh;
                        a->next_tex_zoom = 100;
                        a->next_page = hdr->page;
                    } else {
                        drop_tex(&a->prev_tex, &a->prev_tex_w, &a->prev_tex_h);
                        a->prev_tex = tex;
                        a->prev_tex_w = nw;
                        a->prev_tex_h = nh;
                        a->prev_tex_zoom = 100;
                        a->prev_page = hdr->page;
                    }
                }
            }
            if (hdr_ok) {
                w->failed_page = -1;
                w->failed_path[0] = 0;
            } else {
                w->failed_page = req_page;
                snprintf(w->failed_path, sizeof w->failed_path, "%s", rpath);
            }
        }
    }
    if (hdr) __atomic_store_n(&hdr->done, 0, __ATOMIC_RELEASE);
    char tmp[32];
    while (read(w->from_child_r, tmp, sizeof tmp) > 0) {}
    w->job_active = 0;
    w->job_kind = 0;
    w->job_page = -1;
    w->job_explicit = 0;
    if (w->child_reaped) {
        pdf_worker_stop(w);
    }
}

static int pdf_worker_spawn(App *a, const char *src) {
    PdfWorker *w = &a->pdf_worker;
    int sfd = memfd_create("notbook-pdf", 0);
    if (sfd < 0) return -1;
    if (ftruncate(sfd, (off_t)PDF_SHM_TOTAL) != 0) {
        close(sfd);
        return -1;
    }
    void *map = mmap(NULL, PDF_SHM_TOTAL, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (map == MAP_FAILED) {
        close(sfd);
        return -1;
    }
    int cmd[2], res[2];
    if (pipe(cmd) != 0) {
        munmap(map, PDF_SHM_TOTAL);
        close(sfd);
        return -1;
    }
    if (pipe(res) != 0) {
        close(cmd[0]); close(cmd[1]);
        munmap(map, PDF_SHM_TOTAL);
        close(sfd);
        return -1;
    }
    fcntl(cmd[1], F_SETFD, FD_CLOEXEC);
    fcntl(cmd[1], F_SETFL, O_NONBLOCK);
    fcntl(res[0], F_SETFD, FD_CLOEXEC);
    fcntl(res[0], F_SETFL, O_NONBLOCK);
    char shm_s[16], cmd_s[16], wake_s[16];
    snprintf(shm_s, sizeof shm_s, "%d", sfd);
    snprintf(cmd_s, sizeof cmd_s, "%d", cmd[0]);
    snprintf(wake_s, sizeof wake_s, "%d", res[1]);
    char *args[7];
    args[0] = (char *)"notbook";
    args[1] = (char *)"--pdf-prefetch";
    args[2] = (char *)src;
    args[3] = shm_s;
    args[4] = cmd_s;
    args[5] = wake_s;
    args[6] = NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(cmd[0]); close(cmd[1]); close(res[0]); close(res[1]);
        munmap(map, PDF_SHM_TOTAL);
        close(sfd);
        return -1;
    }
    if (pid == 0) {
        close(cmd[1]);
        close(res[0]);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() == 1) _exit(127);
        execv("/proc/self/exe", args);
        _exit(127);
    }
    close(cmd[0]);
    close(res[1]);
    close(sfd);
    w->pid = pid;
    w->to_child_w = cmd[1];
    w->from_child_r = res[0];
    w->shm = map;
    w->shm_size = PDF_SHM_TOTAL;
    snprintf(w->path, sizeof w->path, "%s", src);
    w->job_active = 0;
    w->job_kind = 0;
    w->job_page = -1;
    w->job_zoom = 100;
    w->job_explicit = 0;
    w->child_reaped = 0;
    g_pdf_wake_fd = w->from_child_r;
    return 0;
}

static void pdf_worker_ignore_sigpipe(void) {
    static int ignored = 0;
    if (!ignored) {
        signal(SIGPIPE, SIG_IGN);
        ignored = 1;
    }
}

/* Verifica que el auxiliar ocioso siga vivo, lo lanza si hace falta y
   devuelve 0 si está listo para recibir un comando. */
static int pdf_worker_ensure(App *a, const char *src) {
    PdfWorker *w = &a->pdf_worker;
    pdf_worker_ignore_sigpipe();
    if (w->pid > 0 && !w->job_active) {
        if (w->child_reaped) {
            pdf_worker_stop(w);
        } else {
            int st = 0;
            pid_t r = waitpid(w->pid, &st, WNOHANG);
            if (r == w->pid) {
                w->pid = -1;
                pdf_worker_stop(w);
            } else if (r < 0 && errno == ECHILD) {
                w->pid = -1;
                pdf_worker_stop(w);
            }
        }
    }
    if (w->pid > 0 && strcmp(w->path, src) != 0) pdf_worker_stop(w);
    if (w->pid <= 0) {
        if (pdf_worker_spawn(a, src) != 0) return -1;
    }
    return 0;
}

static int pdf_worker_request_page(App *a, int page, int zoom, int explicit) {
    if (!a->doc || !a->doc_is_pdf || a->cur_book < 0 || a->cur_book >= a->nbooks) return -1;
    PdfWorker *w = &a->pdf_worker;
    const char *src = book_src_path(&a->books[a->cur_book]);
    if (w->job_active) {
        if (w->job_kind == 1 && w->job_page == page && w->job_zoom == zoom &&
            strcmp(w->path, src) == 0) {
            if (explicit) w->job_explicit = 1;
            return 0;
        }
        if (!explicit) return -1;
        pdf_worker_stop(w);
    }
    if (!explicit && w->failed_page == page &&
        strcmp(w->failed_path, src) == 0)
        return -1;
    if (pdf_worker_ensure(a, src) != 0) {
        if (!explicit) {
            w->failed_page = page;
            snprintf(w->failed_path, sizeof w->failed_path, "%s", src);
        }
        return -1;
    }
    PdfShmHeader *hdr = (PdfShmHeader *)w->shm;
    hdr->kind = 1;
    hdr->ok = 0;
    hdr->page = page;
    hdr->zoom = zoom;
    hdr->w = hdr->h = hdr->stride = 0;
    __atomic_store_n(&hdr->done, 0, __ATOMIC_RELEASE);
    char buf[64];
    int len = snprintf(buf, sizeof buf, "%d %d\n", page, zoom);
    if (pdf_write_cmd(w->to_child_w, buf, (size_t)len) != 0) {
        pdf_worker_stop(w);
        if (!explicit) {
            w->failed_page = page;
            snprintf(w->failed_path, sizeof w->failed_path, "%s", src);
        }
        return -1;
    }
    if (explicit) {
        w->failed_page = -1;
        w->failed_path[0] = 0;
    }
    w->job_active = 1;
    w->job_kind = 1;
    w->job_page = page;
    w->job_zoom = zoom;
    w->job_explicit = explicit ? 1 : 0;
    return 0;
}

/* Devuelve 0 si el pedido quedó enviado o ya está en curso; 1 si el auxiliar
   está ocupado con otra cosa (reintentar luego); -1 si falló. */
static int pdf_worker_request_outline(App *a) {
    if (!a->doc || !a->doc_is_pdf || a->cur_book < 0 || a->cur_book >= a->nbooks) return -1;
    PdfWorker *w = &a->pdf_worker;
    const char *src = book_src_path(&a->books[a->cur_book]);
    if (w->job_active) {
        if (w->job_kind == 2 && strcmp(w->path, src) == 0) return 0;
        return 1;
    }
    if (pdf_worker_ensure(a, src) != 0) return -1;
    PdfShmHeader *hdr = (PdfShmHeader *)w->shm;
    hdr->kind = 2;
    hdr->ok = 0;
    hdr->len = 0;
    hdr->page = -1;
    hdr->zoom = 0;
    __atomic_store_n(&hdr->done, 0, __ATOMIC_RELEASE);
    char buf[32];
    int len = snprintf(buf, sizeof buf, "outline\n");
    if (pdf_write_cmd(w->to_child_w, buf, (size_t)len) != 0) {
        pdf_worker_stop(w);
        return -1;
    }
    w->job_active = 1;
    w->job_kind = 2;
    w->job_page = -1;
    w->job_zoom = 0;
    w->job_explicit = 0;
    return 0;
}

static void pdf_worker_shutdown(App *a) {
    pdf_worker_cancel(a, 1);
}

static void prefetch_neighbor(App *a) {
    if (a->mode != MODE_READER || !a->doc) return;
    /* Con zoom el pixmap es más grande y el vecino no se ve en pantalla:
       no gastar CPU ni memoria pre-renderizándolo. */
    if (a->doc_is_pdf && a->pdf_zoom > 100) return;
    if (a->page_dir >= 0) {
        int p = a->page + 1;
        if (p >= a->total) return;
        if (a->next_tex && a->next_page == p) return;
        drop_tex(&a->next_tex, &a->next_tex_w, &a->next_tex_h);
        a->next_page = -1;
        if (render_page_into(a, p, &a->spare_tex, &a->spare_tex_w, &a->spare_tex_h,
                             &a->spare_tex_w, &a->spare_tex_h) == 0) {
            a->next_tex = a->spare_tex;
            a->next_tex_w = a->spare_tex_w;
            a->next_tex_h = a->spare_tex_h;
            a->next_page = p;
            a->next_tex_zoom = a->pdf_zoom > 0 ? a->pdf_zoom : 100;
            a->spare_tex = NULL;
            a->spare_tex_w = a->spare_tex_h = 0;
        }
    } else {
        int p = a->page - 1;
        if (p < 0) return;
        if (a->prev_tex && a->prev_page == p) return;
        drop_tex(&a->prev_tex, &a->prev_tex_w, &a->prev_tex_h);
        a->prev_page = -1;
        if (render_page_into(a, p, &a->spare_tex, &a->spare_tex_w, &a->spare_tex_h,
                             &a->spare_tex_w, &a->spare_tex_h) == 0) {
            a->prev_tex = a->spare_tex;
            a->prev_tex_w = a->spare_tex_w;
            a->prev_tex_h = a->spare_tex_h;
            a->prev_page = p;
            a->prev_tex_zoom = a->pdf_zoom > 0 ? a->pdf_zoom : 100;
            a->spare_tex = NULL;
            a->spare_tex_w = a->spare_tex_h = 0;
        }
    }
}

/* true si el pasaje entre dos páginas cruza de capítulo (implica maquetar un
   capítulo nuevo en EPUB y puede tardar en el N270). */
static int pages_cross_chapter(App *a, int p1, int p2) {
    if (!a->doc || a->doc_is_pdf) return 0;
    int cross = 0;
    fz_try(a->mctx) {
        fz_location l1 = fz_location_from_page_number(a->mctx, a->doc, p1);
        fz_location l2 = fz_location_from_page_number(a->mctx, a->doc, p2);
        cross = (l1.chapter != l2.chapter);
    } fz_catch(a->mctx) {
        cross = 0;
    }
    return cross;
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
    if (a->wifi_physical_off) {
        show_osd(a, "WiFi apagado por el botón físico");
        a->need_redraw = 1;
        return;
    }
    a->wifi_was_active = wifi_is_active();
    load_saved_wifi(a);
    int was_active = a->wifi_was_active;
    int autoconnect_ok = -1;
    a->wifi_searching = 1;
    snprintf(a->modal_title, sizeof a->modal_title, "Redes WiFi");
    if (!was_active && a->nsaved_wifi > 0)
        snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y conectando…");
    else
        snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y buscando redes…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);

    /* Si la WiFi estaba apagada (W para prenderla), intentar primero las
       redes guardadas; luego escanear para permitir desconectar/elegir otra. */
    if (!was_active && a->nsaved_wifi > 0) {
        setenv("NOTBOOK_WIFI_PERSIST", "1", 1);
        int cst = system(WIFI_BIN " connect > " RUN_DIR "/wifi-connect.log 2>&1");
        unsetenv("NOTBOOK_WIFI_PERSIST");
        if (cst != -1 && WIFEXITED(cst) && WEXITSTATUS(cst) == 0)
            autoconnect_ok = 0;
        snprintf(a->modal_body, sizeof a->modal_body, "Buscando redes…");
        if (a->modal == MODAL_SYNC) present_current(a, 1);
    }

    char cmd[256];
    snprintf(cmd, sizeof cmd, "%s scan > %s/wifi-scan.txt 2>/dev/null", WIFI_BIN, RUN_DIR);
    int st = system(cmd);
    (void)st;
    a->wifi_searching = 0;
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
    if (autoconnect_ok == 0) timesync_try(a);
    a->modal = MODAL_WIFI_LIST;
    a->need_redraw = 1;
}

static void wifi_modal_close(App *a, int save_and_connect_hint) {
    /* W enciende el WiFi y queda encendido; se apaga sólo con "Apagar WiFi". */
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
    a->wifi_searching = 1;
    snprintf(a->modal_title, sizeof a->modal_title, "Conectando WiFi");
    snprintf(a->modal_body, sizeof a->modal_body, "Probando conexión a «%s»…", ssid);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);
    /* El SSID viaja por entorno para no depender del quoting del shell. */
    setenv("NOTBOOK_WIFI_SSID", ssid, 1);
    int st = system(WIFI_BIN " connect > " RUN_DIR "/wifi-connect.log 2>&1");
    unsetenv("NOTBOOK_WIFI_SSID");
    a->wifi_searching = 0;
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    a->modal = MODAL_NONE;
    if (rc == 0) {
        update_power_state(a, 1);
        timesync_try(a);
        char body[512];
        if (a->net_ip[0])
            snprintf(body, sizeof body,
                     "Conectado a «%s» · IP %s\nWiFi encendido · SMB \\\\%s\\books",
                     ssid, a->net_ip, a->net_ip);
        else
            snprintf(body, sizeof body,
                     "Conectado a «%s». WiFi encendido (sin IP visible todavía).", ssid);
        show_notice(a, "WiFi conectado", body);
    } else {
        system(WIFI_BIN " disconnect >/dev/null 2>&1");
        update_power_state(a, 1);
        show_notice(a, "No se pudo conectar",
                    "No se asoció o no obtuvo IP. Revisá la contraseña y el alcance de la red; probá de nuevo con W.");
    }
    a->need_redraw = 1;
}

/* El botón/slide físico encendió la radio: confirmar en la UI que se está
   prendiendo/buscando y reconectar a las redes guardadas. */
static void wifi_button_on(App *a) {
    if (a->suspending) return;
    if (a->modal != MODAL_NONE) return;
    a->wifi_searching = 1;
    snprintf(a->modal_title, sizeof a->modal_title, "Redes WiFi");
    snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y buscando redes…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);
    setenv("NOTBOOK_WIFI_PERSIST", "1", 1);
    int st = system(WIFI_BIN " connect > " RUN_DIR "/wifi-connect.log 2>&1");
    unsetenv("NOTBOOK_WIFI_PERSIST");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    a->wifi_searching = 0;
    a->modal = MODAL_NONE;
    load_saved_wifi(a);
    update_power_state(a, 1);
    if (rc == 0) {
        timesync_try(a);
        if (a->wifi_ssid[0]) show_osd(a, "WiFi conectado: %.70s", a->wifi_ssid);
        else show_osd(a, "WiFi conectado");
    } else if (a->nsaved_wifi > 0) {
        show_osd(a, "WiFi sin conexión; reintentando…");
    } else {
        show_notice(a, "Redes WiFi",
                    "WiFi encendido, pero no se encontró una red guardada. Usá W para elegir una red.");
    }
    a->need_redraw = 1;
}

/* El botón físico apagó la radio. Se re-habilita el hardware para poder
   mostrar LED ámbar/rojo y se apaga la WiFi por software (sin asociación). */
static void wifi_physical_off(App *a) {
    if (a->suspending) return;
    if (wifi_hw_override_on() != 0)
        logmsg("wifi: no pude re-habilitar WLAD/EC para el LED");
    for (int i = 0; i < 60; i++) {
        if (!wifi_hard_blocked_now()) break;
        usleep(50000);
    }
    system(WIFI_BIN " off >/dev/null 2>&1");
    a->wifi_physical_off = 1;
    a->wifi_button_pending = 0;
    a->wifi_searching = 0;
    if (a->modal == MODAL_WIFI_LIST || a->modal == MODAL_WIFI_PASS ||
        a->modal == MODAL_WIFI_SAVED)
        a->modal = MODAL_NONE;
    update_power_state(a, 1);
    show_osd(a, "WiFi apagado (botón físico)");
    a->need_redraw = 1;
}

/* Arranque (con AC o batería): conecta las redes guardadas y mantiene la
   radio encendida. Si la red no está disponible, wpa_supplicant/udhcpc
   quedan reintentando en segundo plano (LED parpadea) y no se abre el
   selector por encima de la lectura; sólo se abre W si no hay redes. */
static void wifi_boot_connect(App *a) {
    if (a->wifi_physical_off) return;
    a->wifi_searching = 1;
    snprintf(a->modal_title, sizeof a->modal_title, "Redes WiFi");
    snprintf(a->modal_body, sizeof a->modal_body, "Conectando WiFi…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);
    setenv("NOTBOOK_WIFI_PERSIST", "1", 1);
    int st = system(WIFI_BIN " connect > " RUN_DIR "/wifi-connect.log 2>&1");
    unsetenv("NOTBOOK_WIFI_PERSIST");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    a->wifi_searching = 0;
    a->modal = MODAL_NONE;
    load_saved_wifi(a);
    update_power_state(a, 1);
    if (rc == 0) {
        timesync_try(a);
        if (a->wifi_ssid[0]) show_osd(a, "WiFi conectado: %.70s", a->wifi_ssid);
        else show_osd(a, "WiFi conectado");
        a->need_redraw = 1;
    } else if (a->nsaved_wifi > 0) {
        logmsg("wifi: red no disponible al arranque; reintentando en segundo plano");
        show_osd(a, "WiFi sin conexión; reintentando…");
        a->need_redraw = 1;
    } else {
        logmsg("wifi: sin redes guardadas al arranque; abro selector W");
        wifi_scan_and_show(a);
    }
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

static void load_outline(App *a);
static void ensure_accel_saved(App *a, fz_document *doc, const char *id);
static void update_chapter(App *a);

static void open_book(App *a, int book_index) {
    if (book_index < 0 || book_index >= a->nbooks) return;
    Book *b = &a->books[book_index];
    char err[256] = "";
    fz_document *doc = doc_cache_take(a, b);
    int from_cache = (doc != NULL);
    int cached_outline_loaded = from_cache ? a->outline_loaded : 0;
    if (!doc) doc = open_layout_doc(a, b, err, sizeof err);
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
            if (b->is_pdf) {
                /* PDF de layout fijo: la página guardada no depende de
                   fuente/interlineado/tema. */
                page = b->page;
            } else if (b->layout_ver == LAYOUT_VERSION && b->layout_fs == a->font_size &&
                       b->layout_lh == a->line_height && b->total > 0) {
                /* Mismo layout que cuando se guardó: la página guardada es
                   válida y evitamos el lookup_bookmark (que forzaría el
                   layout de todos los capítulos). */
                page = b->page;
            } else {
                /* Layout distinto: preservar el bookmark layout-independiente. */
                fz_location loc = fz_lookup_bookmark(ctx, doc, (fz_bookmark)b->bookmark);
                int pg = fz_page_number_from_location(ctx, doc, loc);
                if (pg >= 0 && pg < total) page = pg;
                else page = b->page;
            }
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
    a->doc_is_pdf = b->is_pdf;
    a->cur_book = book_index;
    b->is_new = 0; /* al abrirlo pasa al grupo de leídos/leyendo */
    a->doc_fs = a->font_size;
    a->doc_lh = a->line_height;
    a->total = total;
    a->page = page;
    a->pdf_zoom = 100;
    a->pdf_scroll_y = 0;
    a->pending_page = -1;
    a->pending_zoom = 100;
    a->page_tex_zoom = 100;
    a->next_tex_zoom = 100;
    a->prev_tex_zoom = 100;
    a->mode = MODE_READER;
    a->page_dir = 1;
    a->prefetch_waiting = 0;
    a->search_active = 0;
    snprintf(a->last_id, sizeof a->last_id, "%s", b->id);
    write_atomic(LAST_FILE, b->id, strlen(b->id));
    a->osd[0] = 0;
    if (!from_cache) {
        if (b->is_pdf) {
            /* El outline de un PDF puede tardar cientos de ms (p. ej. 400
               entradas): mostrarlo primero y cargarlo en reposo tras el
               primer frame para no retrasar la primera página usable. */
            a->noutline = 0;
            a->outline_loaded = 0;
            a->outline_pending = 1;
            a->outline_at = SDL_GetTicks() + 250;
        } else {
            a->outline_pending = 0;
            load_outline(a);
            ensure_accel_saved(a, doc, b->id);
        }
    } else if (b->is_pdf && !cached_outline_loaded) {
        a->outline_loaded = 0;
        a->outline_pending = 1;
        a->outline_at = SDL_GetTicks() + 250;
    } else {
        a->outline_loaded = cached_outline_loaded;
        a->outline_pending = 0;
    }
    update_chapter(a);
    if (b->is_pdf && pdf_async_available(a) &&
        pdf_worker_request_page(a, page, 100, 1) == 0) {
        a->pending_page = page;
        a->pending_zoom = 100;
        a->page_tex_zoom = 100;
    } else {
        a->pending_page = -1;
        render_reader_page(a);
        save_progress(a);
    }
    if (!from_cache) {
        snprintf(a->warm_path, sizeof a->warm_path, "%s", book_src_path(b));
        a->warm_pending = 1;
    }
    a->need_redraw = 1;
}

static void show_busy(App *a, const char *title, const char *body) {
    snprintf(a->modal_title, sizeof a->modal_title, "%s", title);
    snprintf(a->modal_body, sizeof a->modal_body, "%s", body);
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);
}

static void clear_busy(App *a) {
    if (a->modal == MODAL_SYNC) {
        a->modal = MODAL_NONE;
        a->need_redraw = 1;
    }
}

static void open_book_feedback(App *a, int book_index, const char *title) {
    if (book_index < 0 || book_index >= a->nbooks) return;
    show_busy(a, title ? title : "Abriendo libro", a->books[book_index].title);
    open_book(a, book_index);
    clear_busy(a);
}

static int pdf_async_available(App *a) {
    return a && a->doc && a->doc_is_pdf && !a->snapshot && g_ninput_fds > 0;
}

static int pdf_display_zoom(App *a) {
    if (a->pending_page == a->page && a->pending_zoom > 0)
        return a->pending_zoom;
    return a->pdf_zoom > 0 ? a->pdf_zoom : 100;
}

static int pdf_display_h(App *a) {
    if (a->page_tex_h <= 0) return 0;
    int tex_zoom = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
    int dz = pdf_display_zoom(a);
    if (dz == tex_zoom) return a->page_tex_h;
    return (int)floorf((float)a->page_tex_h * (float)dz / (float)tex_zoom + 0.5f);
}

static int pdf_try_async_render(App *a, int page, int zoom) {
    if (!pdf_async_available(a)) return 0;
    if (page < 0 || page >= a->total) return 0;
    if (pdf_worker_request_page(a, page, zoom, 1) != 0) return 0;
    a->pending_page = page;
    a->pending_zoom = zoom;
    a->prefetch_waiting = 0;
    a->need_redraw = 1;
    return 1;
}

static void reader_goto(App *a, int page) {
    if (!a->doc || a->total <= 0) return;
    if (page < 0) page = 0;
    if (page >= a->total) page = a->total - 1;
    if (!a->doc_is_pdf) {
        if (page == a->page) return;
        a->page = page;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        update_chapter(a);
        render_reader_page(a);
        save_progress(a);
        a->need_redraw = 1;
        return;
    }
    if (page == a->page) {
        if (a->pending_page >= 0) {
            pdf_worker_cancel(a, 0);
            a->pending_page = -1;
            a->pending_zoom = a->pdf_zoom;
            a->pdf_scroll_y = 0;
            a->need_redraw = 1;
        }
        return;
    }
    if (a->pending_page >= 0 && a->pending_page == page &&
        a->pending_zoom == a->pdf_zoom)
        return;
    if (pdf_try_async_render(a, page, a->pdf_zoom)) return;
    pdf_worker_cancel(a, 0);
    zoom_cache_clear(a);
    a->pending_page = -1;
    a->pending_zoom = a->pdf_zoom;
    a->page = page;
    a->pdf_scroll_y = 0;
    a->prefetch_waiting = 0;
    update_chapter(a);
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void flatten_outline(App *a, fz_outline *o, int depth) {
    flatten_outline_doc(a->mctx, a->doc, o, depth, a->outline, &a->noutline);
}

static int load_outline_cache(App *a, const char *id) {
    char sig[32], name[160], path[1200];
    outline_sig(a, sig, sizeof sig);
    cache_file_name(id, sig, "outline", name, sizeof name);
    if (find_cache_file(name, path, sizeof path) != 0) return 0;
    size_t len = 0;
    char *buf = read_whole_file(path, &len);
    if (!buf) return 0;
    char *nl = strchr(buf, '\n');
    if (!nl || strncmp(buf, sig, (size_t)(nl - buf)) != 0 || (size_t)(nl - buf) != strlen(sig)) {
        free(buf);
        return 0;
    }
    a->noutline = 0;
    char *p = nl + 1;
    while (*p && a->noutline < MAX_OUTLINE) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        if (*p) {
            char *t1 = strchr(p, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            if (t1 && t2) {
                *t1 = 0;
                *t2 = 0;
                OutlineItem *it = &a->outline[a->noutline++];
                it->page = atoi(p);
                it->depth = atoi(t1 + 1);
                snprintf(it->title, sizeof it->title, "%s", t2 + 1);
            }
        }
        if (!e) break;
        p = e + 1;
    }
    free(buf);
    return 1;
}

static void save_outline_cache(App *a, const char *id) {
    char sig[32], name[160], path[1200];
    outline_sig(a, sig, sizeof sig);
    cache_file_name(id, sig, "outline", name, sizeof name);
    snprintf(path, sizeof path, "%s/%s", CACHE_DIR, name);
    size_t cap = 64 + (size_t)(a->noutline + 1) * 260;
    char *buf = malloc(cap);
    if (!buf) return;
    size_t off = (size_t)snprintf(buf, cap, "%s\n", sig);
    for (int i = 0; i < a->noutline; i++) {
        OutlineItem *it = &a->outline[i];
        int n = snprintf(buf + off, cap - off, "%d\t%d\t%s\n", it->page, it->depth, it->title);
        if (n < 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
    }
    write_atomic(path, buf, off);
    free(buf);
}

static void load_outline(App *a) {
    a->noutline = 0;
    if (!a->doc) return;
    const char *id = NULL;
    if (a->cur_book >= 0 && a->cur_book < a->nbooks) id = a->books[a->cur_book].id;
    if (id && load_outline_cache(a, id)) {
        a->outline_loaded = 1;
        return;
    }
    fz_outline *outline = NULL;
    fz_try(a->mctx) {
        outline = fz_load_outline(a->mctx, a->doc);
    } fz_catch(a->mctx) {
        outline = NULL;
    }
    if (outline) {
        flatten_outline(a, outline, 0);
        fz_drop_outline(a->mctx, outline);
    }
    if (id) save_outline_cache(a, id);
    a->outline_loaded = 1;
}

static void ensure_accel_saved(App *a, fz_document *doc, const char *id) {
    if (!doc || !id || a->doc_is_pdf) return;
    char sig[32], name[160], existing[1200];
    accel_sig(a, sig, sizeof sig);
    cache_file_name(id, sig, "accel", name, sizeof name);
    if (find_cache_file(name, existing, sizeof existing) == 0) return;
    if (!fz_document_supports_accelerator(a->mctx, doc)) return;
    char path[1200], tmp[1220];
    snprintf(path, sizeof path, "%s/%s", CACHE_DIR, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    fz_try(a->mctx) {
        fz_save_accelerator(a->mctx, doc, tmp);
        if (rename(tmp, path) == 0) mark_dirty_path(path);
        else unlink(tmp);
    } fz_catch(a->mctx) {
        unlink(tmp);
    }
}

static void update_chapter(App *a) {
    char best[200] = "";
    for (int i = 0; i < a->noutline; i++) {
        if (a->outline[i].page <= a->page)
            snprintf(best, sizeof best, "%s", a->outline[i].title);
    }
    snprintf(a->chapter, sizeof a->chapter, "%s", best);
}

static void open_chapter_list(App *a) {
    if (!a->doc || a->mode != MODE_READER) return;
    if (a->outline_pending) {
        a->outline_pending = 0;
        if (a->pdf_worker.job_active && a->pdf_worker.job_kind == 2)
            pdf_worker_cancel(a, 0);
    }
    if (a->noutline == 0) {
        load_outline(a);
        update_chapter(a);
    }
    a->outline_sel = 0;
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

static void reader_adjust_discard(App *a) {
    a->adjust_pending = 0;
    a->adjust_last_kind = ADJUST_NONE;
    a->adjust_deadline_ms = 0;
    a->pending_font_size = a->font_size;
    a->pending_line_height = a->line_height;
}

static void apply_pending_adjust(App *a) {
    if (!a->adjust_pending) return;
    int target_fs = a->pending_font_size;
    int target_lh = a->pending_line_height;
    int kind = a->adjust_last_kind;
    a->adjust_pending = 0;
    a->adjust_last_kind = ADJUST_NONE;
    a->adjust_deadline_ms = 0;
    if (a->mode != MODE_READER || !a->doc || a->doc_is_pdf) return;
    if (target_fs == a->font_size && target_lh == a->line_height) return;
    char b[32];
    if (kind == ADJUST_LINE_HEIGHT) {
        snprintf(b, sizeof b, "%.2f", (double)target_lh / 100.0);
        show_busy(a, "Cambiando interlineado", b);
    } else {
        snprintf(b, sizeof b, "%d px", target_fs);
        show_busy(a, "Cambiando tamaño de texto", b);
    }
    a->font_size = target_fs;
    a->line_height = target_lh;
    save_settings(a);
    reader_relayout(a);
    clear_busy(a);
    if (kind == ADJUST_LINE_HEIGHT)
        show_osd(a, "Interlineado %.2f", (double)a->line_height / 100.0);
    else
        show_osd(a, "Texto %d", a->font_size);
}

static int is_reader_adjust_key(SDL_Keycode k) {
    return k == SDLK_l || k == SDLK_COMMA || k == SDLK_PERIOD;
}

static void adjust_font_size(App *a, int delta) {
    if (a->mode != MODE_READER || !a->doc) return;
    if (a->doc_is_pdf) { show_osd(a, "PDF: tamaño fijo"); return; }
    int base = a->adjust_pending ? a->pending_font_size : a->font_size;
    int ns = base + delta;
    if (ns < 10) ns = 10;
    if (ns > 28) ns = 28;
    if (ns == base) {
        show_osd(a, "Texto %d", base);
        return;
    }
    if (!a->adjust_pending) {
        a->pending_font_size = a->font_size;
        a->pending_line_height = a->line_height;
    }
    a->pending_font_size = ns;
    a->adjust_last_kind = ADJUST_FONT_SIZE;
    if (a->pending_font_size == a->font_size &&
        a->pending_line_height == a->line_height) {
        a->adjust_pending = 0;
        a->adjust_deadline_ms = 0;
    } else {
        a->adjust_pending = 1;
        a->adjust_deadline_ms = SDL_GetTicks() + ADJUST_DEBOUNCE_MS;
    }
    show_osd(a, "Texto %d", ns);
}

static void cycle_line_height(App *a) {
    if (a->mode != MODE_READER || !a->doc) return;
    if (a->doc_is_pdf) { show_osd(a, "PDF: tamaño fijo"); return; }
    static const int steps[] = { 130, 145, 160, 175 };
    int n = (int)(sizeof(steps) / sizeof(steps[0]));
    int base = a->adjust_pending ? a->pending_line_height : a->line_height;
    int next = steps[0];
    for (int i = 0; i < n; i++) {
        if (steps[i] == base) { next = steps[(i + 1) % n]; break; }
    }
    if (next == base) return;
    if (!a->adjust_pending) {
        a->pending_font_size = a->font_size;
        a->pending_line_height = a->line_height;
    }
    a->pending_line_height = next;
    a->adjust_last_kind = ADJUST_LINE_HEIGHT;
    if (a->pending_font_size == a->font_size &&
        a->pending_line_height == a->line_height) {
        a->adjust_pending = 0;
        a->adjust_deadline_ms = 0;
    } else {
        a->adjust_pending = 1;
        a->adjust_deadline_ms = SDL_GetTicks() + ADJUST_DEBOUNCE_MS;
    }
    show_osd(a, "Interlineado %.2f", (double)next / 100.0);
}

static void recycle_tex(App *a, SDL_Texture *tex, int w, int h) {
    if (!tex) return;
    if (a->spare_tex) SDL_DestroyTexture(a->spare_tex);
    a->spare_tex = tex;
    a->spare_tex_w = w;
    a->spare_tex_h = h;
}

/* Zoom de PDF (Z): cicla 100% (página encajada), 125%, 150% y 200%.
   Conserva el centro visible de la página al cambiar de nivel. */
static void pdf_cycle_zoom(App *a) {
    if (a->mode != MODE_READER || !a->doc) return;
    if (!a->doc_is_pdf) {
        show_osd(a, "Zoom sólo en PDF");
        return;
    }
    static const int steps[] = { 100, 125, 150, 200 };
    int n = (int)(sizeof(steps) / sizeof(steps[0]));
    if (a->pending_page >= 0 && a->pending_page != a->page) {
        /* Había una navegación pendiente: cancelarla y aplicar zoom sobre la
           página que se está viendo. */
        pdf_worker_cancel(a, 0);
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
    }
    int base_zoom = pdf_display_zoom(a);
    int cur = 0;
    for (int i = 0; i < n; i++)
        if (steps[i] == base_zoom) { cur = i; break; }
    int next = steps[(cur + 1) % n];
    int tex_zoom = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
    int disp_h = pdf_display_h(a);
    int scroll = a->pdf_scroll_y;
    if (disp_h > CONTENT_H) {
        if (scroll < 0) scroll = 0;
        if (scroll > disp_h - CONTENT_H) scroll = disp_h - CONTENT_H;
    }
    float center = 0.5f;
    if (disp_h > CONTENT_H)
        center = ((float)scroll + (float)CONTENT_H / 2.0f) / (float)disp_h;
    /* Si el zoom destino coincide con el raster ya visible (p. ej. se volvió
       al nivel anterior dentro del ciclo), no hace falta re-renderizar. */
    if (next == a->pdf_zoom && a->pending_page == a->page) {
        pdf_worker_cancel(a, 0);
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
        int h = a->page_tex_h;
        if (h > CONTENT_H) {
            int maxy = h - CONTENT_H;
            int ny = (int)(center * (float)h - (float)CONTENT_H / 2.0f);
            if (ny < 0) ny = 0;
            if (ny > maxy) ny = maxy;
            a->pdf_scroll_y = ny;
        } else {
            a->pdf_scroll_y = 0;
        }
        show_osd(a, "Zoom %d%%", next);
        a->need_redraw = 1;
        return;
    }
    int ns = zoom_slot(next);
    if (ns >= 0 && a->zoom_tex[ns] && a->zoom_tex_zoom[ns] == next) {
        if (a->pending_page >= 0) {
            pdf_worker_cancel(a, 0);
            a->pending_page = -1;
            a->pending_zoom = a->pdf_zoom;
        }
        SDL_Texture *old_tex = a->page_tex;
        int old_w = a->page_tex_w, old_h = a->page_tex_h;
        int old_z = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
        a->page_tex = a->zoom_tex[ns];
        a->page_tex_w = a->zoom_tex_w[ns];
        a->page_tex_h = a->zoom_tex_h[ns];
        a->page_tex_zoom = next;
        a->zoom_tex[ns] = NULL;
        a->zoom_tex_w[ns] = a->zoom_tex_h[ns] = 0;
        a->zoom_tex_zoom[ns] = 100;
        int os = zoom_slot(old_z);
        if (old_tex && os >= 0) {
            drop_tex(&a->zoom_tex[os], &a->zoom_tex_w[os], &a->zoom_tex_h[os]);
            a->zoom_tex[os] = old_tex;
            a->zoom_tex_w[os] = old_w;
            a->zoom_tex_h[os] = old_h;
            a->zoom_tex_zoom[os] = old_z;
        } else if (old_tex) {
            recycle_tex(a, old_tex, old_w, old_h);
        }
        a->pdf_zoom = next;
        a->pending_page = -1;
        a->pending_zoom = next;
        if (next <= 100) {
            a->pdf_scroll_y = 0;
        } else {
            int h = a->page_tex_h;
            int maxy = h > CONTENT_H ? h - CONTENT_H : 0;
            int ny = (int)(center * (float)h - (float)CONTENT_H / 2.0f);
            if (ny < 0) ny = 0;
            if (ny > maxy) ny = maxy;
            a->pdf_scroll_y = ny;
        }
        a->prefetch_waiting = 0;
        show_osd(a, "Zoom %d%%", next);
        a->need_redraw = 1;
        return;
    }
    if (pdf_async_available(a) &&
        pdf_worker_request_page(a, a->page, next, 1) == 0) {
        a->pending_page = a->page;
        a->pending_zoom = next;
        int vh = a->page_tex_h;
        if (tex_zoom > 0 && next != tex_zoom)
            vh = (int)floorf((float)a->page_tex_h * (float)next / (float)tex_zoom + 0.5f);
        if (next <= 100) {
            a->pdf_scroll_y = 0;
        } else {
            int maxy = vh > CONTENT_H ? vh - CONTENT_H : 0;
            int ny = (int)(center * (float)vh - (float)CONTENT_H / 2.0f);
            if (ny < 0) ny = 0;
            if (ny > maxy) ny = maxy;
            a->pdf_scroll_y = ny;
        }
        a->prefetch_waiting = 0;
        show_osd(a, "Zoom %d%%", next);
        a->need_redraw = 1;
        return;
    }
    pdf_worker_cancel(a, 0);
    a->pending_page = -1;
    a->pending_zoom = next;
    a->pdf_zoom = next;
    a->prefetch_waiting = 0;
    render_reader_page(a);
    if (next <= 100) {
        a->pdf_scroll_y = 0;
    } else {
        int maxy = a->page_tex_h > CONTENT_H ? a->page_tex_h - CONTENT_H : 0;
        int ny = (int)(center * (float)a->page_tex_h - (float)CONTENT_H / 2.0f);
        if (ny < 0) ny = 0;
        if (ny > maxy) ny = maxy;
        a->pdf_scroll_y = ny;
    }
    show_osd(a, "Zoom %d%%", next);
    a->need_redraw = 1;
}

/* Scroll vertical del PDF ampliado. Devuelve 1 si consumió la tecla. */
static int pdf_scroll_vertical(App *a, int dy) {
    if (!a->doc_is_pdf || pdf_display_zoom(a) <= 100) return 0;
    int dh = pdf_display_h(a);
    int maxy = dh > CONTENT_H ? dh - CONTENT_H : 0;
    int ny = a->pdf_scroll_y + dy;
    if (ny < 0) ny = 0;
    if (ny > maxy) ny = maxy;
    if (ny != a->pdf_scroll_y) {
        a->pdf_scroll_y = ny;
        a->need_redraw = 1;
    }
    return 1;
}

static void reader_next(App *a) {
    if (!a->doc || a->total <= 0) return;
    if (!a->doc_is_pdf) {
        if (a->page >= a->total - 1) return;
        if (a->next_tex && a->next_page == a->page + 1) {
            recycle_tex(a, a->prev_tex, a->prev_tex_w, a->prev_tex_h);
            a->prev_tex = a->page_tex;
            a->prev_tex_w = a->page_tex_w;
            a->prev_tex_h = a->page_tex_h;
            a->prev_page = a->page;
            a->page_tex = a->next_tex;
            a->page_tex_w = a->next_tex_w;
            a->page_tex_h = a->next_tex_h;
            a->next_tex = NULL;
            a->next_tex_w = a->next_tex_h = 0;
            a->next_page = -1;
            a->page++;
        } else {
            a->page++;
            render_reader_page(a);
        }
        a->page_dir = 1;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        update_chapter(a);
        save_progress(a);
        a->need_redraw = 1;
        return;
    }
    int base = a->pending_page >= 0 ? a->pending_page : a->page;
    int target = base + 1;
    if (target >= a->total) return;
    int target_zoom = a->pending_page >= 0 ? a->pending_zoom : a->pdf_zoom;
    if (target_zoom <= 0) target_zoom = 100;
    if (target == a->page) {
        pdf_worker_cancel(a, 0);
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        a->page_dir = 1;
        a->need_redraw = 1;
        return;
    }
    if (a->pending_page < 0 && a->next_tex && a->next_page == target &&
        a->next_tex_zoom == a->pdf_zoom) {
        pdf_worker_cancel(a, 0);
        zoom_cache_clear(a);
        recycle_tex(a, a->prev_tex, a->prev_tex_w, a->prev_tex_h);
        a->prev_tex = a->page_tex;
        a->prev_tex_w = a->page_tex_w;
        a->prev_tex_h = a->page_tex_h;
        a->prev_tex_zoom = a->page_tex_zoom;
        a->prev_page = a->page;
        a->page_tex = a->next_tex;
        a->page_tex_w = a->next_tex_w;
        a->page_tex_h = a->next_tex_h;
        a->page_tex_zoom = a->next_tex_zoom;
        a->next_tex = NULL;
        a->next_tex_w = a->next_tex_h = 0;
        a->next_page = -1;
        a->next_tex_zoom = 100;
        a->page = target;
        a->page_dir = 1;
        a->pdf_scroll_y = 0;
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
        a->prefetch_waiting = 0;
        update_chapter(a);
        save_progress(a);
        a->need_redraw = 1;
        return;
    }
    if (pdf_try_async_render(a, target, target_zoom)) return;
    pdf_worker_cancel(a, 0);
    zoom_cache_clear(a);
    a->pending_page = -1;
    a->pending_zoom = target_zoom;
    a->pdf_zoom = target_zoom;
    a->page = target;
    a->page_dir = 1;
    a->pdf_scroll_y = 0;
    a->prefetch_waiting = 0;
    update_chapter(a);
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void reader_prev(App *a) {
    if (!a->doc || a->total <= 0) return;
    if (!a->doc_is_pdf) {
        if (a->page <= 0) return;
        if (a->prev_tex && a->prev_page == a->page - 1) {
            recycle_tex(a, a->next_tex, a->next_tex_w, a->next_tex_h);
            a->next_tex = a->page_tex;
            a->next_tex_w = a->page_tex_w;
            a->next_tex_h = a->page_tex_h;
            a->next_page = a->page;
            a->page_tex = a->prev_tex;
            a->page_tex_w = a->prev_tex_w;
            a->page_tex_h = a->prev_tex_h;
            a->prev_tex = NULL;
            a->prev_tex_w = a->prev_tex_h = 0;
            a->prev_page = -1;
            a->page--;
        } else {
            a->page--;
            render_reader_page(a);
        }
        a->page_dir = -1;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        update_chapter(a);
        save_progress(a);
        a->need_redraw = 1;
        return;
    }
    int base = a->pending_page >= 0 ? a->pending_page : a->page;
    int target = base - 1;
    if (target < 0) return;
    int target_zoom = a->pending_page >= 0 ? a->pending_zoom : a->pdf_zoom;
    if (target_zoom <= 0) target_zoom = 100;
    if (target == a->page) {
        pdf_worker_cancel(a, 0);
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
        a->pdf_scroll_y = 0;
        a->prefetch_waiting = 0;
        a->page_dir = -1;
        a->need_redraw = 1;
        return;
    }
    if (a->pending_page < 0 && a->prev_tex && a->prev_page == target &&
        a->prev_tex_zoom == a->pdf_zoom) {
        pdf_worker_cancel(a, 0);
        zoom_cache_clear(a);
        recycle_tex(a, a->next_tex, a->next_tex_w, a->next_tex_h);
        a->next_tex = a->page_tex;
        a->next_tex_w = a->page_tex_w;
        a->next_tex_h = a->page_tex_h;
        a->next_tex_zoom = a->page_tex_zoom;
        a->next_page = a->page;
        a->page_tex = a->prev_tex;
        a->page_tex_w = a->prev_tex_w;
        a->page_tex_h = a->prev_tex_h;
        a->page_tex_zoom = a->prev_tex_zoom;
        a->prev_tex = NULL;
        a->prev_tex_w = a->prev_tex_h = 0;
        a->prev_page = -1;
        a->prev_tex_zoom = 100;
        a->page = target;
        a->page_dir = -1;
        a->pdf_scroll_y = 0;
        a->pending_page = -1;
        a->pending_zoom = a->pdf_zoom;
        a->prefetch_waiting = 0;
        update_chapter(a);
        save_progress(a);
        a->need_redraw = 1;
        return;
    }
    if (pdf_try_async_render(a, target, target_zoom)) return;
    pdf_worker_cancel(a, 0);
    zoom_cache_clear(a);
    a->pending_page = -1;
    a->pending_zoom = target_zoom;
    a->pdf_zoom = target_zoom;
    a->page = target;
    a->page_dir = -1;
    a->pdf_scroll_y = 0;
    a->prefetch_waiting = 0;
    update_chapter(a);
    render_reader_page(a);
    save_progress(a);
    a->need_redraw = 1;
}

static void check_library_changes(App *a) {
    struct stat ust;
    if (stat(IMPORT_STAMP, &ust) == 0 && ust.st_mtime != a->usb_stamp) {
        a->usb_stamp = ust.st_mtime;
        a->usb_pending = 1;
    }
    /* /data/books se vigila con inotify (g_books_fd); no se hace stat
       periódico sobre el HDD. */
}

static void reader_to_library(App *a) {
    char keep_id[65] = "";
    if (a->cur_book >= 0 && a->cur_book < a->nbooks)
        snprintf(keep_id, sizeof keep_id, "%s", a->books[a->cur_book].id);
    if (a->doc) save_progress(a);
    stash_reader_doc(a);
    a->mode = MODE_LIBRARY;
    check_library_changes(a);
    if (a->nbooks > 1) qsort(a->books, a->nbooks, sizeof(Book), cmp_books);
    apply_filter(a);
    int idx = find_book_by_id(a, keep_id);
    int pos = idx >= 0 ? filtered_pos_of_book(a, idx) : -1;
    if (pos >= 0) a->sel = pos; else if (a->sel >= a->nfiltered) a->sel = 0;
    a->osd[0] = 0;
    a->need_redraw = 1;
}

static void toggle_theme(App *a) {
    int nt = (a->theme + 1) % 4;
    if (a->mode == MODE_READER && a->doc) {
        if (a->doc_is_pdf) {
            /* El pixmap del PDF no depende del tema (hoja blanca centrada):
               sólo cambian fondo/marco/barra lateral, sin reabrir el PDF. */
            a->theme = nt;
            save_settings(a);
            show_osd(a, "Tema: %s", a->themes[a->theme].name);
        } else {
            int idx = a->cur_book;
            show_busy(a, "Cambiando tema", a->themes[nt].name);
            save_progress(a);
            close_reader_doc(a);
            a->theme = nt;
            save_settings(a);
            open_book(a, idx);
            clear_busy(a);
            if (a->mode == MODE_READER) show_osd(a, "Tema: %s", a->themes[a->theme].name);
        }
    } else {
        a->theme = nt;
        save_settings(a);
        show_osd(a, "Tema: %s", a->themes[a->theme].name);
    }
    a->need_redraw = 1;
}

static void adjust_brightness(App *a, int delta) {
    int old = brightness_get();
    int cur = brightness_set(old + delta);
    a->brightness = cur;
    if (cur != old) a->dirty = 1;
    show_osd(a, "Brillo %d%%", cur);
    a->need_redraw = 1;
}

/* ------------------------------------------------------------------ */
/* Diálogos / sync / apagado                                           */
/* ------------------------------------------------------------------ */

static void modal_confirm_power(App *a) {
    snprintf(a->modal_title, sizeof a->modal_title, "¿Apagar o reiniciar notbook?");
    snprintf(a->modal_body, sizeof a->modal_body,
             "Se guarda la página actual y se apaga o reinicia el equipo.");
    snprintf(a->modal_hint, sizeof a->modal_hint,
             "Enter = Apagar   S = Suspender   R = Reiniciar   Esc = Cancelar");
    a->modal = MODAL_CONFIRM_POWER;
    a->need_redraw = 1;
}

static void do_power_action(App *a, int reboot) {
    if (a->mode == MODE_READER && a->doc) save_progress(a);
    pdf_worker_cancel(a, 1);
    if (flush_now(a) != 0) sync();
    logmsg(reboot ? "reiniciando equipo" : "apagando equipo");
    SDL_Quit();
    if (reboot) {
        execl("/sbin/reboot", "reboot", NULL);
        execl("/bin/busybox", "reboot", NULL);
    } else {
        execl("/sbin/poweroff", "poweroff", NULL);
        execl("/bin/busybox", "poweroff", NULL);
    }
    _exit(0);
}

static void do_poweroff(App *a) { do_power_action(a, 0); }

static void trigger_sync(App *a) {
    if (a->wifi_physical_off) {
        show_notice(a, "Actualizar biblioteca",
                    "La WiFi está apagada con el botón físico. Prendela desde el botón para sincronizar.");
        return;
    }
    int before = a->nbooks;
    char keep_id[65] = "";
    if (a->nfiltered > 0 && a->sel >= 0 && a->sel < a->nfiltered)
        snprintf(keep_id, sizeof keep_id, "%s", a->books[a->filtered[a->sel]].id);
    snprintf(a->modal_title, sizeof a->modal_title, "Actualizar biblioteca");
    snprintf(a->modal_body, sizeof a->modal_body, "Prendiendo WiFi y buscando libros nuevos…");
    snprintf(a->modal_hint, sizeof a->modal_hint, "Un momento…");
    a->modal = MODAL_SYNC;
    a->osd[0] = 0;
    present_current(a, 1);

    int st = system(SYNC_BIN " >/tmp/notbook-sync.log 2>&1");
    int rc = (st != -1 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
    rescan_library(a, keep_id[0] ? keep_id : a->last_id);
    int added = a->nbooks - before;
    char body[512];
    if (rc == 0) {
        if (a->net_ip[0])
            snprintf(a->modal_body, sizeof a->modal_body,
                     "Biblioteca actualizada: %d libros (%+d nuevos).\nIP %s",
                     a->nbooks, added, a->net_ip);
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
    if (flush_now(a) != 0) sync();
    update_power_state(a, 1);
    a->need_redraw = 1;
}

static void suspend_now(App *a, const char *reason) {
    a->suspending = 1;
    if (a->mode == MODE_READER && a->doc) save_progress(a);
    int restore_page = (a->mode == MODE_READER && a->doc && a->doc_is_pdf &&
                        a->page_tex == NULL) ? a->page : -1;
    int restore_zoom = (a->pending_page >= 0 && a->pending_zoom > 0)
                           ? a->pending_zoom : a->pdf_zoom;
    pdf_worker_cancel(a, 1);
    a->pending_page = -1;
    a->pending_zoom = a->pdf_zoom;
    if (strcmp(reason, "Suspensión manual") == 0) {
        snprintf(a->modal_title, sizeof a->modal_title, "Suspender");
        snprintf(a->modal_body, sizeof a->modal_body,
                 "Se guarda el estado y se suspende el equipo…");
    } else if (strstr(reason, "Inactividad") != NULL) {
        snprintf(a->modal_title, sizeof a->modal_title, "Suspender");
        snprintf(a->modal_body, sizeof a->modal_body,
                 "%s. Guardando estado y suspendiendo…", reason);
    } else {
        snprintf(a->modal_title, sizeof a->modal_title, "Batería baja");
        snprintf(a->modal_body, sizeof a->modal_body,
                 "%s. Guardando estado y suspendiendo…", reason);
    }
    snprintf(a->modal_hint, sizeof a->modal_hint, "Se reanuda con una tecla");
    a->modal = MODAL_NOTICE;
    present_current(a, 1);
    if (flush_now(a) != 0) sync();
    logmsg("suspendiendo: %s", reason);
    system("echo mem > /sys/power/state");
    /* al volver */
    a->modal = MODAL_NONE;
    a->suspending = 0;
    screen_wake(a);
    if (spawn_async(WIFI_BIN, "resume") < 0)
        logmsg("aviso: no pude lanzar notbook-wifi resume");
    a->next_power_ms = SDL_GetTicks() + 60000;
    if (restore_page >= 0 && restore_page < a->total && a->mode == MODE_READER &&
        a->doc && a->doc_is_pdf && a->page_tex == NULL) {
        if (!pdf_try_async_render(a, restore_page, restore_zoom)) {
            zoom_cache_clear(a);
            a->page = restore_page;
            a->pdf_zoom = (restore_zoom >= 100 && restore_zoom <= PDF_MAX_ZOOM)
                              ? restore_zoom : 100;
            a->pdf_scroll_y = 0;
            a->page_dir = 1;
            a->prefetch_waiting = 0;
            update_chapter(a);
            if (render_reader_page(a) == 0) save_progress(a);
            a->need_redraw = 1;
        }
    }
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
        int connected = a->wifi_ssid[0] != 0;
        int disc_row = connected ? 1 : 0;
        int del_row = (a->nsaved_wifi > 0) ? 1 : 0;
        int placeholder = a->nwifi_scan == 0 ? 1 : 0;
        int extra = disc_row + del_row + (a->wifi_up ? 1 : 0);
        int rows = a->nwifi_scan + placeholder + extra;
        const int row_h = 34;
        int w = 660, h = 144 + rows * row_h;
        if (h < 230) h = 230;
        if (h > 580) h = 580;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 28, 5, 32, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Redes WiFi", t->fg, x + 50, y + 22, w - 90, 0);
        char status[256];
        if (connected) {
            if (a->net_ip[0])
                snprintf(status, sizeof status, "Conectado a «%s» · IP %s",
                         a->wifi_ssid, a->net_ip);
            else
                snprintf(status, sizeof status, "Conectado a «%s»", a->wifi_ssid);
        } else if (a->wifi_up) {
            snprintf(status, sizeof status, "WiFi encendido, sin conexión");
        } else {
            snprintf(status, sizeof status, "WiFi apagado · elegí una red para conectar");
        }
        draw_text(a, a->f_small, status, connected ? t->accent : t->muted,
                  x + 34, y + 66, w - 68, 0);
        int row_y = y + 98;
        for (int i = 0; i < a->nwifi_scan; i++) {
            int ry = row_y + i * row_h;
            int selected = i == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, row_h - 2, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, a->wifi_scan[i], t->fg,
                      x + 42, ry + 4, w - 190, 0);
            if (connected && strcmp(a->wifi_ssid, a->wifi_scan[i]) == 0)
                draw_text(a, a->f_small, "conectada", t->accent,
                          x + w - 40, ry + 7, 110, 2);
            else if (wifi_saved_index(a, a->wifi_scan[i]) >= 0)
                draw_text(a, a->f_small, "guardada", t->accent,
                          x + w - 40, ry + 7, 110, 2);
        }
        int ri = a->nwifi_scan;
        if (placeholder) {
            draw_text(a, a->f_small, "No se encontraron redes · R para buscar de nuevo",
                      t->muted, x + 42, row_y + 9, w - 84, 0);
            ri++;
        }
        if (disc_row) {
            int ry = row_y + ri * row_h;
            int selected = ri == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, row_h - 2, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, "Desconectar WiFi",
                      t->accent, x + 42, ry + 4, w - 190, 0);
            ri++;
        }
        if (del_row) {
            int ry = row_y + ri * row_h;
            int selected = ri == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, row_h - 2, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, "Borrar red guardada",
                      t->fg, x + 42, ry + 4, w - 190, 0);
            ri++;
        }
        if (a->wifi_up) {
            int ry = row_y + ri * row_h;
            int selected = ri == a->wifi_sel;
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, row_h - 2, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, "Apagar WiFi",
                      t->accent, x + 42, ry + 4, w - 190, 0);
        }
        draw_text(a, a->f_small, "↑↓ Elegir   Enter Aceptar   R Buscar   Esc Cerrar",
                  t->accent, x + w / 2, y + h - 32, w - 60, 1);
        return;
    }

    if (a->modal == MODAL_WIFI_SAVED) {
        int visible = 10;
        int w = 560, h = 150 + (a->nsaved_wifi < visible ? a->nsaved_wifi : visible) * 38;
        int x = (WIN_W - w) / 2, y = (WIN_H - h) / 2;
        fill_round_rect(a->ren, x, y, w, h, 18, t->panel, 255);
        draw_outline_round(a->ren, x, y, w, h, 18, t->border, 255);
        fill_round_rect(a->ren, x + 30, y + 28, 5, 32, 2, t->accent, 255);
        draw_text(a, a->f_h2, "Redes guardadas", t->fg, x + 50, y + 22, w - 90, 0);
        draw_text(a, a->f_small, "Enter o Supr borra la red seleccionada",
                  t->muted, x + 34, y + 66, w - 68, 0);
        int first = 0;
        if (a->nsaved_wifi > visible) {
            if (a->wifi_saved_sel >= visible / 2)
                first = a->wifi_saved_sel - visible / 2;
            if (first > a->nsaved_wifi - visible) first = a->nsaved_wifi - visible;
            if (first < 0) first = 0;
        }
        int row_y = y + 96;
        for (int i = first; i < a->nsaved_wifi && i < first + visible; i++) {
            int ry = row_y + (i - first) * 38;
            int selected = (i == a->wifi_saved_sel);
            if (selected)
                fill_round_rect(a->ren, x + 26, ry, w - 52, 32, 8, t->sel, 255);
            draw_text(a, selected ? a->f_ui_b : a->f_ui, a->saved_wifi[i].ssid, t->fg,
                      x + 42, ry + 5, w - 84, 0);
        }
        draw_text(a, a->f_small, "↑↓ Elegir   Enter Borrar   Esc Volver",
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
            char shown[140];
            snprintf(shown, sizeof shown, "%s_", a->wifi_pass);
            draw_text(a, a->f_ui, shown, t->fg, bx + 14, by + 9, bw - 28, 0);
        } else {
            draw_text(a, a->f_small, "Escribí la contraseña (Enter vacío = red abierta)",
                      t->muted, bx + 14, by + 12, bw - 28, 0);
        }
        draw_text(a, a->f_small, "Enter Guardar y conectar   Esc Volver",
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
            draw_text(a, a->f_small, "Poné EPUBs o PDFs ahí o sincronizá con S", t->muted, 434, 316, 760, 1);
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

static void draw_reader(App *a) {
    Theme *t = &a->themes[a->theme];
    set_color(a->ren, t->bg, 255);
    SDL_RenderClear(a->ren);
    if (a->page_tex) {
        if (a->doc_is_pdf) {
            int tw = a->page_tex_w, th = a->page_tex_h;
            int tex_zoom = a->page_tex_zoom > 0 ? a->page_tex_zoom : 100;
            int disp_zoom = pdf_display_zoom(a);
            int vw = tw, vh = th;
            float sc = 1.0f;
            if (disp_zoom != tex_zoom && a->pending_page == a->page) {
                sc = (float)disp_zoom / (float)tex_zoom;
                vw = (int)floorf((float)tw * sc + 0.5f);
                vh = (int)floorf((float)th * sc + 0.5f);
            }
            int sy = a->pdf_scroll_y;
            int maxy = vh > CONTENT_H ? vh - CONTENT_H : 0;
            if (sy < 0) sy = 0;
            if (sy > maxy) sy = maxy;
            SDL_Rect src = {0, 0, tw, th};
            SDL_Rect dst = {PAGE_X, PAGE_Y, vw, vh};
            if (sc == 1.0f) {
                if (vw > CONTENT_W) {
                    src.x = (vw - CONTENT_W) / 2;
                    src.w = CONTENT_W;
                    dst.x = PAGE_X;
                    dst.w = CONTENT_W;
                } else {
                    dst.x = PAGE_X + (CONTENT_W - vw) / 2;
                }
                if (vh > CONTENT_H) {
                    src.y = sy;
                    src.h = CONTENT_H;
                    dst.y = PAGE_Y;
                    dst.h = CONTENT_H;
                } else {
                    dst.y = PAGE_Y + (CONTENT_H - vh) / 2;
                }
            } else {
                if (vw > CONTENT_W) {
                    float sx = ((float)(vw - CONTENT_W) / 2.0f) / sc;
                    float sw = (float)CONTENT_W / sc;
                    src.x = (int)floorf(sx + 0.5f);
                    src.w = (int)floorf(sw + 0.5f);
                    if (src.x < 0) src.x = 0;
                    if (src.x + src.w > tw) src.w = tw - src.x;
                    if (src.w < 1) src.w = 1;
                    dst.x = PAGE_X;
                    dst.w = CONTENT_W;
                } else {
                    dst.x = PAGE_X + (CONTENT_W - vw) / 2;
                    dst.w = vw;
                }
                if (vh > CONTENT_H) {
                    float syf = (float)sy / sc;
                    float shf = (float)CONTENT_H / sc;
                    src.y = (int)floorf(syf + 0.5f);
                    src.h = (int)floorf(shf + 0.5f);
                    if (src.y < 0) src.y = 0;
                    if (src.y + src.h > th) src.h = th - src.y;
                    if (src.h < 1) src.h = 1;
                    dst.y = PAGE_Y;
                    dst.h = CONTENT_H;
                } else {
                    dst.y = PAGE_Y + (CONTENT_H - vh) / 2;
                    dst.h = vh;
                }
            }
            SDL_RenderCopy(a->ren, a->page_tex, &src, &dst);
        } else {
            SDL_Rect dst = { PAGE_X, PAGE_Y, CONTENT_W, CONTENT_H };
            SDL_RenderCopy(a->ren, a->page_tex, NULL, &dst);
        }
    } else {
        draw_text(a, a->f_ui, "Cargando página…", t->muted, WIN_W / 2, 280, 0, 1);
    }
    if (a->doc_is_pdf && a->pending_page >= 0 && a->pending_page != a->page &&
        a->modal == MODAL_NONE) {
        char msg[64];
        snprintf(msg, sizeof msg, "Cargando página %d…", a->pending_page + 1);
        int bw = 280, bh = 44;
        int bx = PAGE_X + (CONTENT_W - bw) / 2;
        int by = PAGE_Y + (CONTENT_H - bh) / 2;
        fill_round_rect(a->ren, bx, by, bw, bh, 12, t->panel, 245);
        draw_outline_round(a->ren, bx, by, bw, bh, 12, t->border, 255);
        draw_text(a, a->f_ui, msg, t->fg, PAGE_X + CONTENT_W / 2, by + 13, 0, 1);
    }
    char nums[64];
    snprintf(nums, sizeof nums, "%d / %d", a->page + 1, a->total);
    if (a->cur_book >= 0 && a->cur_book < a->nbooks)
        draw_text(a, a->f_small, a->books[a->cur_book].title, t->muted, 16, 566, 300, 0);
    draw_text(a, a->f_small_b, nums, t->muted, 434, 566, 0, 1);
    if (a->chapter[0])
        draw_text(a, a->f_small, a->chapter, t->muted, 852, 566, 320, 2);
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
    IC_WIFI, IC_CLOSE, IC_CURSOR, IC_ENTER, IC_BACKSPACE, IC_SETTINGS,
    IC_CLOCK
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
    case IC_CLOCK:
        ic_circle(a->ren, cx, cy, 6, c);
        ic_line(a->ren, cx, cy, cx, cy - 4, c);
        ic_line(a->ren, cx, cy, cx + 3, cy + 1, c);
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

/* Fecha/hora local con el huso configurado (sin tzdata: POSIX TZ ART3). */
static void clock_refresh(App *a, time_t now) {
    char date[16] = "", tim[16] = "";
    if (a->clock_show) {
        struct tm tmv;
        if (localtime_r(&now, &tmv)) {
            snprintf(date, sizeof date, "%02d/%02d/%04d",
                     tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900);
            snprintf(tim, sizeof tim, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
        }
    }
    if (strcmp(date, a->clock_date) != 0 || strcmp(tim, a->clock_time) != 0) {
        snprintf(a->clock_date, sizeof a->clock_date, "%s", date);
        snprintf(a->clock_time, sizeof a->clock_time, "%s", tim);
        a->need_redraw = 1;
    }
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
    int wifi_on = a->wifi_up || a->wifi_searching;
    const char *wifi_txt = a->wifi_searching ? "Buscando redes…" :
                           (a->wifi_up ? "WiFi activo" : "WiFi apagado");
    SDL_Color wifi_col = wifi_on ? t->accent : t->muted;
    draw_icon_wifi(a->ren, cx, 150, wifi_on, wifi_col);
    draw_text(a, a->f_tiny, wifi_txt, wifi_col, cx, 158, 0, 1);
    if (a->net_ip[0] && !a->wifi_searching)
        draw_text(a, a->f_tiny, a->net_ip, t->fg, cx, 173, 0, 1);

    fill_round_rect(a->ren, x + 14, 194, w - 28, 1, 0, t->border, 255);
    draw_text(a, a->f_tiny, "ATAJOS", t->muted, cx, 204, 0, 1);

    static const SideKey lib_keys[] = {
        { IC_MOVE, "Mover", "←→" }, { IC_READ, "Leer", "Enter" },
        { IC_SEARCH, "Buscar", "B" }, { IC_SYNC, "Sync", "S" }, { IC_WIFI, "WiFi", "W" }, { IC_THEME, "Tema", "T" },
        { IC_SUN, "Brillo", "[ ]" }, { IC_SETTINGS, "Ajustes", "A" },
        { IC_CLOCK, "Reloj", "H" }, { IC_POWER, "Apagar", "Q" }
    };
    static const SideKey reader_keys[] = {
        { IC_PAGE, "Página", "←→" }, { IC_TEXT, "Texto", ", ." },
        { IC_LINE, "Interlineado", "L" }, { IC_SUN, "Brillo", "[ ]" },
        { IC_THEME, "Tema", "T" }, { IC_WIFI, "WiFi", "W" },
        { IC_GOTO, "Ir a pág.", "G" }, { IC_CHAPTERS, "Capítulos", "C" },
        { IC_CLOCK, "Reloj", "H" }, { IC_POWER, "Apagar", "Q" }
    };
    static const SideKey reader_pdf_keys[] = {
        { IC_PAGE, "Página", "←→" }, { IC_TEXT, "Zoom", "Z" },
        { IC_MOVE, "Scroll", "↑↓" }, { IC_SUN, "Brillo", "[ ]" },
        { IC_THEME, "Tema", "T" }, { IC_WIFI, "WiFi", "W" },
        { IC_GOTO, "Ir a pág.", "G" }, { IC_CHAPTERS, "Capítulos", "C" },
        { IC_CLOCK, "Reloj", "H" }, { IC_POWER, "Apagar", "Q" }
    };
    const SideKey *keys;
    int nkeys;
    if (a->mode == MODE_LIBRARY) {
        keys = lib_keys; nkeys = (int)(sizeof(lib_keys) / sizeof(lib_keys[0]));
    } else if (a->doc_is_pdf) {
        keys = reader_pdf_keys; nkeys = (int)(sizeof(reader_pdf_keys) / sizeof(reader_pdf_keys[0]));
    } else {
        keys = reader_keys; nkeys = (int)(sizeof(reader_keys) / sizeof(reader_keys[0]));
    }
    int ry = 226;
    for (int i = 0; i < nkeys; i++) {
        draw_shortcut_row(a, x, ry + i * 27, w, keys[i].icon, keys[i].key, keys[i].label);
    }
    if (a->clock_show) {
        /* Centrado entre Apagar (termina ~487) y la versión (y=544). */
        draw_text(a, a->f_small, a->clock_date, t->muted, cx, 500, 0, 1);
        draw_text(a, a->f_med_b, a->clock_time, t->fg, cx, 515, 0, 1);
    }
    fill_round_rect(a->ren, x + 14, 538, w - 28, 1, 0, t->border, 255);
    draw_text(a, a->f_tiny, "notbook " NOTBOOK_VERSION, t->muted, cx, 544, 0, 1);
    draw_text(a, a->f_tiny, NOTBOOK_BUILD_ID, t->muted, cx, 558, 0, 1);
}

static int sidebar_cache_matches(App *a) {
    if (!a->sidebar_tex || !a->sidebar_valid) return 0;
    if (a->sidebar_w != WIN_W || a->sidebar_h != WIN_H) return 0;
    if (a->sb_mode != a->mode || a->sb_theme != a->theme ||
        a->sb_pdf != (a->mode == MODE_READER && a->doc_is_pdf)) return 0;
    int sb_wifi_now = a->wifi_up + (a->wifi_searching ? 2 : 0);
    if (a->sb_present != a->battery_present || a->sb_pct != a->battery_pct ||
        a->sb_charging != a->battery_charging || a->sb_ac != a->ac_state ||
        a->sb_wifi != sb_wifi_now)
        return 0;
    if (strcmp(a->sb_ip, a->net_ip) != 0) return 0;
    if (a->sb_clock_on != a->clock_show) return 0;
    if (a->clock_show &&
        (strcmp(a->sb_clock_date, a->clock_date) != 0 ||
         strcmp(a->sb_clock_time, a->clock_time) != 0))
        return 0;
    return 1;
}

static void draw_sidebar_cached(App *a) {
    if (a->sidebar_disabled) {
        draw_sidebar(a);
        return;
    }
    if (!a->sidebar_tex) {
        a->sidebar_tex = SDL_CreateTexture(a->ren, SDL_PIXELFORMAT_ARGB8888,
                                           SDL_TEXTUREACCESS_TARGET, WIN_W, WIN_H);
        if (!a->sidebar_tex) {
            a->sidebar_disabled = 1;
            draw_sidebar(a);
            return;
        }
        a->sidebar_w = WIN_W;
        a->sidebar_h = WIN_H;
        a->sidebar_valid = 0;
    }
    if (!sidebar_cache_matches(a)) {
        Theme *t = &a->themes[a->theme];
        if (SDL_SetRenderTarget(a->ren, a->sidebar_tex) != 0) {
            SDL_DestroyTexture(a->sidebar_tex);
            a->sidebar_tex = NULL;
            a->sidebar_disabled = 1;
            draw_sidebar(a);
            return;
        }
        set_color(a->ren, t->bg, 255);
        SDL_RenderClear(a->ren);
        draw_sidebar(a);
        SDL_SetRenderTarget(a->ren, NULL);
        SDL_SetTextureBlendMode(a->sidebar_tex, SDL_BLENDMODE_NONE);
        a->sidebar_valid = 1;
        a->sb_mode = a->mode;
        a->sb_theme = a->theme;
        a->sb_pdf = (a->mode == MODE_READER && a->doc_is_pdf);
        a->sb_present = a->battery_present;
        a->sb_pct = a->battery_pct;
        a->sb_charging = a->battery_charging;
        a->sb_ac = a->ac_state;
        a->sb_wifi = a->wifi_up + (a->wifi_searching ? 2 : 0);
        snprintf(a->sb_ip, sizeof a->sb_ip, "%s", a->net_ip);
        a->sb_clock_on = a->clock_show;
        snprintf(a->sb_clock_date, sizeof a->sb_clock_date, "%s", a->clock_date);
        snprintf(a->sb_clock_time, sizeof a->sb_clock_time, "%s", a->clock_time);
    }
    SDL_Rect src = { SIDEBAR_X, 12, SIDEBAR_W, 576 };
    SDL_Rect dst = src;
    SDL_RenderCopy(a->ren, a->sidebar_tex, &src, &dst);
}

static void draw_current(App *a) {
    if (a->mode == MODE_READER) draw_reader(a);
    else draw_library(a);
    draw_sidebar_cached(a);
    draw_osd(a);
    if (a->modal != MODAL_NONE) draw_modal(a);
}

/* Presenta el frame actual; en KMSDRM+GBM el primer swap puede dejar el
   scanout negro, así que el primer contenido se presenta dos veces. */
static void present_current(App *a, int draw_first) {
    if (!a->ren) return;
    if (draw_first) draw_current(a);
    SDL_RenderPresent(a->ren);
    if (a->first_present_pending) {
        a->first_present_pending = 0;
        draw_current(a);
        SDL_RenderPresent(a->ren);
    }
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

/* Las teclas modificadoras (Shift para sacar '+', etc.) no son una acción:
   si llegan durante un debounce no deben aplicar el pendiente ni avanzar. */
static int is_modifier_key(SDL_Keycode k) {
    switch (k) {
    case SDLK_LSHIFT: case SDLK_RSHIFT:
    case SDLK_LCTRL: case SDLK_RCTRL:
    case SDLK_LALT: case SDLK_RALT:
    case SDLK_LGUI: case SDLK_RGUI:
    case SDLK_CAPSLOCK: case SDLK_NUMLOCKCLEAR: case SDLK_SCROLLLOCK:
    case SDLK_MODE:
        return 1;
    default:
        return 0;
    }
}

static void toggle_clock(App *a) {
    a->clock_show = !a->clock_show;
    clock_refresh(a, time(NULL));
    save_settings(a);
    a->sidebar_valid = 0; /* invalidar caché de sidebar y redibujar ya */
    request_frame(a);
}

static void handle_key(App *a, SDL_Keycode k) {
    if (is_modifier_key(k)) return;
    if (a->modal != MODAL_NONE) {
        if (a->modal == MODAL_CONFIRM_POWER) {
            if (is_enter(k) || k == SDLK_y) {
                do_poweroff(a);
            } else if (k == SDLK_s) {
                a->modal = MODAL_NONE;
                suspend_now(a, "Suspensión manual");
            } else if (k == SDLK_r) {
                a->modal = MODAL_NONE;
                do_power_action(a, 1);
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
            int connected = a->wifi_ssid[0] != 0;
            int disc_row = connected ? 1 : 0;
            int del_row = (a->nsaved_wifi > 0) ? 1 : 0;
            int disc_idx = a->nwifi_scan;
            int del_idx = disc_idx + disc_row;
            int power_idx = del_idx + del_row;
            int nselect = wifi_list_selectable(a);
            if (k == SDLK_UP) {
                if (a->wifi_sel > 0) a->wifi_sel--;
                request_frame(a);
            } else if (k == SDLK_DOWN) {
                if (a->wifi_sel < nselect - 1) a->wifi_sel++;
                request_frame(a);
            } else if (k == SDLK_r) {
                wifi_scan_and_show(a);
            } else if (is_enter(k)) {
                if (disc_row && a->wifi_sel == disc_idx) {
                    char dc[256];
                    snprintf(dc, sizeof dc, "%s disconnect >/dev/null 2>&1", WIFI_BIN);
                    if (system(dc) != -1) { /* desconectar WiFi a pedido */ }
                    a->modal = MODAL_NONE;
                    a->wifi_was_active = 0;
                    update_power_state(a, 1);
                    show_osd(a, "WiFi desconectado");
                    request_frame(a);
                } else if (del_row && a->wifi_sel == del_idx) {
                    a->wifi_saved_sel = 0;
                    a->modal = MODAL_WIFI_SAVED;
                    request_frame(a);
                } else if (a->wifi_up && a->wifi_sel == power_idx) {
                    char oc[256];
                    snprintf(oc, sizeof oc, "%s off >/dev/null 2>&1", WIFI_BIN);
                    if (system(oc) != -1) { /* apagar WiFi a pedido */ }
                    a->modal = MODAL_NONE;
                    a->wifi_was_active = 0;
                    update_power_state(a, 1);
                    if (a->wifi_up)
                        show_osd(a, "En modo debug la WiFi permanece encendida");
                    else
                        show_osd(a, "WiFi apagado");
                    request_frame(a);
                } else if (a->nwifi_scan > 0 && a->wifi_sel < a->nwifi_scan) {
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
        } else if (a->modal == MODAL_WIFI_SAVED) {
            if (k == SDLK_ESCAPE) {
                a->modal = MODAL_WIFI_LIST;
                int maxsel = wifi_list_selectable(a) - 1;
                if (a->wifi_sel > maxsel) a->wifi_sel = maxsel > 0 ? maxsel : 0;
                request_frame(a);
            } else if (k == SDLK_UP) {
                if (a->wifi_saved_sel > 0) a->wifi_saved_sel--;
                request_frame(a);
            } else if (k == SDLK_DOWN) {
                if (a->wifi_saved_sel < a->nsaved_wifi - 1) a->wifi_saved_sel++;
                request_frame(a);
            } else if (k == SDLK_PAGEUP) {
                a->wifi_saved_sel -= 5;
                if (a->wifi_saved_sel < 0) a->wifi_saved_sel = 0;
                request_frame(a);
            } else if (k == SDLK_PAGEDOWN) {
                a->wifi_saved_sel += 5;
                if (a->wifi_saved_sel >= a->nsaved_wifi)
                    a->wifi_saved_sel = a->nsaved_wifi > 0 ? a->nsaved_wifi - 1 : 0;
                request_frame(a);
            } else if (is_enter(k) || k == SDLK_DELETE || k == SDLK_KP_PERIOD) {
                wifi_delete_saved(a, a->wifi_saved_sel);
                if (a->nsaved_wifi == 0) {
                    a->modal = MODAL_WIFI_LIST;
                    int maxsel = wifi_list_selectable(a) - 1;
                    if (a->wifi_sel > maxsel) a->wifi_sel = maxsel > 0 ? maxsel : 0;
                } else if (a->wifi_saved_sel >= a->nsaved_wifi) {
                    a->wifi_saved_sel = a->nsaved_wifi - 1;
                }
                request_frame(a);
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
                a->modal = MODAL_WIFI_LIST;
                request_frame(a);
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

    if (a->mode == MODE_READER && a->outline_pending && k != SDLK_c)
        a->outline_at = SDL_GetTicks() + 250;

    /* Otra tecla en el lector durante el debounce de tipografía: Esc cancela
       el cambio pendiente al salir; cualquier otra tecla lo aplica antes de
       procesarse, para no dejar pendientes cruzando modos o modales. */
    if (a->mode == MODE_READER && a->adjust_pending && !is_reader_adjust_key(k)) {
        if (k == SDLK_ESCAPE) {
            reader_adjust_discard(a);
        } else {
            apply_pending_adjust(a);
            if (a->modal != MODAL_NONE) return;
        }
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
                    open_book_feedback(a, a->filtered[a->sel], "Abriendo libro");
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
        } else if (k == SDLK_b) {
            a->search_active = 1;
            a->suppress_search_key = 1;
            request_frame(a);
        } else if (k == SDLK_ESCAPE) {
            if (a->query[0]) {
                a->query[0] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            }
        } else if (is_enter(k)) {
            if (a->nfiltered > 0) open_book_feedback(a, a->filtered[a->sel], "Abriendo libro");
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
        } else if (k == SDLK_h) toggle_clock(a);
        else if (k == SDLK_q) modal_confirm_power(a);
        else if (k == SDLK_LEFTBRACKET || k == SDLK_MINUS || k == SDLK_KP_MINUS) adjust_brightness(a, -10);
        else if (k == SDLK_RIGHTBRACKET || k == SDLK_EQUALS || k == SDLK_PLUS || k == SDLK_KP_PLUS) adjust_brightness(a, 10);
        return;
    }

    /* lector */
    if (a->doc_is_pdf && pdf_display_zoom(a) > 100 &&
        (k == SDLK_UP || k == SDLK_DOWN)) {
        /* PDF ampliado: ↑/↓ desplazan la página; el cambio de página queda
           en ←/→, Espacio, PageUp/PageDown y Enter. */
        pdf_scroll_vertical(a, k == SDLK_UP ? -88 : 88);
    } else if (k == SDLK_RIGHT || k == SDLK_DOWN || k == SDLK_SPACE || k == SDLK_PAGEDOWN || is_enter(k))
        reader_next(a);
    else if (k == SDLK_LEFT || k == SDLK_UP || k == SDLK_BACKSPACE || k == SDLK_PAGEUP)
        reader_prev(a);
    else if (k == SDLK_z)
        pdf_cycle_zoom(a);
    else if (k == SDLK_ESCAPE)
        reader_to_library(a);
    else if (k == SDLK_w)
        wifi_scan_and_show(a);
    else if (k == SDLK_g)
        open_goto_page(a);
    else if (k == SDLK_c)
        open_chapter_list(a);
    else if (k == SDLK_l)
        cycle_line_height(a);
    else if (k == SDLK_COMMA)
        adjust_font_size(a, -1);
    else if (k == SDLK_PERIOD)
        adjust_font_size(a, 1);
    else if (k == SDLK_t)
        toggle_theme(a);
    else if (k == SDLK_h)
        toggle_clock(a);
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
    if (ev->type == SDL_KEYDOWN) {
        Uint32 now = SDL_GetTicks();
        a->last_input_ms = now;
        if (a->screen_state != 0) {
            /* Cualquier tecla sólo despierta la pantalla; no ejecuta su acción
               ni debe generar texto en búsqueda/campos. */
            screen_set_state(a, 0);
            a->suppress_text_until = now + 120;
            return;
        }
        handle_key(a, ev->key.keysym.sym);
        return;
    }
    if (ev->type == SDL_TEXTINPUT) {
        if (a->suppress_text_until &&
            (Sint32)(a->suppress_text_until - SDL_GetTicks()) > 0)
            return;
        /* El teclado de la HP Mini es español (LatAm), pero SDL en KMSDRM
           usa su keymap US por defecto: la tecla física Ñ entrega ';' y con
           Shift ':' (KEY_SEMICOLON). Se traduce al carácter real; en este
           layout ';'/':' no se generan desde otra tecla con ese keymap. */
        char mapped[64];
        size_t mo = 0;
        for (const unsigned char *p = (const unsigned char *)ev->text.text;
             *p && mo + 2 < sizeof mapped; p++) {
            if (*p == ';') {
                mapped[mo++] = (char)0xC3;
                mapped[mo++] = (char)0xB1;
            } else if (*p == ':') {
                mapped[mo++] = (char)0xC3;
                mapped[mo++] = (char)0x91;
            } else {
                mapped[mo++] = (char)*p;
            }
        }
        mapped[mo] = 0;
        const char *txt = mapped;
        if (a->suppress_search_key) {
            a->suppress_search_key = 0;
            if ((txt[0] == 'b' || txt[0] == 'B') && txt[1] == 0) return;
        }
        if (a->modal == MODAL_GOTO_PAGE) {
            for (const char *p = txt; *p; p++) {
                if (*p >= '0' && *p <= '9' && strlen(a->goto_buf) < 6) {
                    size_t n = strlen(a->goto_buf);
                    a->goto_buf[n] = *p;
                    a->goto_buf[n + 1] = 0;
                }
            }
            request_frame(a);
        } else if (a->modal == MODAL_SYNC_URL) {
            size_t used = strlen(a->sync_url_edit);
            size_t add = strlen(txt);
            if (used + add < sizeof(a->sync_url_edit) - 1) {
                memcpy(a->sync_url_edit + used, txt, add);
                a->sync_url_edit[used + add] = 0;
                request_frame(a);
            }
        } else if (a->modal == MODAL_NONE && a->mode == MODE_LIBRARY && a->search_active) {
            size_t used = strlen(a->query);
            size_t add = strlen(txt);
            if (used + add < sizeof(a->query) - 1) {
                memcpy(a->query + used, txt, add);
                a->query[used + add] = 0;
                apply_filter(a);
                a->sel = 0;
                request_frame(a);
            }
        } else if (a->modal == MODAL_WIFI_PASS) {
            size_t used = strlen(a->wifi_pass);
            size_t add = strlen(txt);
            if (used + add < sizeof(a->wifi_pass) - 1) {
                memcpy(a->wifi_pass + used, txt, add);
                a->wifi_pass[used + add] = 0;
                request_frame(a);
            }
        }
        return;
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

/* La primera llamada a Mesa/llvmpipe (SDL_CreateRenderer KMSDRM) toca
   decenas de MB de libLLVM/libgallium desde el SquashFS/HDD (~4,4 s en la
   HP Mini). Leerlas secuencialmente con el splash aún visible cubre ese
   hueco negro con Plymouth y deja la inicialización de SDL en ~0,5 s. */
static void preload_mesa(void) {
    static const char *const pats[] = {
        "/usr/lib/libLLVM.so.*",
        "/usr/lib/libgallium-*.so",
    };
    char buf[65536];
    double t0 = mono_ms();
    for (size_t p = 0; p < sizeof pats / sizeof pats[0]; p++) {
        glob_t g;
        if (glob(pats[p], 0, NULL, &g) != 0) continue;
        for (size_t i = 0; i < g.gl_pathc; i++) {
            int fd = open(g.gl_pathv[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            for (;;) {
                ssize_t n = read(fd, buf, sizeof buf);
                if (n > 0) continue;
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            close(fd);
        }
        globfree(&g);
    }
    logmsg("precarga Mesa/LLVM %.0f ms", mono_ms() - t0);
}

static int init_fonts(App *a) {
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
    a->f_initials = open_font(FONT_SERIF_B, 64, 0);
    if (!a->f_ui || !a->f_ui_b || !a->f_small || !a->f_h1) return -1;
    return 0;
}

static int init_sdl(App *a) {
    double t0 = mono_ms(), t;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
        logmsg("SDL_Init: %s", SDL_GetError());
        return -1;
    }
    t = mono_ms();
    logmsg("sdl: SDL_Init %.0f ms", t - t0);
    SDL_ShowCursor(SDL_DISABLE);
    if (a->snapshot) {
        a->win = SDL_CreateWindow("notbook-preview", 0, 0, WIN_W, WIN_H, SDL_WINDOW_HIDDEN);
        if (!a->win) {
            logmsg("SDL_CreateWindow: %s", SDL_GetError());
            return -1;
        }
        t0 = mono_ms();
        a->ren = SDL_CreateRenderer(a->win, -1, SDL_RENDERER_SOFTWARE);
        if (!a->ren) a->ren = SDL_CreateRenderer(a->win, -1, 0);
        if (!a->ren) {
            logmsg("SDL_CreateRenderer: %s", SDL_GetError());
            return -1;
        }
        logmsg("sdl: ventana+renderer %.0f ms", mono_ms() - t0);
    } else {
        a->win = SDL_CreateWindow("notbook", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  WIN_W, WIN_H, SDL_WINDOW_FULLSCREEN_DESKTOP);
        if (!a->win) {
            logmsg("SDL_CreateWindow: %s", SDL_GetError());
            return -1;
        }
        t = mono_ms();
        logmsg("sdl: ventana %.0f ms", t - t0);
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
        logmsg("sdl: renderer %.0f ms", mono_ms() - t);
    }
    SDL_RenderSetLogicalSize(a->ren, WIN_W, WIN_H);
    SDL_SetRenderDrawBlendMode(a->ren, SDL_BLENDMODE_BLEND);
    SDL_StartTextInput();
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
    mkdir(CACHE_DIR, 0755);
    mkdir(DIRTY_DIR, 0755);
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
    clock_refresh(a, time(NULL));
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
        snprintf(a->wifi_ssid, sizeof a->wifi_ssid, "Casa");
        snprintf(a->net_ip, sizeof a->net_ip, "192.168.1.121");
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
        if (!strcmp(state, "chapters")) {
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
    if (argc >= 6 && !strcmp(argv[1], "--pdf-prefetch"))
        return pdf_prefetch_child(argv[2], atoi(argv[3]), atoi(argv[4]),
                                  atoi(argv[5]));
    const char *shot_path = NULL;
    const char *shot_state = "library";
    int shot_theme = -1, shot_page = 0, shot_book = 0, shot_clock = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot_path = argv[++i];
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) shot_state = argv[++i];
        else if (!strcmp(argv[i], "--theme") && i + 1 < argc) shot_theme = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--page") && i + 1 < argc) shot_page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--book") && i + 1 < argc) shot_book = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clock") && i + 1 < argc) shot_clock = atoi(argv[++i]);
    }
    /* Hora local argentina UTC-3 sin tzdata: ART3 (POSIX: UTC = local + 3). */
    setenv("TZ", NOTBOOK_TZ, 1);
    tzset();
    App app;
    memset(&app, 0, sizeof app);
    app.cur_book = -1;
    app.pdf_worker.pid = -1;
    app.pdf_worker.to_child_w = -1;
    app.pdf_worker.from_child_r = -1;
    app.pdf_worker.failed_page = -1;
    app.pdf_worker.job_page = -1;
    app.pending_page = -1;
    app.pending_zoom = 100;
    app.page_tex_zoom = 100;
    app.next_tex_zoom = 100;
    app.prev_tex_zoom = 100;
    app.snapshot = shot_path != NULL;
    app.ac_state = -1;
    app.first_present_pending = 1;

    ensure_dirs();
    init_themes(&app);
    load_settings(&app);
    if (shot_clock >= 0) app.clock_show = shot_clock != 0;
    clock_refresh(&app, time(NULL));
    load_saved_wifi(&app);

    /* Todo lo que no necesita SDL/DRM se hace con el splash todavía visible. */
    app.mctx = fz_new_context(NULL, NULL, 128 << 20);
    if (!app.mctx) { logmsg("fz_new_context falló"); return 1; }
    memset(&app.jpx_cache, 0, sizeof app.jpx_cache);
    fz_set_user_context(app.mctx, &app.jpx_cache);
    /* Los CSS de los EPUB suelen tener errores/fuentes faltantes: no inundar
       el log (en la netbook es lento y en serie bloquea la UI). */
    fz_set_warning_callback(app.mctx, mupdf_quiet_cb, NULL);
    fz_set_error_callback(app.mctx, mupdf_quiet_cb, NULL);
    fz_register_document_handlers(app.mctx);
    fz_install_load_system_font_funcs(app.mctx, load_system_font, NULL, load_fallback_font);

    /* aplicar brillo guardado al arrancar sin reescribir estado ni marcar dirty */
    app.brightness = brightness_get();
    if (!app.snapshot) {
        set_backlight_power(0);
        apply_brightness_sysfs(app.brightness);
        update_power_state(&app, 1);
    }

    rescan_library(&app, app.last_id);
    logmsg("notbook %s (%s)", NOTBOOK_VERSION, NOTBOOK_BUILD_ID);
    {
        int nsq = 0;
        for (int i = 0; i < app.nbooks; i++)
            if (strncmp(app.books[i].src, "/mnt/live/ro/", 13) == 0) nsq++;
        logmsg("biblioteca: %d libros (%d desde squashfs)", app.nbooks, nsq);
    }

    if (init_fonts(&app) != 0) {
        logmsg("no se pudieron cargar las fuentes");
        return 1;
    }
    if (!app.snapshot) preload_mesa();
    if (!app.snapshot) {
        /* Plymouth debe soltar /dev/dri/card0 antes de que SDL KMSDRM lo abra;
           fuentes/TTF ya quedaron cargadas con el splash aún visible. */
        double ts = mono_ms();
        int st = system("/usr/local/bin/notbook-splash-ctl stop >/dev/null 2>&1");
        (void)st;
        logmsg("splash: DRM liberado para init_sdl (%.0f ms)", mono_ms() - ts);
    }
    if (init_sdl(&app) != 0) return 1;
    if (!app.snapshot) {
        open_input_fds();
        install_term_signals();
    }
    app.last_flush_ms = SDL_GetTicks();
    app.next_power_ms = app.last_flush_ms;

    if (app.snapshot) {
        int rc = do_snapshot(&app, shot_state, shot_theme, shot_page, shot_book, shot_path);
        close_reader_doc(&app);
        doc_cache_clear(&app);
        pdf_worker_shutdown(&app);
        free_books(&app);
        free(app.filtered);
        if (app.mctx) {
            pdfjpx_cache_clear(app.mctx, &app.jpx_cache);
            fz_drop_context(app.mctx);
        }
        text_cache_clear();
        if (app.sidebar_tex) SDL_DestroyTexture(app.sidebar_tex);
        if (app.ren) SDL_DestroyRenderer(app.ren);
        if (app.win) SDL_DestroyWindow(app.win);
        TTF_Quit();
        SDL_Quit();
        return rc == 0 ? 0 : 1;
    }

    if (app.last_id[0]) {
        int idx = find_book_by_id(&app, app.last_id);
        if (idx >= 0) {
            /* Reanudar directo en el lector sin dibujar/cargar portadas de la
               biblioteca detrás del diálogo de apertura. */
            app.mode = MODE_READER;
            open_book_feedback(&app, idx, "Abriendo libro");
            if (!app.doc) app.mode = MODE_LIBRARY;
        }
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
    }
    request_frame(&app);
    int covers_preloaded = app.snapshot;
    int display_ready = 0;
    /* Primer arranque tras instalar, o instalación sin libros: levantar WiFi.
       Si hay redes guardadas intenta conectar/sincronizar sola; si no, abre
       el selector de redes. Se difiere hasta después del primer frame. */
    int first_boot = (access(RUN_DIR "/.firstboot", F_OK) == 0);
    if (first_boot) {
        unlink(RUN_DIR "/.firstboot");
        unlink("/data/state/.firstboot");
    }
    if (!app.snapshot && !wifi_physical_switch_on()) {
        app.wifi_physical_off = 1;
        wifi_physical_off(&app);
    }
    int wifi_boot_pending = (!app.wifi_physical_off);

    app.next_power_ms = SDL_GetTicks() + BATTERY_POLL_MS;
    app.last_input_ms = SDL_GetTicks();
    Uint32 next_btn_ms = 0;
    while (!g_quit) {
        Uint32 now = SDL_GetTicks();
        if (!app.suspending && app.mode == MODE_LIBRARY &&
            app.modal == MODAL_NONE && !app.ac_state &&
            (Sint32)(now - app.last_input_ms) >= LIBRARY_SUSPEND_IDLE_MS) {
            suspend_now(&app, "Inactividad en biblioteca");
            now = SDL_GetTicks();
        } else {
            screen_update_idle(&app, now);
        }
        if (g_wake_signal) {
            g_wake_signal = 0;
            screen_wake(&app);
            update_power_state(&app, 0);
        }
        if (app.adjust_pending) {
            if (app.mode != MODE_READER || !app.doc) {
                reader_adjust_discard(&app);
            } else if (app.modal == MODAL_NONE &&
                       (Sint32)(now - app.adjust_deadline_ms) >= 0) {
                apply_pending_adjust(&app);
                now = SDL_GetTicks();
            }
        }
        if (app.clock_show) clock_refresh(&app, time(NULL));
        if (app.outline_pending && !pdf_async_available(&app) &&
            app.modal == MODAL_NONE &&
            app.mode == MODE_READER && app.doc &&
            (Sint32)(now - app.outline_at) >= 0) {
            app.outline_pending = 0;
            load_outline(&app);
            update_chapter(&app);
            request_frame(&app);
        }
        reap_children(&app);
        if (g_power_changed || g_net_changed) {
            g_power_changed = 0;
            g_net_changed = 0;
            update_power_state(&app, 0);
        }
        if (g_books_changed || g_import_changed) {
            g_books_changed = 0;
            g_import_changed = 0;
            app.usb_pending = 1;
        }
        if (g_rfkill_changed) {
            g_rfkill_changed = 0;
            int was_active = app.wifi_up;
            int was_hard = app.wifi_hard_blocked;
            update_power_state(&app, 0);
            if (!was_hard && app.wifi_hard_blocked) {
                logmsg("wifi: botón físico apagó la radio");
                wifi_physical_off(&app);
            } else if (was_hard && !app.wifi_hard_blocked) {
                if (wifi_physical_switch_on()) {
                    logmsg("wifi: botón físico encendió la radio");
                    app.wifi_physical_off = 0;
                    wifi_button_on(&app);
                } else {
                    logmsg("wifi: radio restaurada para LED con botón físico en off");
                }
            } else if (!was_active && app.wifi_up && !app.wifi_physical_off) {
                logmsg("wifi: radio encendida");
                wifi_button_on(&app);
            }
        }
        if (app.wifi_physical_off && (Sint32)(now - next_btn_ms) >= 0) {
            next_btn_ms = now + 500;
            if (wifi_physical_switch_on()) {
                app.wifi_physical_off = 0;
                app.wifi_button_pending = 1;
                logmsg("wifi: botón físico encendió (EC)");
            }
        }
        if (app.wifi_button_pending && app.modal == MODAL_NONE) {
            app.wifi_button_pending = 0;
            wifi_button_on(&app);
        }
        if (app.usb_pending && app.modal == MODAL_NONE && app.mode == MODE_LIBRARY) {
            char keep_id[65] = "";
            if (app.nfiltered > 0 && app.sel >= 0 && app.sel < app.nfiltered)
                snprintf(keep_id, sizeof keep_id, "%s", app.books[app.filtered[app.sel]].id);
            rescan_library(&app, keep_id[0] ? keep_id : app.last_id);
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
            app.brightness = brightness_get();
            check_battery(&app);
            /* notbook-brightness (teclas de hardware) deja su marca sin pasar
               por la app; programar el volcado periódico si hay cambios. */
            if (access(DIRTY_DIR "/brightness", F_OK) == 0) app.dirty = 1;
        }
        if (app.ac_state && app.dirty &&
            (Uint32)(now - app.last_flush_ms) >= FLUSH_INTERVAL_MS) {
            flush_async(&app);
        }

        if (app.need_redraw) {
            present_current(&app, 1);
            int content_ready = (app.mode == MODE_LIBRARY) ||
                (app.mode == MODE_READER && app.doc && app.pending_page < 0);
            if (!app.snapshot && !display_ready && content_ready) {
                display_ready = 1;
                app.last_input_ms = SDL_GetTicks();
                int fd = open("/run/notbook-display-ready",
                              O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (fd >= 0) close(fd);
                logmsg("display-ready modo=%s", app.mode == MODE_READER ? "lector" : "biblioteca");
            }
            app.need_redraw = 0;
        }
        /* Arranque: con AC se conecta la WiFi guardada después de mostrar el
           primer frame real de la biblioteca/lector (el splash ya se liberó
           justo antes de init_sdl). */
        if (wifi_boot_pending && display_ready) {
            wifi_boot_pending = 0;
            if (!app.wifi_physical_off)
                wifi_boot_connect(&app);
            app.last_input_ms = SDL_GetTicks();
            request_frame(&app);
        }
        /* En PDF la página vecina se renderiza en un hilo worker con su
           propio documento MuPDF: nunca bloquea la lectura ni la entrada.
           El resultado se sube a textura acá, en el hilo de UI. */
        if (app.mode == MODE_READER && app.doc && app.doc_is_pdf)
            pdf_worker_poll(&app);

        /* Mientras esperamos la próxima tecla, dejamos pre-renderizada la
           página vecina en la dirección de lectura (la pantalla ya está
           presentada). */
        if (app.modal == MODAL_NONE && app.mode == MODE_READER && app.doc) {
            int p = (app.page_dir >= 0) ? app.page + 1 : app.page - 1;
            int cached = (app.page_dir >= 0)
                ? (app.next_tex && app.next_page == p)
                : (app.prev_tex && app.prev_page == p);
            if (app.doc_is_pdf) {
                if (app.pending_page < 0 && app.pdf_zoom <= 100 &&
                    p >= 0 && p < app.total && !cached) {
                    if (g_ninput_fds > 0) {
                        app.prefetch_waiting = 0;
                        pdf_worker_request_page(&app, p, app.pdf_zoom, 0);
                    } else {
                        app.prefetch_waiting = 0;
                        prefetch_neighbor(&app);
                    }
                } else {
                    app.prefetch_waiting = 0;
                }
            } else if (p >= 0 && p < app.total && !cached &&
                       pages_cross_chapter(&app, app.page, p)) {
                /* No bloquear la UI justo tras cambiar de página si el
                   vecino implica maquetar otro capítulo; esperar un breve
                   reposo antes de prefetchearlo. */
                Uint32 pnow = SDL_GetTicks();
                if (!app.prefetch_waiting) {
                    app.prefetch_waiting = 1;
                    app.prefetch_at = pnow + 250;
                } else if ((Sint32)(pnow - app.prefetch_at) >= 0) {
                    app.prefetch_waiting = 0;
                    prefetch_neighbor(&app);
                }
            } else {
                app.prefetch_waiting = 0;
                prefetch_neighbor(&app);
            }
        }
        /* El outline PDF se carga en el proceso auxiliar para no bloquear el
           hilo de UI; si el auxiliar está ocupado se pide en el próximo loop. */
        if (app.mode == MODE_READER && app.doc && app.doc_is_pdf &&
            app.modal == MODAL_NONE && app.outline_pending &&
            pdf_async_available(&app)) {
            if (pdf_worker_request_outline(&app) < 0)
                app.outline_pending = 0;
        }
        if (!covers_preloaded) {
            covers_preloaded = 1;
            preload_share_covers(&app);
            if (!app.snapshot) preload_library_texts(&app);
        }
        if (app.warm_pending) {
            app.warm_pending = 0;
            warm_epub_cache(app.warm_path);
        }

        now = SDL_GetTicks();
        Uint32 timeout = BATTERY_POLL_MS;
        if (app.osd[0]) {
            Sint32 d = (Sint32)(app.osd_until - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        Sint32 pd = (Sint32)(app.next_power_ms - now);
        if (pd < 0) pd = 0;
        if ((Uint32)pd < timeout) timeout = (Uint32)pd;
        if (app.clock_show) {
            /* Próximo cambio de minuto; oculta no agrega wakeups. */
            time_t wall = time(NULL);
            int rem = 60 - (int)(((wall % 60) + 60) % 60);
            Uint32 d = (Uint32)rem * 1000u;
            if (d < timeout) timeout = d;
        }
        if (app.ac_state && app.dirty) {
            Uint32 d = FLUSH_INTERVAL_MS - (now - app.last_flush_ms);
            if (d < timeout) timeout = d;
        }
        if (app.prefetch_waiting) {
            Sint32 d = (Sint32)(app.prefetch_at - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        if (app.adjust_pending && app.mode == MODE_READER && app.doc &&
            app.modal == MODAL_NONE) {
            Sint32 d = (Sint32)(app.adjust_deadline_ms - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        if (app.outline_pending && !pdf_async_available(&app) &&
            app.mode == MODE_READER && app.doc &&
            app.modal == MODAL_NONE) {
            Sint32 d = (Sint32)(app.outline_at - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        if (app.screen_state == 0) {
            Sint32 d = (Sint32)(app.last_input_ms + DIM_IDLE_MS - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        } else if (app.screen_state == 1) {
            Sint32 d = (Sint32)(app.last_input_ms + BLANK_IDLE_MS - now);
            if (d < 0) d = 0;
            if ((Uint32)d < timeout) timeout = (Uint32)d;
        }
        if (timeout < 20) timeout = 20;

        SDL_Event ev;
        if (g_ninput_fds > 0) {
            input_wait((int)timeout);
            /* Si el prefetch terminó junto con la tecla, subirlo antes de
               procesar la tecla para poder reutilizarlo en el cambio de
               página en vez de descartarlo y re-renderizar. */
            if (app.mode == MODE_READER && app.doc && app.doc_is_pdf)
                pdf_worker_poll(&app);
            while (SDL_PollEvent(&ev)) {
                handle_event(&app, &ev);
                if (g_quit) break;
            }
        } else if (SDL_WaitEventTimeout(&ev, (int)timeout)) {
            do {
                handle_event(&app, &ev);
                if (g_quit) break;
            } while (SDL_PollEvent(&ev));
        }
    }

    logmsg("saliendo");
    if (app.adjust_pending) reader_adjust_discard(&app);
    if (app.mode == MODE_READER && app.doc) save_progress(&app);
    if (flush_now(&app) != 0) sync();
    close_reader_doc(&app);
    doc_cache_clear(&app);
    pdf_worker_shutdown(&app);
    free_books(&app);
    free(app.filtered);
    if (app.mctx) {
        pdfjpx_cache_clear(app.mctx, &app.jpx_cache);
        fz_drop_context(app.mctx);
    }
    text_cache_clear();
    if (app.sidebar_tex) SDL_DestroyTexture(app.sidebar_tex);
    if (app.ren) SDL_DestroyRenderer(app.ren);
    if (app.win) SDL_DestroyWindow(app.win);
    TTF_Quit();
    SDL_Quit();
    return 0;
}
