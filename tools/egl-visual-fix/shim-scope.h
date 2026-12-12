// SPDX-License-Identifier: MIT
// Which processes the preload shim acts in. Chromium-based browsers load it in
// every process via LD_PRELOAD, but only the GPU process needs it; everywhere
// else (notably the browser process, which handles X11 input, clipboard and
// drag-and-drop) every hook passes straight through. EGL_VISUAL_FIX_ALL_PROCESSES
// makes it act in any process (for non-Chromium clients and tests).
#pragma once
int shim_active(void);
