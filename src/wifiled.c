/*
 * notbook-wifiled — indicador LED de WiFi (b43) dirigido por estado real de
 * conexión, independiente del lector.
 *
 * Hardware verificado en la HP Mini 110-1000: un único LED de clase
 *   /sys/class/leds/b43-phy0::radio
 * con max_brightness=255 y triggers de radio/actividad; no existe un trigger
 * de parpadeo por temporizador ni un estado "oscuro" independiente.
 * En la HP Mini el LED es bicolor (azul = radio encendida, ámbar = wireless
 * apagado, según el manual y las pruebas del proyecto):
 *   - deshabilitada/sin señal: trigger none + brightness 0 (ámbar fijo)
 *   - conectada (asociada + IPv4): trigger none + brightness 255 (azul fijo)
 *   - encendida sin conexión: parpadeo lento (alterna 255/0 cada 900 ms)
 *   - conectando/reconectando/DHCP: parpadeo rápido (cada 300 ms) durante
 *     una ventana de gracia de 8 s; luego lento si sigue sin conexión
 * El daemon toma siempre trigger=none para que otros triggers no lo pisen.
 * Parpadea sólo en estados transitorios/sin conexión: conectada o apagada
 * quedan en poll() indefinido (cero wakeups en reposo).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RUN_DIR "/run/notbook"
#define OFF_MARK RUN_DIR "/wifi_off"
#define STATE_FILE RUN_DIR "/wifiled.state"
#define CONNECT_GRACE_MS 8000
#define BLINK_FAST_MS 300
#define BLINK_SLOW_MS 900

enum {
    ST_UNAVAILABLE = 0,
    ST_DISABLED,
    ST_NOT_CONNECTED,
    ST_CONNECTING,
    ST_CONNECTED
};

static int g_quit = 0;
static int g_reload = 0;

static void on_term(int s) { (void)s; g_quit = 1; }
static void on_reload(int s) { (void)s; g_reload = 1; }

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void logmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "wifiled: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

static int read_file_str(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    size_t l = strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r' ||
                     buf[l - 1] == ' ' || buf[l - 1] == '\t'))
        buf[--l] = 0;
    return 0;
}

static int read_int_str(const char *path, int def) {
    char buf[64];
    if (read_file_str(path, buf, sizeof buf) != 0) return def;
    return atoi(buf);
}

static int write_file_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    int ok = (n == (ssize_t)strlen(val)) ? 0 : -1;
    close(fd);
    return ok;
}

static const char *state_name(int st) {
    switch (st) {
    case ST_UNAVAILABLE: return "unavailable";
    case ST_DISABLED: return "disabled";
    case ST_NOT_CONNECTED: return "not_connected";
    case ST_CONNECTING: return "connecting";
    case ST_CONNECTED: return "connected";
    default: return "?";
    }
}

static void find_iface(char *out, size_t sz) {
    out[0] = 0;
    DIR *d = opendir("/sys/class/net");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "wlan", 4) == 0 ||
            strncmp(de->d_name, "wlp", 3) == 0) {
            snprintf(out, sz, "%s", de->d_name);
            break;
        }
    }
    closedir(d);
}

static int find_led(char *out, size_t sz) {
    out[0] = 0;
    DIR *d = opendir("/sys/class/leds");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        if (n[0] == '.') continue;
        int match = strstr(n, "wifi") || strstr(n, "wlan") ||
                    strstr(n, "wireless") || strstr(n, "wless") ||
                    strstr(n, "::radio") || strstr(n, "phy");
        if (!match) continue;
        char bpath[256];
        snprintf(bpath, sizeof bpath, "/sys/class/leds/%s/brightness", n);
        if (access(bpath, W_OK) != 0) continue;
        snprintf(out, sz, "/sys/class/leds/%s", n);
        closedir(d);
        return 1;
    }
    closedir(d);
    return 0;
}

static int wifi_rfkill_blocked(void) {
    int found = 0, blocked = 0;
    DIR *d = opendir("/sys/class/rfkill");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "rfkill", 6) != 0) continue;
        char path[320], type[32] = "";
        snprintf(path, sizeof path, "/sys/class/rfkill/%s/type", de->d_name);
        if (read_file_str(path, type, sizeof type) != 0) continue;
        if (strcasecmp(type, "wlan") != 0) continue;
        found = 1;
        snprintf(path, sizeof path, "/sys/class/rfkill/%s/soft", de->d_name);
        int soft = read_int_str(path, 0);
        snprintf(path, sizeof path, "/sys/class/rfkill/%s/hard", de->d_name);
        int hard = read_int_str(path, 0);
        if (soft || hard) blocked = 1;
    }
    closedir(d);
    return found && blocked;
}

static int iface_has_ipv4(const char *iface) {
    struct ifaddrs *ifs = NULL;
    int ok = 0;
    if (getifaddrs(&ifs) != 0) return 0;
    for (struct ifaddrs *ifa = ifs; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(ifa->ifa_name, iface) != 0) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (sin->sin_addr.s_addr != 0) { ok = 1; break; }
    }
    freeifaddrs(ifs);
    return ok;
}

static int iface_associated(const char *iface) {
    char path[256], buf[64];
    snprintf(path, sizeof path, "/sys/class/net/%s/operstate", iface);
    if (read_file_str(path, buf, sizeof buf) == 0 && strcmp(buf, "up") == 0)
        return 1;
    snprintf(path, sizeof path, "/sys/class/net/%s/carrier", iface);
    if (read_file_str(path, buf, sizeof buf) == 0 && strcmp(buf, "1") == 0)
        return 1;
    return 0;
}

static int iface_is_up(const char *iface) {
    char path[256], buf[64];
    snprintf(path, sizeof path, "/sys/class/net/%s/flags", iface);
    if (read_file_str(path, buf, sizeof buf) != 0) return 0;
    unsigned long flags = strtoul(buf, NULL, 0);
    return (flags & IFF_UP) != 0;
}

/* Estado base: sin ventana de gracia */
static int detect_base_state(char *led_path, size_t led_sz, int *have_led) {
    if (!find_led(led_path, led_sz)) {
        *have_led = 0;
        return ST_UNAVAILABLE;
    }
    *have_led = 1;
    if (access(OFF_MARK, F_OK) == 0) return ST_DISABLED;
    if (wifi_rfkill_blocked()) return ST_DISABLED;
    char iface[32];
    find_iface(iface, sizeof iface);
    if (!iface[0]) return ST_DISABLED;
    if (!iface_is_up(iface)) return ST_NOT_CONNECTED;
    if (iface_associated(iface) && iface_has_ipv4(iface))
        return ST_CONNECTED;
    return ST_CONNECTING; /* asociada sin IP o aún sin asociar */
}

static void led_set(const char *led, int *trigger_ready, int *last_bright,
                    int brightness) {
    if (!led || !led[0]) return;
    if (!*trigger_ready) {
        char tpath[300];
        snprintf(tpath, sizeof tpath, "%s/trigger", led);
        write_file_str(tpath, "none\n");
        *trigger_ready = 1;
        *last_bright = -1;
    }
    if (*last_bright != brightness) {
        char bpath[300], v[16];
        snprintf(bpath, sizeof bpath, "%s/brightness", led);
        snprintf(v, sizeof v, "%d\n", brightness);
        if (write_file_str(bpath, v) == 0)
            *last_bright = brightness;
    }
}

static void write_state_file(int st, int have_led, const char *led,
                             const char *iface) {
    char buf[512];
    int n = snprintf(buf, sizeof buf,
                     "state=%s\nled=%s\nled_path=%s\niface=%s\ntime_ms=%llu\n",
                     state_name(st), have_led ? "yes" : "no",
                     led ? led : "", iface ? iface : "",
                     (unsigned long long)mono_ms());
    int fd = open(STATE_FILE ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (write(fd, buf, (size_t)n) == (ssize_t)n) {
        close(fd);
        rename(STATE_FILE ".tmp", STATE_FILE);
    } else {
        close(fd);
    }
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_reload;
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    mkdir(RUN_DIR, 0755);

    int rfkill_fd = open("/dev/rfkill", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int net_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        NETLINK_ROUTE);
    if (net_fd >= 0) {
        struct sockaddr_nl nlsa;
        memset(&nlsa, 0, sizeof nlsa);
        nlsa.nl_family = AF_NETLINK;
        nlsa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
        if (bind(net_fd, (struct sockaddr *)&nlsa, sizeof nlsa) != 0) {
            close(net_fd);
            net_fd = -1;
        }
    }
    int uev_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                        NETLINK_KOBJECT_UEVENT);
    if (uev_fd >= 0) {
        struct sockaddr_nl nlsa;
        memset(&nlsa, 0, sizeof nlsa);
        nlsa.nl_family = AF_NETLINK;
        nlsa.nl_groups = 1;
        if (bind(uev_fd, (struct sockaddr *)&nlsa, sizeof nlsa) != 0) {
            close(uev_fd);
            uev_fd = -1;
        }
    }
    int ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino_fd >= 0) {
        inotify_add_watch(ino_fd, RUN_DIR,
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM |
                          IN_CLOSE_WRITE | IN_ATTRIB);
        inotify_add_watch(ino_fd, "/sys/class/leds",
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
        inotify_add_watch(ino_fd, "/sys/class/net",
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
        inotify_add_watch(ino_fd, "/sys/class/rfkill",
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
    }

    char led[256] = "";
    int have_led = 0;
    int led_trigger_ready = 0;
    int led_last_bright = -1;
    int state = -1;
    int last_base = -1;
    uint64_t grace_start = 0;
    uint64_t next_toggle = 0;
    int blink_phase = 0;
    int need_eval = 1;

    while (!g_quit) {
        uint64_t now = mono_ms();
        if (g_reload) {
            g_reload = 0;
            need_eval = 1;
        }
        if (need_eval) {
            need_eval = 0;
            char new_led[256] = "";
            int new_have = 0;
            int base = detect_base_state(new_led, sizeof new_led, &new_have);
            if (new_have && strcmp(new_led, led) != 0) {
                snprintf(led, sizeof led, "%s", new_led);
                led_trigger_ready = 0;
                led_last_bright = -1;
            } else if (!new_have) {
                led[0] = 0;
            }
            have_led = new_have;

            int new_state;
            if (base == ST_DISABLED || base == ST_UNAVAILABLE) {
                grace_start = 0;
                new_state = base;
            } else if (base == ST_CONNECTED) {
                grace_start = 0;
                new_state = ST_CONNECTED;
            } else {
                /* base ST_CONNECTING o ST_NOT_CONNECTED */
                if (last_base != base || state == ST_DISABLED ||
                    state == ST_CONNECTED || state == ST_UNAVAILABLE ||
                    state < 0 || grace_start == 0)
                    grace_start = now;
                new_state = (now - grace_start < CONNECT_GRACE_MS)
                                ? ST_CONNECTING : ST_NOT_CONNECTED;
            }
            last_base = base;
            if (new_state != state) {
                int old = state;
                state = new_state;
                if (old != state) {
                    logmsg("estado %s -> %s (led=%s)",
                           old < 0 ? "init" : state_name(old),
                           state_name(state), have_led ? led : "ninguno");
                    char iface[32];
                    find_iface(iface, sizeof iface);
                    write_state_file(state, have_led, led, iface);
                }
                if (state == ST_CONNECTED && have_led) {
                    led_set(led, &led_trigger_ready, &led_last_bright, 255);
                } else if (state == ST_DISABLED && have_led) {
                    led_set(led, &led_trigger_ready, &led_last_bright, 0);
                } else if (have_led &&
                           (state == ST_CONNECTING || state == ST_NOT_CONNECTED)) {
                    blink_phase = 0;
                    led_set(led, &led_trigger_ready, &led_last_bright, 255);
                    next_toggle = now + ((state == ST_CONNECTING)
                                             ? BLINK_FAST_MS : BLINK_SLOW_MS);
                }
            }
        }

        now = mono_ms();
        /* Fin de ventana de gracia: reevaluar (pasa de rápido a lento) */
        if (state == ST_CONNECTING && grace_start &&
            now - grace_start >= CONNECT_GRACE_MS &&
            last_base != ST_CONNECTED && last_base != ST_DISABLED &&
            last_base != ST_UNAVAILABLE) {
            need_eval = 1;
            continue;
        }
        /* Parpadeo */
        if ((state == ST_CONNECTING || state == ST_NOT_CONNECTED) &&
            have_led && now >= next_toggle) {
            blink_phase = !blink_phase;
            led_set(led, &led_trigger_ready, &led_last_bright,
                    blink_phase ? 255 : 0);
            next_toggle = now + ((state == ST_CONNECTING)
                                     ? BLINK_FAST_MS : BLINK_SLOW_MS);
        }

        int timeout = -1;
        if (state == ST_CONNECTING || state == ST_NOT_CONNECTED) {
            uint64_t deadline = next_toggle;
            if (state == ST_CONNECTING && grace_start) {
                uint64_t ge = grace_start + CONNECT_GRACE_MS;
                if (ge < deadline) deadline = ge;
            }
            long d = (long)(deadline - now);
            timeout = d <= 0 ? 0 : (d > 60000 ? 60000 : (int)d);
        } else if (state == ST_UNAVAILABLE) {
            /* Sin LED (b43 aún no cargado o driver ausente): reintento
               acotado sólo mientras no hay LED; en operación no ocurre. */
            timeout = 2000;
        }

        struct pollfd pfds[4];
        int nfds = 0;
        int p_rf = -1, p_net = -1, p_uev = -1, p_ino = -1;
        if (rfkill_fd >= 0) { p_rf = nfds; pfds[nfds].fd = rfkill_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (net_fd >= 0) { p_net = nfds; pfds[nfds].fd = net_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (uev_fd >= 0) { p_uev = nfds; pfds[nfds].fd = uev_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (ino_fd >= 0) { p_ino = nfds; pfds[nfds].fd = ino_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        int r = poll(pfds, (nfds_t)nfds, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            continue;
        }
        if (r == 0) continue;
        if (p_rf >= 0 && (pfds[p_rf].revents & POLLIN)) {
            struct {
                uint32_t idx;
                uint8_t type, op, soft, hard;
            } __attribute__((packed)) ev;
            while (read(rfkill_fd, &ev, sizeof ev) > 0) {}
            need_eval = 1;
        }
        if (p_net >= 0 && (pfds[p_net].revents & POLLIN)) {
            char buf[4096];
            while (recv(net_fd, buf, sizeof buf, 0) > 0) {}
            need_eval = 1;
        }
        if (p_uev >= 0 && (pfds[p_uev].revents & POLLIN)) {
            char buf[2048];
            ssize_t n;
            while ((n = recv(uev_fd, buf, sizeof buf, 0)) > 0) {
                if (memmem(buf, (size_t)n, "subsystem=leds", 14) ||
                    memmem(buf, (size_t)n, "subsystem=net", 13) ||
                    memmem(buf, (size_t)n, "subsystem=rfkill", 16))
                    need_eval = 1;
            }
        }
        if (p_ino >= 0 && (pfds[p_ino].revents & POLLIN)) {
            char buf[4096] __attribute__((aligned(4)));
            ssize_t n;
            int relevant = 0;
            while ((n = read(ino_fd, buf, sizeof buf)) > 0) {
                size_t off = 0;
                while (off + sizeof(struct inotify_event) <= (size_t)n) {
                    struct inotify_event *ie = (struct inotify_event *)(buf + off);
                    if (ie->len > 0) {
                        if (strcmp(ie->name, "wifi_off") == 0 ||
                            strstr(ie->name, "wlan") ||
                            strstr(ie->name, "rfkill") ||
                            strstr(ie->name, "b43") ||
                            strstr(ie->name, "phy"))
                            relevant = 1;
                    } else {
                        relevant = 1;
                    }
                    off += sizeof(struct inotify_event) + ie->len;
                }
            }
            if (relevant) need_eval = 1;
        }
    }
    if (rfkill_fd >= 0) close(rfkill_fd);
    if (net_fd >= 0) close(net_fd);
    if (uev_fd >= 0) close(uev_fd);
    if (ino_fd >= 0) close(ino_fd);
    return 0;
}
