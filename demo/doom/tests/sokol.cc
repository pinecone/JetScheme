// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#define SOKOL_DUMMY_BACKEND
#define SOKOL_GFX_IMPL
#define SOKOL_LOG_IMPL
#include "sokol/sokol_app.h"
#include "sokol/sokol_gfx.h"
#include "sokol/sokol_glue.h"
#include "sokol/sokol_log.h"

#include <cstdlib>

// The headless frame loop must never request a window or a swapchain.
int sapp_width() { std::abort(); }
int sapp_height() { std::abort(); }
void sapp_set_window_title(const char*) { std::abort(); }
void sapp_request_quit() { std::abort(); }
sg_environment sglue_environment() { std::abort(); }
sg_swapchain sglue_swapchain() { std::abort(); }
