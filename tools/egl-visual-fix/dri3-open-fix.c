// SPDX-License-Identifier: MIT
//
// Part of the preload shim: answers DRI3Open (X11) with an NVIDIA render node.
//
// Chromium's X11 platform obtains its GBM device only via DRI3Open, and native
// pixmaps (and with them hardware video frames) are disabled without one.
// NVIDIA's Jetson X server advertises DRI3 but answers Open with BadMatch.
// This replaces a DRI3Open request with a harmless request (to keep sequence
// numbers in step) and answers it with an fd for a render node opened at
// startup (before a sandbox engages): /dev/dri/renderD129 or $DRI3_OPEN_FIX_DEVICE.
#define _GNU_SOURCE
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/dri3.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "shim-scope.h"

static int device_fd = -1, verbose, dri3_major = -1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t fake[16];
static unsigned fakes;

// Set up on first use in the GPU process (not at load: Chromium forks the GPU
// process from a zygote). Chromium opens its GBM device before its sandbox
// engages, so the X connection and render node can still be opened here.
static void setup(void) {
    verbose = getenv("EGL_VISUAL_FIX_DEBUG") != NULL;
    if (getenv("DRI3_OPEN_FIX_DISABLE"))
        return;
    // Look up DRI3's major opcode on a private connection, so no request is
    // ever added to the client's own connection (whose sequence numbers the
    // client tracks).
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (c && !xcb_connection_has_error(c)) {
        const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_dri3_id);
        if (ext && ext->present)
            dri3_major = ext->major_opcode;
    }
    if (c)
        xcb_disconnect(c);
    if (dri3_major < 0)
        return;
    const char *path = getenv("DRI3_OPEN_FIX_DEVICE");
    device_fd = open(path ? path : "/dev/dri/renderD129", O_RDWR | O_CLOEXEC);
}
static int ready(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static pid_t setup_pid;
    if (!shim_active())
        return 0;
    if (setup_pid != getpid()) { // A forked child needs its own setup.
        once = (pthread_once_t)PTHREAD_ONCE_INIT;
        setup_pid = getpid();
    }
    pthread_once(&once, setup);
    return device_fd >= 0;
}

static int take_fake(uint64_t sequence) {
    int found = 0;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < fakes; i++)
        if (fake[i] == sequence) {
            fake[i] = fake[--fakes];
            found = 1;
            break;
        }
    pthread_mutex_unlock(&lock);
    return found;
}

static void *fabricate(uint64_t sequence) {
    // A DRI3 Open reply: 32-byte header with nfd = 1, followed by the fd.
    xcb_dri3_open_reply_t *reply = calloc(1, sizeof(*reply) + sizeof(int));
    reply->response_type = 1; // X11 reply
    reply->nfd = 1;
    reply->sequence = (uint16_t)sequence;
    reply->length = 0;
    int fd = fcntl(device_fd, F_DUPFD_CLOEXEC, 0);
    memcpy(reply + 1, &fd, sizeof(fd));
    if (verbose)
        fprintf(stderr, "egl-visual-fix: answered DRI3Open (sequence %llu) with a render node fd\n",
                (unsigned long long)sequence);
    return reply;
}

static int is_dri3_open(xcb_connection_t *c, const struct iovec *vector, const xcb_protocol_request_t *req) {
    (void)c;
    if (!req || !ready())
        return 0;
    if (req->ext == &xcb_dri3_id)
        return req->opcode == XCB_DRI3_OPEN;
    if (req->ext || !vector || !vector[0].iov_base || vector[0].iov_len < 2)
        return 0;
    // Pre-serialized requests (Chromium): match the major and minor opcodes.
    const uint8_t *header = vector[0].iov_base;
    return header[0] == dri3_major && header[1] == XCB_DRI3_OPEN;
}

static uint64_t substitute(xcb_connection_t *c) {
    // Any request with a reply keeps the sequence numbers consistent.
    uint64_t sequence = xcb_get_input_focus(c).sequence;
    pthread_mutex_lock(&lock);
    if (fakes < sizeof(fake) / sizeof(fake[0]))
        fake[fakes++] = sequence;
    pthread_mutex_unlock(&lock);
    return sequence;
}

unsigned int xcb_send_request(xcb_connection_t *c, int flags, struct iovec *vector,
                              const xcb_protocol_request_t *req) {
    static unsigned int (*next)(xcb_connection_t *, int, struct iovec *, const xcb_protocol_request_t *);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_send_request");
    if (is_dri3_open(c, vector, req))
        return (unsigned int)substitute(c);
    return next(c, flags, vector, req);
}

uint64_t xcb_send_request64(xcb_connection_t *c, int flags, struct iovec *vector,
                            const xcb_protocol_request_t *req) {
    static uint64_t (*next)(xcb_connection_t *, int, struct iovec *, const xcb_protocol_request_t *);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_send_request64");
    if (is_dri3_open(c, vector, req))
        return substitute(c);
    return next(c, flags, vector, req);
}

unsigned int xcb_send_request_with_fds(xcb_connection_t *c, int flags, struct iovec *vector,
                                       const xcb_protocol_request_t *req, unsigned int num_fds, int *fds) {
    static unsigned int (*next)(xcb_connection_t *, int, struct iovec *, const xcb_protocol_request_t *,
                                unsigned int, int *);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_send_request_with_fds");
    if (!num_fds && is_dri3_open(c, vector, req))
        return (unsigned int)substitute(c);
    return next(c, flags, vector, req, num_fds, fds);
}

void *xcb_wait_for_reply(xcb_connection_t *c, unsigned int request, xcb_generic_error_t **e) {
    static void *(*next)(xcb_connection_t *, unsigned int, xcb_generic_error_t **);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_wait_for_reply");
    void *reply = next(c, request, e);
    if (fakes && take_fake(request)) {
        free(reply);
        if (e)
            *e = NULL;
        return fabricate(request);
    }
    return reply;
}

void *xcb_wait_for_reply64(xcb_connection_t *c, uint64_t request, xcb_generic_error_t **e) {
    static void *(*next)(xcb_connection_t *, uint64_t, xcb_generic_error_t **);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_wait_for_reply64");
    void *reply = next(c, request, e);
    if (fakes && take_fake(request)) {
        free(reply);
        if (e)
            *e = NULL;
        return fabricate(request);
    }
    return reply;
}

int xcb_poll_for_reply(xcb_connection_t *c, unsigned int request, void **reply, xcb_generic_error_t **e) {
    static int (*next)(xcb_connection_t *, unsigned int, void **, xcb_generic_error_t **);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_poll_for_reply");
    int done = next(c, request, reply, e);
    if (done && fakes && take_fake(request)) {
        free(*reply);
        if (e)
            *e = NULL;
        *reply = fabricate(request);
    }
    return done;
}

int xcb_poll_for_reply64(xcb_connection_t *c, uint64_t request, void **reply, xcb_generic_error_t **e) {
    static int (*next)(xcb_connection_t *, uint64_t, void **, xcb_generic_error_t **);
    if (!next)
        next = dlsym(RTLD_NEXT, "xcb_poll_for_reply64");
    int done = next(c, request, reply, e);
    if (done && fakes && take_fake(request)) {
        free(*reply);
        if (e)
            *e = NULL;
        *reply = fabricate(request);
    }
    return done;
}
