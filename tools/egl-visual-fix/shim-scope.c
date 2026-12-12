// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "shim-scope.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int active = -1;
static pid_t active_pid;

static int detect(void) {
    if (getenv("EGL_VISUAL_FIX_ALL_PROCESSES"))
        return 1;
    char buffer[8192];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    for (ssize_t i = 0; i < n; i++)
        if (!buffer[i])
            buffer[i] = ' ';
    buffer[n] = 0;
    return strstr(buffer, "--type=gpu-process") != NULL;
}

// Decided per process: Chromium forks its GPU process from a zygote (and
// then rewrites its command line), so a value computed at load time would be
// the zygote's. Re-check whenever the process ID changes.
int shim_active(void) {
    pid_t pid = getpid();
    if (active < 0 || pid != active_pid) {
        active = detect();
        active_pid = pid;
    }
    return active;
}
