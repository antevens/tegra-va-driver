// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "shim-scope.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int active = -1;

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

__attribute__((constructor(101))) static void init(void) {
    active = detect();
}

int shim_active(void) {
    if (active < 0)
        active = detect();
    return active;
}
