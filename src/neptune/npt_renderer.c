/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_common.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef HAVE_DLFCN_H
#include <dlfcn.h>
#endif

#include "drm-uapi/virtgpu_drm.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune_hw.h"
#include "npt_context.h"
#include "npt_caps.h"
#include "npt_library.h"
#include "npt_profile.h"

struct npt_renderer_state {
   const struct npt_renderer_callbacks *cbs;
   bool initialized;
   struct npt_d3d_library library;

   struct list_head contexts;
};

static struct npt_renderer_state npt_state;

/* Whether the D3D12 backend library exists and exports D3D12CreateDevice.
 *
 * Probed with a private dlopen rather than from npt_library state,
 * because the capset is reported before any context -- and so before
 * npt_library_init -- exists.  The dlopen refcount makes the later real
 * load cheap.  A split-arch proxy runs on a different arch than the
 * render server, so its local dlopen proves nothing and the answer has
 * to be overridden instead.
 */
static bool
npt_capset_probe_d3d12(void)
{
   const long override = npt_capset_d3d12_override();
   if (override >= 0)
      return override != 0;

#ifdef HAVE_DLFCN_H
   const char *path = getenv(NPT_D3D12_LIBRARY_ENV);
   if (!path)
      path = NPT_D3D12_LIBRARY_DEFAULT;

   void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (!handle) {
      npt_log("capset: no D3D12 on this host (%s: %s)", path, dlerror());
      return false;
   }

   bool has_entry = dlsym(handle, "D3D12CreateDevice") != NULL;
   if (!has_entry)
      npt_log("capset: %s loaded but D3D12CreateDevice not found", path);
   dlclose(handle);
   return has_entry;
#else
   return false;
#endif
}

/* Backend-capability bits for the backend the render server will load.
 *
 * The capset is filled in the QEMU process before any worker has the
 * backend dlopen'ed, so the backend cannot be asked -- but it is already
 * determined, since render_worker.c picks the slice from NPT_BACKEND and
 * QEMU's environment propagates down.  Mirror that parse and answer from
 * a fixed per-backend table.
 *
 * npt_capset_caps_override replaces the whole derived word, the D3D12
 * bit included, where that mirroring cannot hold.
 */
static uint32_t
npt_capset_backend_caps(void)
{
   const char *backend = getenv("NPT_BACKEND");
   if (backend && !strcmp(backend, "dxmt")) {
      /* Not EXTENDED_RESOURCE_SHARING: DXMT reports the cap but fails
       * every SHARED_NTHANDLE texture create, so advertising it would
       * only move an app's failure from the cap check to create time. */
      return VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_TBDR |
             VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_MAP_DEFAULT_BUFFERS |
             VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_SHADER_CACHE |
             VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_EXTERNAL_BUFFERS;
   }
#if defined(__APPLE__)
   /* D3DMetal, the darwin default slice.  It has none of the DXMT bits;
    * its shader front end (Metal Shader Converter) takes DXIL natively,
    * and it is the backend the UMD's DXIL path is validated on. */
   return VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL;
#else
   /* vkd3d-proton, the Linux D3D12 backend, takes DXIL (dxil-spirv) as
    * well as DXBC.  The guest offers D3D12 only to a host which takes
    * DXIL.
    *
    * EXTERNAL_BUFFERS is safe to claim before dxvk is loaded: a dxvk
    * without the exports answers the guest's first bind with E_NOTIMPL,
    * and the guest drops back to the map ring.
    *
    * Not D3D11_TIR: dxvk claims only UAV-only rendering at a forced
    * count; with single-sample targets bound it rasterizes at their
    * count, and rasterizing at the forced one would need mixed-samples
    * support in the Vulkan driver, which dxvk does not check for.  The
    * guest's coverage workaround stands in for it, as on Metal
    * (npt_library.c), and the guest offers 11.1 for that. */
   return VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL |
          VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_EXTERNAL_BUFFERS;
#endif
}

static uint8_t npt_capset_d3d_caps[NPT_CAPS_D3D_MAX];
static size_t npt_capset_d3d_caps_size;

void
npt_capset_set_d3d_caps(const void *list, size_t size)
{
   if (size > sizeof(npt_capset_d3d_caps))
      size = 0;
   memcpy(npt_capset_d3d_caps, list, size);
   npt_capset_d3d_caps_size = size;
}

size_t
npt_caps_worker_probe(void *out, size_t max)
{
   struct npt_d3d_library lib;
   memset(&lib, 0, sizeof(lib));
   if (!npt_library_init(&lib))
      return 0;
   const size_t size = npt_caps_probe(&lib, out, max);
   npt_library_fini(&lib);
   return size;
}

size_t
npt_get_capset(void *capset, UNUSED uint32_t flags)
{
   struct virgl_renderer_capset_neptune *c = capset;
   if (c) {
      /* Probe once; the answer can't change while the process lives. */
      static int d3d12_state; /* 0 = unprobed, 1 = no, 2 = yes */
      if (!d3d12_state)
         d3d12_state = npt_capset_probe_d3d12() ? 2 : 1;

      memset(c, 0, sizeof(*c));
      c->wire_format_version = NPT_PROTOCOL_WIRE_VERSION;
      c->caps_flags |= npt_capset_backend_caps();
      c->caps_flags |= VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_GATE_D3D11 |
                       VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_RING_SUBMIT;

      /* D3D12 is offered when there is a library for it and a back end
       * behind it the guest's driver works on.  DXMT is not one: built
       * with its D3D12 it has ID3D12Device1 and the base command list,
       * and the driver needs the newest of both, so a guest told of
       * D3D12 there would only fail to make its device. */
      npt_capset_backends(&c->backend_d3d11, &c->backend_d3d12);
      if (d3d12_state != 2)
         c->backend_d3d12 = VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_UNKNOWN;
      if (c->backend_d3d12 != VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_UNKNOWN)
         c->caps_flags |= VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12;

      const long override = npt_capset_caps_override();
      if (override >= 0)
         c->caps_flags = (uint32_t)override;
      npt_log("capset: wire=%u caps=0x%08x backends=%u,%u",
              c->wire_format_version, c->caps_flags, c->backend_d3d11,
              c->backend_d3d12);
   }

   if (c) {
      /* The list after the structure, and zeroes to the end of the room. */
      uint8_t *list = (uint8_t *)capset + sizeof(*c);
      memset(list, 0, NPT_CAPS_D3D_MAX);
      memcpy(list, npt_capset_d3d_caps, npt_capset_d3d_caps_size);
      c->d3d_caps_size = (uint32_t)npt_capset_d3d_caps_size;
   }

   return sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX;
}

bool
npt_renderer_init(UNUSED uint32_t flags, const struct npt_renderer_callbacks *cbs)
{
   if (npt_state.initialized)
      return true;

   npt_debug_init();
   npt_profile_init();

   /* Route log output through the host's log handler instead of
    * stderr directly. */
   if (cbs && cbs->debug_logger)
      virgl_log_set_handler(cbs->debug_logger, NULL, NULL);

   npt_library_init(&npt_state.library);

   list_inithead(&npt_state.contexts);

   npt_state.cbs = cbs;
   npt_state.initialized = true;

   npt_log("Neptune renderer initialized");

   return true;
}

void
npt_renderer_fini(void)
{
   if (!npt_state.initialized)
      return;

   list_for_each_entry_safe (struct npt_context, ctx, &npt_state.contexts, head) {
      list_del(&ctx->head);
      npt_context_destroy(ctx);
   }

   npt_library_fini(&npt_state.library);

   npt_state.cbs = NULL;
   npt_state.initialized = false;
}

struct npt_d3d_library *
npt_renderer_get_library(void)
{
   if (!npt_state.initialized)
      return NULL;
   return &npt_state.library;
}

static struct npt_context *
npt_renderer_lookup_context(uint32_t ctx_id)
{
   list_for_each_entry (struct npt_context, ctx, &npt_state.contexts, head) {
      if (ctx->ctx_id == ctx_id)
         return ctx;
   }
   return NULL;
}

int
npt_renderer_window(uint32_t ctx_id, uint32_t res_id, void *addr, uint64_t size)
{
   struct npt_context *ctx = npt_state.initialized
                                ? npt_renderer_lookup_context(ctx_id) : NULL;
   if (!ctx)
      return addr ? -ENOENT : 0;

   int ret = 0;
   mtx_lock(&ctx->resource_mutex);
   struct hash_entry *entry = _mesa_hash_table_search(ctx->resource_table, &res_id);
   struct npt_resource *res = entry ? entry->data : NULL;
   if (!res) {
      ret = addr ? -ENOENT : 0;
   } else if (res->fd_type != VIRGL_RESOURCE_FD_SHM || res->size != size ||
              res->iov_owned || res->dmabuf_backed || !res->u.data) {
      ret = -EINVAL;
   } else if (res->pin_count || res->zombie) {
      ret = -EBUSY;
   } else if (addr) {
      if (res->window_backing) {
         ret = -EBUSY;
      } else {
         /* The original fd no longer aliases live data. Do not offer it to
          * a GPU import; use the existing CPU transfer path instead. */
         if (res->u.fd >= 0) {
            close(res->u.fd);
            res->u.fd = -1;
         }
         memcpy(addr, res->u.data, size);
         res->window_backing = res->u.data;
         res->u.data = addr;
      }
   } else if (res->window_backing) {
      memcpy(res->window_backing, res->u.data, size);
      res->u.data = res->window_backing;
      res->window_backing = NULL;
   }
   mtx_unlock(&ctx->resource_mutex);
   return ret;
}

/* The guest names a context after its program's .exe (the Windows UMD and
 * nptunix both send its file name).  Hand that to the backend so its
 * per-application profiles match the guest program, not
 * virgl_render_server.  Backends pick a profile once per process, so only
 * a process's first context counts -- with process workers, every one. */
static void
npt_renderer_set_executable(uint32_t nlen, const char *name)
{
   PFN_dxn_set_executable_path set = npt_state.library.pfn_set_executable_path;
   char exe[65];

   if (!set || !list_is_empty(&npt_state.contexts) || !name)
      return;
   nlen = MIN2(nlen, sizeof(exe) - 1);
   memcpy(exe, name, nlen);
   exe[nlen] = '\0';
   nlen = strlen(exe);
   if (nlen < 5 || strcasecmp(exe + nlen - 4, ".exe"))
      return;
   if (set(exe) < 0)
      npt_log("backend refused executable name %s", exe);
}

bool
npt_renderer_create_context(uint32_t ctx_id,
                            uint32_t ctx_flags,
                            uint32_t nlen,
                            const char *name)
{
   assert(ctx_id);
   assert(!(ctx_flags & ~VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK));

   /* Defensive: the render-server dispatcher already routes by
    * capset_id, but the renderer API is public so re-check. */
   if ((ctx_flags & VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK) !=
       VIRTGPU_DRM_CAPSET_NEPTUNE)
      return false;

   if (npt_renderer_lookup_context(ctx_id))
      return false;

   npt_renderer_retire_fence_callback_type retire_cb =
      npt_state.cbs ? npt_state.cbs->retire_fence : NULL;

   npt_renderer_set_executable(nlen, name);

   struct npt_context *ctx =
      npt_context_create(ctx_id, retire_cb, nlen, name);
   if (!ctx)
      return false;

   list_addtail(&ctx->head, &npt_state.contexts);
   return true;
}

void
npt_renderer_destroy_context(uint32_t ctx_id)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return;

   list_del(&ctx->head);
   npt_context_destroy(ctx);
}

bool
npt_renderer_submit_cmd(uint32_t ctx_id, void *cmd, uint32_t size)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return false;

   return npt_context_submit_cmd(ctx, cmd, size);
}

bool
npt_renderer_submit_fence(uint32_t ctx_id,
                          UNUSED uint32_t flags,
                          uint64_t ring_idx,
                          uint64_t fence_id)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return false;

   if (!ctx->retire_fence) {
      npt_log("submit_fence: no retire_fence callback installed");
      return false;
   }

   /* virgl_context passes ring_idx as uint64; sync_queues[] is
    * indexed by uint32_t. */
   if (ring_idx > UINT32_MAX) {
      npt_log("submit_fence: ring_idx %" PRIu64 " out of range", ring_idx);
      return false;
   }

   return npt_context_submit_fence(ctx, (uint32_t)ring_idx, fence_id);
}

bool
npt_renderer_create_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             uint64_t blob_id,
                             uint64_t blob_size,
                             uint32_t blob_flags,
                             enum virgl_resource_fd_type *out_fd_type,
                             int *out_res_fd,
                             uint32_t *out_map_info,
                             uint32_t *out_export_format)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return false;

   struct virgl_context_blob blob;
   if (!npt_context_create_resource(ctx, res_id, blob_id, blob_size, blob_flags, &blob))
      return false;

   *out_fd_type = blob.type;
   *out_res_fd = blob.u.fd;
   *out_map_info = blob.map_info;
   *out_export_format = blob.export_format;

   return true;
}

bool
npt_renderer_import_resource(uint32_t ctx_id,
                             uint32_t res_id,
                             enum virgl_resource_fd_type fd_type,
                             int fd,
                             uint64_t size)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return false;

   return npt_context_import_resource(ctx, res_id, fd_type, fd, size);
}

void
npt_renderer_destroy_resource(uint32_t ctx_id, uint32_t res_id)
{
   struct npt_context *ctx = npt_renderer_lookup_context(ctx_id);
   if (!ctx)
      return;

   npt_context_destroy_resource(ctx, res_id);
}
