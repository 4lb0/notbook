/*
 * notbook-web — servidor HTTP mínimo para gestionar los libros de /data/books
 * desde el navegador de la red local (más liviano que Samba en la HP Mini):
 *   GET  /              lista libros + formulario de subida
 *   POST /upload        multipart/form-data (varios .epub/.pdf)
 *   POST /delete        application/x-www-form-urlencoded  name=...
 *   POST /rename        application/x-www-form-urlencoded  name=...&to=...
 *   GET  /download?name=...  descarga un libro
 * Sin autenticación (red local), sin dependencias externas, un cliente a la
 * vez, streaming a disco con archivo temporal + rename atómico y fsync.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_BOOKS_DIR "/data/books"
#define DEFAULT_PORT 80
#define MAX_NAME 240
#define HEAD_MAX 65536
#define BODY_BUF 65536
#define UNREAD_BUF 131072
#define MP_BUF 131072
#define MSG_MAX 8192
#define FORM_MAX 65536

static volatile sig_atomic_t g_quit = 0;
static const char *g_books = DEFAULT_BOOKS_DIR;
static unsigned g_tmp_seq = 0;

static void on_term(int s) { (void)s; g_quit = 1; }

static void logmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "notbook-web: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* Buffers / strings                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    char *p;
    size_t len, cap;
} Buf;

static int buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 1024;
    while (nc < b->len + extra + 1) nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np) return -1;
    b->p = np;
    b->cap = nc;
    return 0;
}

static void buf_add(Buf *b, const char *s) {
    size_t n = strlen(s);
    if (buf_reserve(b, n) != 0) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void buf_addn(Buf *b, const char *s, size_t n) {
    if (buf_reserve(b, n) != 0) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void buf_addf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof tmp) n = (int)sizeof tmp - 1;
    buf_addn(b, tmp, (size_t)n);
}

static void buf_free(Buf *b) {
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

static void buf_html(Buf *b, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '&': buf_add(b, "&amp;"); break;
        case '<': buf_add(b, "&lt;"); break;
        case '>': buf_add(b, "&gt;"); break;
        case '"': buf_add(b, "&quot;"); break;
        case '\'': buf_add(b, "&#39;"); break;
        default: {
            char c[2] = { (char)*p, 0 };
            buf_add(b, c);
            break;
        }
        }
    }
}

static void buf_urlencode(Buf *b, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            char c[2] = { (char)*p, 0 };
            buf_add(b, c);
        } else {
            char e[4] = { '%', hex[*p >> 4], hex[*p & 15], 0 };
            buf_add(b, e);
        }
    }
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *in, size_t inlen, char *out, size_t outsz) {
    size_t o = 0;
    for (size_t i = 0; i < inlen && o + 1 < outsz; i++) {
        if (in[i] == '+') {
            out[o++] = ' ';
        } else if (in[i] == '%' && i + 2 < inlen) {
            int h = hexval((unsigned char)in[i + 1]);
            int l = hexval((unsigned char)in[i + 2]);
            if (h >= 0 && l >= 0) {
                out[o++] = (char)((h << 4) | l);
                i += 2;
            } else {
                out[o++] = in[i];
            }
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = 0;
}

static int ends_ext(const char *name) {
    size_t n = strlen(name);
    if (n > 5 && strcasecmp(name + n - 5, ".epub") == 0) return 1;
    if (n > 4 && strcasecmp(name + n - 4, ".pdf") == 0) return 1;
    return 0;
}

static int safe_name(const char *s) {
    if (!s || !*s) return 0;
    size_t n = strlen(s);
    if (n > MAX_NAME || s[0] == '.') return 0;
    if (strstr(s, "..") == s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 32 || *p == 127 || *p == '/' || *p == '\\') return 0;
    }
    return 1;
}

static void book_path(const char *name, char *out, size_t sz) {
    snprintf(out, sz, "%s/%s", g_books, name);
}

static void fsync_dir(void) {
    int fd = open(g_books, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

/* ------------------------------------------------------------------ */
/* HTTP / socket helpers                                               */
/* ------------------------------------------------------------------ */

static int send_all(int fd, const void *data, size_t len) {
    const unsigned char *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_all_fd(int fd, const void *data, size_t len) {
    const unsigned char *p = data;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *status_text(int code) {
    switch (code) {
    case 200: return "OK";
    case 303: return "See Other";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    default: return "Error";
    }
}

static void send_response(int fd, int code, const char *ctype,
                          const char *body, size_t len) {
    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n\r\n",
                     code, status_text(code), ctype, len);
    if (n > 0) send_all(fd, hdr, (size_t)n);
    if (body && len) send_all(fd, body, len);
}

static void send_text(int fd, int code, const char *msg) {
    send_response(fd, code, "text/plain; charset=utf-8", msg, strlen(msg));
}

static void send_redirect(int fd, const char *msg) {
    Buf loc = {0};
    buf_add(&loc, "/?msg=");
    buf_urlencode(&loc, msg ? msg : "");
    char hdr[MSG_MAX * 3 + 256];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 303 See Other\r\n"
                     "Location: %s\r\n"
                     "Content-Length: 0\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n\r\n",
                     loc.p ? loc.p : "/");
    if (n > 0) {
        if ((size_t)n >= sizeof hdr) n = (int)sizeof hdr - 1;
        send_all(fd, hdr, (size_t)n);
    }
    buf_free(&loc);
}

/* Cabeceras: lee hasta \r\n\r\n; devuelve longitud de cabecera y deja los
   bytes extra del cuerpo en extra/extralen. */
static ssize_t read_headers(int fd, char *head, size_t cap,
                            const unsigned char **extra, size_t *extralen) {
    size_t hn = 0;
    *extra = NULL;
    *extralen = 0;
    while (hn + 1 < cap) {
        ssize_t n = recv(fd, head + hn, cap - 1 - hn, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        hn += (size_t)n;
        head[hn] = 0;
        for (size_t i = 0; i + 4 <= hn; i++) {
            if (head[i] == '\r' && head[i + 1] == '\n' &&
                head[i + 2] == '\r' && head[i + 3] == '\n') {
                size_t e = i + 4;
                *extra = (const unsigned char *)(head + e);
                *extralen = hn - e;
                return (ssize_t)e;
            }
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Body reader con longitud Content-Length y pushback chico             */
/* ------------------------------------------------------------------ */

typedef struct {
    int fd;
    unsigned char buf[BODY_BUF];
    size_t pos, len;
    unsigned char un[UNREAD_BUF];
    size_t upos, ulen;
    long long rem; /* bytes que aún faltan leer del socket */
} Body;

static void body_init(Body *b, int fd, const unsigned char *extra,
                      size_t extralen, long long clen) {
    memset(b, 0, sizeof *b);
    b->fd = fd;
    if (clen < 0) clen = 0;
    if ((long long)extralen > clen) extralen = (size_t)clen;
    if (extralen > sizeof b->un) extralen = sizeof b->un;
    if (extralen > 0) memcpy(b->un, extra, extralen);
    b->ulen = extralen;
    b->upos = 0;
    b->rem = clen - (long long)extralen;
}

static int body_fill(Body *b) {
    if (b->rem <= 0) return 0;
    size_t want = sizeof b->buf;
    if ((long long)want > b->rem) want = (size_t)b->rem;
    ssize_t n = recv(b->fd, b->buf, want, 0);
    if (n < 0) {
        if (errno == EINTR) return body_fill(b);
        return -1;
    }
    if (n == 0) return -1;
    b->pos = 0;
    b->len = (size_t)n;
    b->rem -= n;
    return (int)n;
}

static int body_getc(Body *b) {
    if (b->upos < b->ulen) return b->un[b->upos++];
    if (b->pos >= b->len) {
        if (body_fill(b) <= 0) return -1;
    }
    return b->buf[b->pos++];
}

static ssize_t body_read_some(Body *b, unsigned char *out, size_t n) {
    size_t got = 0;
    while (got < n) {
        if (b->upos < b->ulen) {
            size_t k = n - got;
            if (k > b->ulen - b->upos) k = b->ulen - b->upos;
            memcpy(out + got, b->un + b->upos, k);
            b->upos += k;
            got += k;
            continue;
        }
        if (b->pos < b->len) {
            size_t k = n - got;
            if (k > b->len - b->pos) k = b->len - b->pos;
            memcpy(out + got, b->buf + b->pos, k);
            b->pos += k;
            got += k;
            continue;
        }
        if (b->rem <= 0) break;
        if (n - got >= 4096) {
            size_t want = n - got;
            if ((long long)want > b->rem) want = (size_t)b->rem;
            ssize_t r = recv(b->fd, out + got, want, 0);
            if (r < 0) {
                if (errno == EINTR) continue;
                return got ? (ssize_t)got : -1;
            }
            if (r == 0) break;
            b->rem -= r;
            got += (size_t)r;
            continue;
        }
        if (body_fill(b) <= 0) break;
    }
    return (ssize_t)got;
}

static int body_read_exact(Body *b, void *dst, size_t n) {
    unsigned char *p = dst;
    size_t got = 0;
    while (got < n) {
        ssize_t r = body_read_some(b, p + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int body_unread(Body *b, const unsigned char *data, size_t n) {
    if (n == 0) return 0;
    size_t left = b->ulen - b->upos;
    if (n + left > sizeof b->un) return -1;
    memmove(b->un + n, b->un + b->upos, left);
    memcpy(b->un, data, n);
    b->upos = 0;
    b->ulen = n + left;
    return 0;
}

static int body_read_line(Body *b, char *out, size_t sz) {
    size_t o = 0;
    int c;
    while ((c = body_getc(b)) >= 0) {
        if (c == '\n') {
            if (o > 0 && out[o - 1] == '\r') o--;
            out[o] = 0;
            return 0;
        }
        if (o + 1 < sz) out[o++] = (char)c;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* HTTP HTML                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[MAX_NAME + 1];
    long long size;
} FileEnt;

static int cmp_fileent(const void *pa, const void *pb) {
    const FileEnt *a = pa, *b = pb;
    return strcmp(a->name, b->name);
}

static void human_size(char *out, size_t sz, long long n) {
    if (n >= 1024LL * 1024 * 1024)
        snprintf(out, sz, "%.2f GB", (double)n / (1024.0 * 1024.0 * 1024.0));
    else if (n >= 1024LL * 1024)
        snprintf(out, sz, "%.1f MB", (double)n / (1024.0 * 1024.0));
    else if (n >= 1024)
        snprintf(out, sz, "%.1f KB", (double)n / 1024.0);
    else
        snprintf(out, sz, "%lld B", n);
}

static int free_space_text(char *out, size_t sz) {
    struct statvfs sv;
    if (statvfs(g_books, &sv) != 0) return 0;
    unsigned long long fr = sv.f_frsize ? (unsigned long long)sv.f_frsize
                                         : (unsigned long long)sv.f_bsize;
    unsigned long long bytes = (unsigned long long)sv.f_bavail * fr;
    if (bytes > (unsigned long long)0x7fffffffffffffffULL)
        bytes = (unsigned long long)0x7fffffffffffffffULL;
    human_size(out, sz, (long long)bytes);
    return 1;
}

static void handle_index(int fd, const char *query) {
    char msg[MSG_MAX] = "";
    if (query) {
        const char *p = strstr(query, "msg=");
        if (p) {
            const char *v = p + 4;
            const char *amp = strchr(v, '&');
            size_t n = amp ? (size_t)(amp - v) : strlen(v);
            if (n >= sizeof msg) n = sizeof msg - 1;
            url_decode(v, n, msg, sizeof msg);
        }
    }
    FileEnt *files = NULL;
    int nf = 0, cap = 0;
    DIR *d = opendir(g_books);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            if (!safe_name(de->d_name) || !ends_ext(de->d_name)) continue;
            char path[1200];
            struct stat st;
            book_path(de->d_name, path, sizeof path);
            if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (nf >= cap) {
                int nc = cap ? cap * 2 : 32;
                FileEnt *na = realloc(files, sizeof(FileEnt) * (size_t)nc);
                if (!na) break;
                files = na;
                cap = nc;
            }
            snprintf(files[nf].name, sizeof files[nf].name, "%s", de->d_name);
            files[nf].size = (long long)st.st_size;
            nf++;
        }
        closedir(d);
    }
    if (nf > 1) qsort(files, (size_t)nf, sizeof(FileEnt), cmp_fileent);

    Buf h = {0};
    buf_add(&h,
            "<!doctype html><html lang=\"es\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>notbook — Libros</title><style>"
            "body{font-family:system-ui,-apple-system,sans-serif;margin:0;background:#f5f1e8;color:#2b2a26}"
            "main{max-width:960px;margin:0 auto;padding:24px 18px 60px}"
            "header{text-align:center;margin:0 0 18px}"
            "h1{font-size:1.7rem;margin:0 0 6px}header p{margin:0;color:#6a6558}"
            "p.lead{margin:0 0 18px;color:#6a6558}"
            ".card{background:#fffdf8;border:1px solid #d8cfbe;border-radius:10px;padding:16px;margin:14px 0;box-shadow:0 1px 3px rgba(0,0,0,.05)}"
            ".msg{background:#e8f3e8;border-color:#9bc69b;padding:10px 14px;margin:14px 0;border-radius:8px}"
            "form.upload{display:flex;gap:10px;flex-wrap:wrap;align-items:center}"
            "input[type=file]{flex:1 1 320px;min-width:0}"
            "input[type=text]{width:100%;box-sizing:border-box;padding:7px 9px;border:1px solid #c9c0ae;border-radius:6px;background:#fff}"
            "button{padding:8px 13px;border:1px solid #8c7a5b;border-radius:6px;background:#8c7a5b;color:#fff;cursor:pointer;font-size:.95rem;line-height:1.1;white-space:nowrap}"
            "button:hover{background:#6e6048}"
            "button.danger{background:#fffdf8;color:#a94a3e;border-color:#c99a93}"
            "button.danger:hover{background:#a94a3e;color:#fff;border-color:#8f3a30}"
            "table{width:100%;border-collapse:collapse}th,td{text-align:left;padding:8px 6px;border-bottom:1px solid #e6ded0;vertical-align:middle}"
            "th{color:#6a6558;font-weight:600;font-size:.85rem}td.name{font-weight:600;word-break:break-word}"
            "div.acts{display:flex;gap:6px;align-items:center;justify-content:flex-end}"
            "form.rename{display:flex;gap:6px;flex:1 1 auto;min-width:0}form.rename input{flex:1;min-width:90px}"
            "form.inline{display:inline-flex;margin:0;flex:0 0 auto}"
            "td.actions{white-space:nowrap}@media(max-width:720px){th.size,td.size{display:none}div.acts{flex-wrap:wrap}}"
            "</style></head><body><main>"
            "<header><h1>notbook · biblioteca</h1>"
            "<p>Subir, renombrar o borrar EPUB y PDF en la HP Mini.</p></header>");
    if (msg[0]) {
        buf_add(&h, "<div class=\"card msg\">");
        buf_html(&h, msg);
        buf_add(&h, "</div>");
    }
    buf_add(&h,
            "<div class=\"card\"><form class=\"upload\" action=\"/upload\" method=\"post\" enctype=\"multipart/form-data\">"
            "<input type=\"file\" name=\"files\" accept=\".epub,.pdf,application/epub+zip,application/pdf\" multiple required>"
            "<button type=\"submit\">Subir libros</button></form>"
            "<p class=\"lead\" style=\"margin:10px 0 0\">Solo .epub y .pdf; el archivo se escribe primero de forma temporal y se instala al completar.</p></div>");
    char free_txt[32];
    int have_free = free_space_text(free_txt, sizeof free_txt);
    buf_addf(&h, "<p class=\"lead\">%d libro%s", nf, nf == 1 ? "" : "s");
    if (have_free) buf_addf(&h, " · %s libres", free_txt);
    buf_add(&h, "</p>");
    if (nf == 0) {
        buf_add(&h, "<div class=\"card\">No hay libros.</div>");
    } else {
        buf_add(&h, "<div class=\"card\"><table><thead><tr><th>Libro</th><th class=\"size\">Tamaño</th><th>Acciones</th></tr></thead><tbody>");
        for (int i = 0; i < nf; i++) {
            char sz[32];
            human_size(sz, sizeof sz, files[i].size);
            Buf enc = {0};
            buf_urlencode(&enc, files[i].name);
            buf_add(&h, "<tr><td class=\"name\"><a href=\"/download?name=");
            buf_add(&h, enc.p ? enc.p : "");
            buf_add(&h, "\">");
            buf_html(&h, files[i].name);
            buf_add(&h, "</a></td><td class=\"size\">");
            buf_add(&h, sz);
            buf_add(&h, "</td><td class=\"actions\"><div class=\"acts\"><form class=\"rename\" action=\"/rename\" method=\"post\" onsubmit=\"return true\">"
                        "<input type=\"hidden\" name=\"name\" value=\"");
            buf_html(&h, files[i].name);
            buf_add(&h, "\"><input type=\"text\" name=\"to\" value=\"");
            buf_html(&h, files[i].name);
            buf_add(&h, "\" maxlength=\"240\" required aria-label=\"Nuevo nombre\">"
                        "<button type=\"submit\">Renombrar</button></form>"
                        "<form class=\"inline\" action=\"/delete\" method=\"post\" onsubmit=\"return confirm('¿Borrar este libro?');\">"
                        "<input type=\"hidden\" name=\"name\" value=\"");
            buf_html(&h, files[i].name);
            buf_add(&h, "\"><button class=\"danger\" type=\"submit\">Borrar</button></form></div></td></tr>");
            buf_free(&enc);
        }
        buf_add(&h, "</tbody></table></div>");
    }
    buf_add(&h, "</main></body></html>");
    free(files);
    send_response(fd, 200, "text/html; charset=utf-8", h.p ? h.p : "", h.len);
    buf_free(&h);
}

static void parse_form_field(const char *body, size_t len, const char *key,
                             char *out, size_t outsz) {
    out[0] = 0;
    size_t klen = strlen(key);
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && body[end] != '&') end++;
        size_t eq = pos;
        while (eq < end && body[eq] != '=') eq++;
        if (eq - pos == klen && memcmp(body + pos, key, klen) == 0) {
            if (eq < end) url_decode(body + eq + 1, end - eq - 1, out, outsz);
            else out[0] = 0;
            return;
        }
        pos = end + 1;
    }
}

/* Lee el cuerpo x-www-form-urlencoded (máx FORM_MAX) a buffer. */
static int read_form(int fd, Body *b, char *out, size_t sz) {
    if (b->rem + (long long)(b->ulen - b->upos) >= (long long)sz) return -1;
    size_t got = 0;
    for (;;) {
        ssize_t n = body_read_some(b, (unsigned char *)out + got, sz - 1 - got);
        if (n < 0) return -1;
        if (n == 0) break;
        got += (size_t)n;
        if (got + 1 >= sz) return -1;
    }
    out[got] = 0;
    return (int)got;
}

static void handle_delete(int fd, Body *b) {
    char form[FORM_MAX], name[MSG_MAX], path[1200];
    if (read_form(fd, b, form, sizeof form) < 0) {
        send_text(fd, 400, "formulario inválido");
        return;
    }
    parse_form_field(form, strlen(form), "name", name, sizeof name);
    if (!safe_name(name) || !ends_ext(name)) {
        send_redirect(fd, "Nombre inválido");
        return;
    }
    book_path(name, path, sizeof path);
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_redirect(fd, "No existe ese libro");
        return;
    }
    if (unlink(path) != 0) {
        send_redirect(fd, "No se pudo borrar");
        return;
    }
    fsync_dir();
    char msg[MSG_MAX];
    snprintf(msg, sizeof msg, "Borrado: %s", name);
    send_redirect(fd, msg);
}

static void handle_rename(int fd, Body *b) {
    char form[FORM_MAX], name[MSG_MAX], to[MSG_MAX], src[1200], dst[1200];
    if (read_form(fd, b, form, sizeof form) < 0) {
        send_text(fd, 400, "formulario inválido");
        return;
    }
    parse_form_field(form, strlen(form), "name", name, sizeof name);
    parse_form_field(form, strlen(form), "to", to, sizeof to);
    if (!safe_name(name) || !ends_ext(name) || !safe_name(to) || !ends_ext(to)) {
        send_redirect(fd, "Nombre inválido o extensión no soportada (.epub/.pdf)");
        return;
    }
    if (strcmp(name, to) == 0) {
        send_redirect(fd, "El nombre no cambió");
        return;
    }
    book_path(name, src, sizeof src);
    book_path(to, dst, sizeof dst);
    struct stat st;
    if (lstat(src, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_redirect(fd, "No existe ese libro");
        return;
    }
    if (lstat(dst, &st) == 0) {
        send_redirect(fd, "Ya existe un archivo con ese nombre");
        return;
    }
    if (rename(src, dst) != 0) {
        send_redirect(fd, "No se pudo renombrar");
        return;
    }
    fsync_dir();
    char msg[MSG_MAX];
    snprintf(msg, sizeof msg, "Renombrado: %s → %s", name, to);
    send_redirect(fd, msg);
}

/* ------------------------------------------------------------------ */
/* Multipart upload                                                    */
/* ------------------------------------------------------------------ */

static void add_msg(char *msgs, size_t sz, const char *fmt, ...) {
    size_t len = strlen(msgs);
    if (len + 4 >= sz) return;
    if (len > 0) {
        strncat(msgs, "; ", sz - len - 1);
        len = strlen(msgs);
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msgs + len, sz - len, fmt, ap);
    va_end(ap);
}

static int mp_get_filename(const char *cd, char *out, size_t sz) {
    out[0] = 0;
    const char *p = strcasestr(cd, "filename=\"");
    if (p) {
        p += 10;
        const char *q = strchr(p, '"');
        if (!q) return 0;
        size_t n = (size_t)(q - p);
        if (n >= sz) n = sz - 1;
        memcpy(out, p, n);
        out[n] = 0;
        return 1;
    }
    p = strcasestr(cd, "filename*=UTF-8''");
    if (p) {
        p += 17;
        const char *q = p;
        while (*q && *q != ';' && *q != '\r' && *q != '\n') q++;
        url_decode(p, (size_t)(q - p), out, sz);
        return 1;
    }
    return 0;
}

typedef struct {
    int out_fd;
    char temp[1200];
    char dest[1200];
    int reject;
    int failed;
} Upload;

static int upload_part(Body *b, const char *boundary, Upload *u,
                       char *msgs, size_t msg_sz) {
    /* Detecta \r\n--boundary en el stream; deja el contenido en u->out_fd. */
    char pat[256];
    int pn = snprintf(pat, sizeof pat, "\r\n--%s", boundary);
    if (pn <= 0 || (size_t)pn >= sizeof pat) return -1;
    size_t patlen = (size_t)pn;
    unsigned char *data = malloc(MP_BUF);
    if (!data) return -1;
    size_t dlen = 0;
    int rc = 0;
    for (;;) {
        if (dlen < patlen + 1) {
            ssize_t n = body_read_some(b, data + dlen, MP_BUF - dlen);
            if (n <= 0) { rc = -1; break; }
            dlen += (size_t)n;
            continue;
        }
        unsigned char *f = memmem(data, dlen, pat, patlen);
        if (f) {
            size_t idx = (size_t)(f - data);
            if (u && u->out_fd >= 0 && idx > 0) {
                if (write_all_fd(u->out_fd, data, idx) != 0) u->failed = 1;
            }
            size_t consumed = idx + patlen;
            size_t left = dlen - consumed;
            if (left > 0 && body_unread(b, data + consumed, left) != 0) {
                rc = -1;
                break;
            }
            unsigned char aft[2];
            if (body_read_exact(b, aft, 2) != 0) { rc = -1; break; }
            if (aft[0] == '-' && aft[1] == '-') {
                rc = 1; /* boundary final */
                break;
            }
            if (aft[0] == '\r' && aft[1] == '\n') {
                rc = 0; /* siguiente parte */
                break;
            }
            rc = -1;
            break;
        }
        if (dlen > patlen - 1) {
            size_t safe = dlen - (patlen - 1);
            if (u && u->out_fd >= 0 && safe > 0) {
                if (write_all_fd(u->out_fd, data, safe) != 0) u->failed = 1;
            }
            memmove(data, data + safe, dlen - safe);
            dlen -= safe;
        }
        if (dlen >= MP_BUF) { rc = -1; break; }
        ssize_t n = body_read_some(b, data + dlen, MP_BUF - dlen);
        if (n <= 0) { rc = -1; break; }
        dlen += (size_t)n;
    }
    free(data);
    return rc;
}

static void handle_upload(int fd, Body *b, const char *ctype, long long clen) {
    const char *bp = ctype ? strcasestr(ctype, "boundary=") : NULL;
    if (!bp) {
        send_text(fd, 400, "falta boundary multipart");
        return;
    }
    bp += 9;
    char boundary[220];
    size_t bn = 0;
    if (*bp == '"') {
        bp++;
        while (*bp && *bp != '"' && bn + 1 < sizeof boundary) boundary[bn++] = *bp++;
    } else {
        while (*bp && *bp != ';' && *bp != ' ' && *bp != '\r' && *bp != '\n' &&
               bn + 1 < sizeof boundary)
            boundary[bn++] = *bp++;
    }
    boundary[bn] = 0;
    if (!boundary[0]) {
        send_text(fd, 400, "boundary inválido");
        return;
    }
    char msgs[MSG_MAX] = "";
    char delim[240];
    snprintf(delim, sizeof delim, "--%s", boundary);

    /* Primera línea: debe ser el boundary inicial (o final si viene vacío). */
    char line[4096];
    if (body_read_line(b, line, sizeof line) != 0 ||
        strncmp(line, delim, strlen(delim)) != 0) {
        logmsg("multipart inválido");
        send_text(fd, 400, "multipart inválido");
        return;
    }
    size_t dl = strlen(delim);
    int final = (line[dl] == '-' && line[dl + 1] == '-');
    int parts = 0;
    while (!final) {
        char cd[2048] = "";
        for (;;) {
            if (body_read_line(b, line, sizeof line) != 0) {
                send_text(fd, 400, "multipart truncado");
                return;
            }
            if (!line[0]) break;
            if (strncasecmp(line, "Content-Disposition:", 20) == 0) {
                snprintf(cd, sizeof cd, "%s", line);
            }
        }
        char raw[MSG_MAX];
        int has_file = mp_get_filename(cd, raw, sizeof raw);
        char clean[MSG_MAX] = "";
        int reject = 0;
        int fdout = -1;
        char temp[1200] = "", dest[1200] = "";
        if (has_file) {
            /* Algunos navegadores mandan ruta: quedarnos con el basename. */
            const char *base = raw;
            for (const char *q = raw; *q; q++)
                if (*q == '/' || *q == '\\') base = q + 1;
            snprintf(clean, sizeof clean, "%s", base);
            parts++;
            if (!safe_name(clean)) {
                reject = 1;
                add_msg(msgs, sizeof msgs, "Nombre inválido: %.80s", raw);
            } else if (!ends_ext(clean)) {
                reject = 1;
                add_msg(msgs, sizeof msgs, "No es .epub/.pdf: %.80s", clean);
            } else {
                book_path(clean, dest, sizeof dest);
                struct stat st;
                if (lstat(dest, &st) == 0) {
                    reject = 1;
                    add_msg(msgs, sizeof msgs, "Ya existe: %.80s", clean);
                } else {
                    snprintf(temp, sizeof temp, "%s/.notbook-web-%ld-%u.nbtmp",
                             g_books, (long)getpid(), ++g_tmp_seq);
                    fdout = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                    if (fdout < 0) {
                        reject = 1;
                        add_msg(msgs, sizeof msgs, "No se pudo crear temporal");
                    }
                }
            }
        }
        Upload u;
        memset(&u, 0, sizeof u);
        u.out_fd = fdout;
        u.reject = reject;
        snprintf(u.temp, sizeof u.temp, "%s", temp);
        snprintf(u.dest, sizeof u.dest, "%s", dest);
        int pr = upload_part(b, boundary, &u, msgs, sizeof msgs);
        if (fdout >= 0) {
            if (pr < 0 || u.failed) {
                close(fdout);
                unlink(temp);
                add_msg(msgs, sizeof msgs, "Error al subir: %.80s", clean);
            } else {
                if (fsync(fdout) != 0) u.failed = 1;
                if (close(fdout) != 0) u.failed = 1;
                if (!u.failed && rename(temp, dest) == 0) {
                    fsync_dir();
                    add_msg(msgs, sizeof msgs, "Subido: %.80s", clean);
                } else {
                    unlink(temp);
                    add_msg(msgs, sizeof msgs, "Error al guardar: %.80s", clean);
                }
            }
        }
        if (pr < 0) {
            send_text(fd, 400, "multipart inválido o interrumpido");
            return;
        }
        if (pr == 1) final = 1;
    }
    if (parts == 0) add_msg(msgs, sizeof msgs, "No se recibió ningún archivo");
    send_redirect(fd, msgs[0] ? msgs : "Subida terminada");
}

/* ------------------------------------------------------------------ */
/* Descarga                                                            */
/* ------------------------------------------------------------------ */

static void handle_download(int fd, const char *query) {
    char name[MSG_MAX] = "";
    if (query) {
        const char *p = strstr(query, "name=");
        if (p) {
            const char *v = p + 5;
            const char *amp = strchr(v, '&');
            size_t n = amp ? (size_t)(amp - v) : strlen(v);
            url_decode(v, n, name, sizeof name);
        }
    }
    if (!safe_name(name) || !ends_ext(name)) {
        send_text(fd, 404, "no encontrado");
        return;
    }
    char path[1200];
    book_path(name, path, sizeof path);
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_text(fd, 404, "no encontrado");
        return;
    }
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) {
        send_text(fd, 404, "no encontrado");
        return;
    }
    size_t n = strlen(name);
    const char *ct = (n > 4 && strcasecmp(name + n - 4, ".pdf") == 0)
                         ? "application/pdf" : "application/epub+zip";
    char disp[600];
    Buf enc = {0};
    buf_urlencode(&enc, name);
    snprintf(disp, sizeof disp, "attachment; filename*=UTF-8''%s", enc.p ? enc.p : "");
    buf_free(&enc);
    char hdr[1024];
    int hn = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                      "Content-Length: %lld\r\nContent-Disposition: %s\r\n"
                      "Connection: close\r\nCache-Control: no-store\r\n\r\n",
                      ct, (long long)st.st_size, disp);
    if (hn > 0) send_all(fd, hdr, (size_t)hn);
    unsigned char buf[32768];
    for (;;) {
        ssize_t r = read(f, buf, sizeof buf);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        if (send_all(fd, buf, (size_t)r) != 0) break;
    }
    close(f);
}

/* ------------------------------------------------------------------ */
/* Servidor                                                            */
/* ------------------------------------------------------------------ */

static void serve_client(int fd) {
    struct timeval tv = { 300, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char *head = malloc(HEAD_MAX);
    if (!head) { close(fd); return; }
    const unsigned char *extra = NULL;
    size_t extralen = 0;
    ssize_t hlen = read_headers(fd, head, HEAD_MAX, &extra, &extralen);
    if (hlen <= 0) {
        send_text(fd, 400, "solicitud inválida");
        free(head);
        close(fd);
        return;
    }
    /* Línea de request */
    char *line_end = strstr(head, "\r\n");
    if (!line_end) {
        send_text(fd, 400, "solicitud inválida");
        free(head);
        close(fd);
        return;
    }
    *line_end = 0;
    char method[16] = "", target[2048] = "", proto[16] = "";
    if (sscanf(head, "%15s %2047s %15s", method, target, proto) < 2) {
        send_text(fd, 400, "solicitud inválida");
        free(head);
        close(fd);
        return;
    }
    char *query = strchr(target, '?');
    if (query) { *query++ = 0; }
    long long clen = 0;
    char ctype[512] = "";
    int expect_continue = 0;
    char *hp = line_end + 2;
    while (*hp) {
        char *eol = strstr(hp, "\r\n");
        if (!eol || eol == hp) break;
        *eol = 0;
        if (strncasecmp(hp, "Content-Length:", 15) == 0) {
            clen = atoll(hp + 15);
            if (clen < 0) clen = 0;
        } else if (strncasecmp(hp, "Content-Type:", 13) == 0) {
            const char *v = hp + 13;
            while (*v == ' ' || *v == '\t') v++;
            snprintf(ctype, sizeof ctype, "%s", v);
        } else if (strncasecmp(hp, "Expect:", 7) == 0 &&
                   strcasestr(hp + 7, "100-continue")) {
            expect_continue = 1;
        }
        hp = eol + 2;
    }
    if (expect_continue)
        send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);

    Body body;
    body_init(&body, fd, extra, extralen, clen);
    free(head);

    if (strcmp(method, "GET") == 0) {
        if (strcmp(target, "/") == 0) {
            handle_index(fd, query);
        } else if (strcmp(target, "/download") == 0) {
            handle_download(fd, query);
        } else if (strcmp(target, "/favicon.ico") == 0) {
            send_response(fd, 404, "text/plain", "", 0);
        } else {
            send_text(fd, 404, "no encontrado");
        }
    } else if (strcmp(method, "POST") == 0) {
        if (strcmp(target, "/upload") == 0) {
            handle_upload(fd, &body, ctype, clen);
        } else if (strcmp(target, "/delete") == 0) {
            handle_delete(fd, &body);
        } else if (strcmp(target, "/rename") == 0) {
            handle_rename(fd, &body);
        } else {
            send_text(fd, 404, "no encontrado");
        }
    } else {
        send_text(fd, 405, "método no permitido");
    }
    close(fd);
}

int main(void) {
    const char *env = getenv("NOTBOOK_BOOKS_DIR");
    if (env && *env) g_books = env;
    int port = DEFAULT_PORT;
    env = getenv("NOTBOOK_WEB_PORT");
    if (env && atoi(env) > 0 && atoi(env) < 65536) port = atoi(env);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    mkdir(g_books, 0755);

    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { logmsg("socket: %s", strerror(errno)); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        logmsg("bind :%d: %s", port, strerror(errno));
        close(s);
        return 1;
    }
    if (listen(s, 8) != 0) {
        logmsg("listen: %s", strerror(errno));
        close(s);
        return 1;
    }
    logmsg("escuchando en puerto %d, libros en %s", port, g_books);
    while (!g_quit) {
        struct pollfd p = { s, POLLIN, 0 };
        int r = poll(&p, 1, 1000);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) continue;
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        if (g_quit) { close(c); break; }
        serve_client(c);
    }
    close(s);
    return 0;
}
