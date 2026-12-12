// SPDX-License-Identifier: MIT
//
// tegra-video-boost: raise NVDEC and VIC clocks while VA-API decoding is active.
//
// Jetson's load-based devfreq governor (tegra_wmark) keeps NVDEC and VIC near
// their lowest clock when a client decodes one picture at a time, as Chromium
// does, which halves 4K playback speed. The VA driver sends a datagram to this
// service at most twice a second while it decodes. While pings arrive, the
// engines' minimum clock is raised to their maximum; IDLE_MS after the last
// ping (pause, end of video, client exit or crash) it is restored.
//
// Under systemd the socket comes from tegra-video-boost.socket, so it outlives
// restarts of this service (package upgrades): drivers connect to it once, at
// initialization, and could not reconnect from inside a browser's sandbox.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define IDLE_MS 3000
#define MAX_DEVICES 8

struct device {
    char path[PATH_MAX];
    char original[32];
};
static struct device devices[MAX_DEVICES];
static int device_count, active;
static volatile sig_atomic_t stop;

static int read_value(const char *dir, const char *name, char *out, size_t size) {
    char path[PATH_MAX + 16];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    int ok = fgets(out, (int)size, f) != NULL;
    fclose(f);
    if (!ok)
        return -1;
    out[strcspn(out, "\n")] = 0;
    return 0;
}
static int write_value(const char *dir, const char *name, const char *value) {
    char path[PATH_MAX + 16];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    int ok = fputs(value, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}
// devfreq devices are named <address>.<engine>, e.g. 15480000.nvdec.
static void find_devices(void) {
    DIR *dir = opendir("/sys/class/devfreq");
    if (!dir)
        return;
    struct dirent *entry;
    while ((entry = readdir(dir)) && device_count < MAX_DEVICES) {
        const char *dot = strrchr(entry->d_name, '.');
        if (!dot || (strcmp(dot + 1, "nvdec") && strcmp(dot + 1, "vic")))
            continue;
        struct device *d = &devices[device_count];
        snprintf(d->path, sizeof(d->path), "/sys/class/devfreq/%s", entry->d_name);
        if (read_value(d->path, "min_freq", d->original, sizeof(d->original)) == 0)
            device_count++;
    }
    closedir(dir);
}
static void set_boost(int on) {
    if (on == active)
        return;
    for (int i = 0; i < device_count; i++) {
        char value[32];
        const char *target = devices[i].original;
        if (on && read_value(devices[i].path, "max_freq", value, sizeof(value)) == 0)
            target = value;
        if (write_value(devices[i].path, "min_freq", target))
            printf("%s: %s\n", devices[i].path, strerror(errno));
    }
    active = on;
    printf("boost %s\n", on ? "on" : "off");
    fflush(stdout);
}
static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
static void on_signal(int sig) {
    (void)sig;
    stop = 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    find_devices();
    if (!device_count) {
        printf("no NVDEC/VIC devfreq devices found\n");
        return 1;
    }
    const char *path = getenv("TEGRA_VIDEO_BOOST_SOCKET");
    if (!path)
        path = "/run/tegra-video-boost/socket";
    int sock = -1, activated = 0;
    // systemd socket activation (sd_listen_fds without libsystemd): fd 3.
    const char *pid = getenv("LISTEN_PID"), *fds = getenv("LISTEN_FDS");
    if (pid && fds && atol(pid) == (long)getpid() && atoi(fds) >= 1) {
        sock = 3;
        activated = 1;
        int flags = fcntl(sock, F_GETFD);
        if (flags >= 0)
            fcntl(sock, F_SETFD, flags | FD_CLOEXEC);
    } else {
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        if (strlen(path) >= sizeof(address.sun_path)) {
            printf("socket path too long\n");
            return 1;
        }
        strcpy(address.sun_path, path);
        char directory[sizeof(address.sun_path)];
        strcpy(directory, path);
        char *slash = strrchr(directory, '/');
        if (slash && slash != directory) {
            *slash = 0;
            mkdir(directory, 0755);
        }
        unlink(path);
        sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (sock < 0 || bind(sock, (struct sockaddr *)&address, sizeof(address))) {
            printf("%s: %s\n", path, strerror(errno));
            return 1;
        }
        chmod(path, 0666); // Pings carry no data; any local client may send them.
    }
    unsetenv("LISTEN_PID");
    unsetenv("LISTEN_FDS");
    unsetenv("LISTEN_FDNAMES");
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    printf("watching");
    for (int i = 0; i < device_count; i++)
        printf(" %s", strrchr(devices[i].path, '/') + 1);
    printf(" on %s%s\n", path, activated ? " (socket activation)" : "");

    long long last = 0;
    while (!stop) {
        int timeout = -1;
        if (active) {
            long long left = last + IDLE_MS - now_ms();
            timeout = left > 0 ? (int)left : 0;
        }
        struct pollfd p = {.fd = sock, .events = POLLIN};
        int n = poll(&p, 1, timeout);
        if (n < 0 && errno != EINTR)
            break;
        if (n > 0) {
            char buffer[16];
            while (recv(sock, buffer, sizeof(buffer), MSG_DONTWAIT) >= 0)
                ;
            last = now_ms();
            set_boost(1);
        } else if (active && now_ms() - last >= IDLE_MS) {
            set_boost(0);
        }
    }
    set_boost(0);
    // An activated socket belongs to systemd and stays bound for the clients.
    if (!activated) {
        close(sock);
        unlink(path);
    }
    return 0;
}
