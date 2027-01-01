/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Renderer-level façade for the Neptune host runtime.
 */

#ifndef NPT_RENDERER_H
#define NPT_RENDERER_H

#include "config.h"

#include <stddef.h>
#include <stdint.h>

#include "virgl_resource.h"
#include "virglrenderer.h"

struct npt_d3d_library;

#define NPT_RENDERER_THREAD_SYNC (1u << 0)
#define NPT_RENDERER_ASYNC_FENCE_CB (1u << 1)

typedef void (*npt_renderer_retire_fence_callback_type)(uint32_t ctx_id,
                                                         uint32_t ring_idx,
                                                         uint64_t fence_id);

struct npt_renderer_callbacks {
   virgl_log_callback_type debug_logger;
   npt_renderer_retire_fence_callback_type retire_fence;
};

/* The capset: the structure in neptune_hw.h and, after it, room for the
 * list of D3D capabilities (NPT_CAPS_D3D_MAX in npt_caps.h).  Returns that
 * whole size, with or without a buffer: it is asked for before a back end
 * can be. */
size_t
npt_get_capset(void *capset, uint32_t flags);

/* The list to publish with the capset from now on, as a worker answered it
 * (npt_caps_worker_probe); copied.  In the process which answers for the
 * capset. */
void
npt_capset_set_d3d_caps(const void *list, size_t size);

/* In a worker made for the question: load the back end, ask it, unload.
 * Returns the bytes of the list written to out. */
size_t
npt_caps_worker_probe(void *out, size_t max);

bool
npt_renderer_init(uint32_t flags, const struct npt_renderer_callbacks *cbs);

void
npt_renderer_fini(void);

/* Returns NULL if not initialized. */
struct npt_d3d_library *
npt_renderer_get_library(void);

/* Renderer API.  Manages an internal context table keyed by ctx_id. */
bool
npt_renderer_create_context(uint32_t ctx_id,
                            uint32_t ctx_flags,
                            uint32_t nlen,
                            const char *name);

void
npt_renderer_destroy_context(uint32_t ctx_id);

int
npt_renderer_window(uint32_t ctx_id, uint32_t res_id, void *addr, uint64_t size);

bool
npt_renderer_submit_cmd(uint32_t ctx_id, void *cmd, uint32_t size);

bool
npt_renderer_submit_fence(uint32_t ctx_id,
                          uint32_t flags,
                          uint64_t ring_idx,
                          uint64_t fence_id);

bool
npt_renderer_create_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             uint64_t blob_id,
                             uint64_t blob_size,
                             uint32_t blob_flags,
                             enum virgl_resource_fd_type *out_fd_type,
                             int *out_res_fd,
                             uint32_t *out_map_info,
                             uint32_t *out_export_format);

bool
npt_renderer_import_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             enum virgl_resource_fd_type fd_type,
                             int fd,
                             uint64_t size);

void
npt_renderer_destroy_resource(uint32_t ctx_id, uint32_t res_id);

#endif /* NPT_RENDERER_H */
