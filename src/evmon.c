/*
 * notbook-evmon — vigila /dev/input/event* para teclas de brillo, botón de
 * encendido y switch de tapa (lid). Ejecuta scripts del sistema; no necesita
 * daemon de acpid ni Xorg.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_DEVS 32
#define BRIGHT_DOWN 224
#define BRIGHT_UP   225
#define KEY_POWER_  116

typedef struct {
    int fd;
    char name[64];
    int has_lid;
    int has_keys;
    int lid_state;
} Dev;

static Dev devs[MAX_DEVS];
static int ndevs = 0;
static volatile sig_atomic_t quit = 0;

static void on_sig(int s) { (void)s; quit = 1; }

static int bit_set(const unsigned long *bits, int code) {
    return (bits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL;
}

static void spawn(const char *prog, const char *arg) {
    pid_t pid = fork();
    if (pid == 0) {
        execl(prog, prog, arg, (char *)NULL);
        _exit(127);
    }
}

static int open_dev(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    unsigned long evbits[(EV_MAX / (8 * sizeof(long))) + 1];
    memset(evbits, 0, sizeof evbits);
    if (ioctl(fd, EVIOCGBIT(0, sizeof evbits), evbits) < 0) { close(fd); return -1; }
    int has_lid = 0, has_keys = 0;
    if (bit_set(evbits, EV_SW)) {
        unsigned long swbits[(SW_MAX / (8 * sizeof(long))) + 1];
        memset(swbits, 0, sizeof swbits);
        if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof swbits), swbits) >= 0 && bit_set(swbits, SW_LID))
            has_lid = 1;
    }
    if (bit_set(evbits, EV_KEY)) {
        unsigned long keybits[(KEY_MAX / (8 * sizeof(long))) + 1];
        memset(keybits, 0, sizeof keybits);
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybits), keybits) >= 0 &&
            (bit_set(keybits, BRIGHT_DOWN) || bit_set(keybits, BRIGHT_UP) ||
             bit_set(keybits, KEY_POWER_)))
            has_keys = 1;
    }
    if (!has_lid && !has_keys) { close(fd); return -1; }
    if (ndevs >= MAX_DEVS) { close(fd); return -1; }
    Dev *d = &devs[ndevs++];
    memset(d, 0, sizeof *d);
    d->fd = fd;
    d->has_lid = has_lid;
    d->has_keys = has_keys;
    d->lid_state = -1;
    ioctl(fd, EVIOCGNAME(sizeof d->name - 1), d->name);
    /* estado inicial del switch */
    unsigned long swstate[(SW_MAX / (8 * sizeof(long))) + 1];
    memset(swstate, 0, sizeof swstate);
    if (has_lid && ioctl(fd, EVIOCGSW(sizeof swstate), swstate) >= 0)
        d->lid_state = bit_set(swstate, SW_LID) ? 1 : 0;
    fprintf(stderr, "evmon: %s (%s%s)\n", path, d->name, has_lid ? ", lid" : "");
    return 0;
}

/* cerrar todo y reabrir cuando cambia la lista de nodos */
static void rescan(void) {
    for (int i = 0; i < ndevs; i++)
        if (devs[i].fd >= 0) close(devs[i].fd);
    ndevs = 0;
    for (int n = 0; n < 64; n++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/input/event%d", n);
        if (access(path, R_OK) != 0) continue;
        open_dev(path);
    }
}

static void handle_event(Dev *d, const struct input_event *ev) {
    if (ev->type == EV_SW && ev->code == SW_LID) {
        int closed = ev->value ? 1 : 0;
        if (closed != d->lid_state) {
            d->lid_state = closed;
            fprintf(stderr, "evmon: lid %s\n", closed ? "cerrada" : "abierta");
            if (closed) spawn("/usr/local/bin/notbook-power", "lid");
        }
    } else if (ev->type == EV_KEY && ev->value == 1) {
        if (ev->code == BRIGHT_DOWN) spawn("/usr/local/bin/notbook-brightness", "-10");
        else if (ev->code == BRIGHT_UP) spawn("/usr/local/bin/notbook-brightness", "+10");
        else if (ev->code == KEY_POWER_) spawn("/usr/local/bin/notbook-power", "poweroff");
    }
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    int last_rescan = -10;
    rescan();
    while (!quit) {
        struct pollfd pfds[MAX_DEVS];
        for (int i = 0; i < ndevs; i++) {
            pfds[i].fd = devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int r = poll(pfds, (nfds_t)ndevs, 2000);
        if (r > 0) {
            for (int i = 0; i < ndevs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;
                struct input_event evs[32];
                ssize_t n = read(devs[i].fd, evs, sizeof evs);
                if (n <= 0) continue;
                int count = (int)(n / (ssize_t)sizeof(struct input_event));
                for (int j = 0; j < count; j++) handle_event(&devs[i], &evs[j]);
            }
        }
        last_rescan++;
        if (last_rescan >= 2) {
            last_rescan = 0;
            /* solo reescanear si cambió la cantidad de nodos */
            int count = 0;
            for (int n = 0; n < 64; n++) {
                char path[64];
                snprintf(path, sizeof path, "/dev/input/event%d", n);
                if (access(path, R_OK) == 0) count++;
            }
            if (count != ndevs) rescan();
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
    for (int i = 0; i < ndevs; i++)
        if (devs[i].fd >= 0) close(devs[i].fd);
    return 0;
}
