/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 fence dispatch overrides.  The DC4::Signal hook is the
 * lifecycle entry point for fence feedback; substrate poller and
 * resolve logic live in npt_feedback.c.
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "npt_context.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_library.h"
#include "npt_overrides.h"
#include "npt_renderer.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d11devicecontext.h"
#include "util/u_thread.h"

/* D3D11 support for GATE_WAIT */

bool
npt_d3d11_gate_seoc(void *fence, uint64_t value, void *signal_handle)
{
   PFN_ID3D11Fence_SetEventOnCompletion seoc = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Fence_SetEventOnCompletion, npt_com_vtable(fence),
      NPT_VTBL_ID3D11Fence_SetEventOnCompletion);
   return NPT_SUCCEEDED(seoc(fence, value, (HANDLE)signal_handle));
}

bool
npt_d3d11_gate_reached(void *fence, uint64_t value)
{
   PFN_ID3D11Fence_GetCompletedValue get = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Fence_GetCompletedValue, npt_com_vtable(fence),
      NPT_VTBL_ID3D11Fence_GetCompletedValue);
   return get(fence) >= value;
}

bool
npt_d3d11_gate_device_removed(void *fence)
{
   PFN_ID3D11DeviceChild_GetDevice get_device = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceChild_GetDevice, npt_com_vtable(fence),
      NPT_VTBL_ID3D11DeviceChild_GetDevice);
   ID3D11Device *dev = NULL;
   get_device(fence, &dev);
   /* There is no outstanding work once the device is gone. */
   if (!dev)
      return true;
   PFN_ID3D11Device_GetDeviceRemovedReason reason = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Device_GetDeviceRemovedReason, npt_com_vtable(dev),
      NPT_VTBL_ID3D11Device_GetDeviceRemovedReason);
   const HRESULT hr = reason(dev);
   npt_com_release(dev);
   return hr != NPT_S_OK;
}

/* Invoke the host's real Signal first so the queued advance is
 * visible to subsequent host D3D11 calls, then queue the per-fence
 * registry entry for the next between-commands poll.  args->pFence
 * is already resolved to the host pointer by the dispatcher. */
static HRESULT
npt_override_DC4_Signal(struct npt_dispatch_context *dctx,
                        struct npt_command_ID3D11DeviceContext4_Signal *args,
                        PFN_ID3D11DeviceContext4_Signal original)
{
   args->ret = original(args->_self, args->pFence, args->Value);

   if (NPT_SUCCEEDED(args->ret) && args->pFence) {
      npt_feedback_fence_mark_signal(npt_context_from_dispatch(dctx),
                                     args->pFence, args->Value);
   }

   return args->ret;
}

/* CPU signals for D3D11 fences */

static uint64_t
npt_fence11_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static PFN_dxn_d3d11_fence_signal
npt_fence11_backend(void)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   return lib ? lib->pfn_d3d11_fence_signal : NULL;
}

/* Look up a tracked fence by COM identity under fence11_mutex. */
static struct npt_fence11 *
npt_fence11_find_locked(struct npt_context *ctx, const void *identity)
{
   for (uint32_t i = 0; i < ctx->fence11_count; i++) {
      if (ctx->fence11[i].identity == identity)
         return &ctx->fence11[i];
   }
   return NULL;
}

/* The kept fence `fence` (any interface pointer of it) is, or NULL: the
 * pointer itself first, its identity only when that misses.  Caller holds
 * fence11_mutex. */
static struct npt_fence11 *
npt_fence11_find_ptr_locked(struct npt_context *ctx, void *fence)
{
   if (!ctx->fence11_count)
      return NULL;
   for (uint32_t i = 0; i < ctx->fence11_count; i++) {
      if (ctx->fence11[i].fence == fence)
         return &ctx->fence11[i];
   }
   return npt_fence11_find_locked(ctx, npt_context_object_identity(fence));
}

/* Remove satisfied waits under fence11_mutex. */
static void
npt_fence11_reached_locked(struct npt_fence11 *f, uint64_t value)
{
   uint32_t n = 0;
   while (n < f->held_count && f->held[n].value <= value)
      n++;
   if (!n)
      return;
   memmove(&f->held[0], &f->held[n], (f->held_count - n) * sizeof(f->held[0]));
   f->held_count -= n;
}

/* Serialize all CPU signals under fence11_mutex. The backend can implement a
 * signal as a read followed by a write, so racing calls could lower the
 * value. S_FALSE indicates a partial or deferred signal. Retry after
 * NPT_FENCE11_RETRY_NS even if the guest has dropped its reference. */
static int32_t
npt_fence11_raise_locked(struct npt_context *ctx, struct npt_fence11 *f,
                         uint64_t value, PFN_dxn_d3d11_fence_signal signal)
{
   if (value <= f->raised)
      return 0;
   const int32_t hr = signal(f->fence, value);
   if (hr == 0) {
      f->raised = value;
      npt_fence11_reached_locked(f, value);
      if (f->short_of && f->short_of <= value) {
         f->short_of = 0;
         /* A fence let go of leaves from the timer. */
         if (f->forgotten)
            cnd_signal(&ctx->fence11_cond);
      }
   } else if (hr > 0) {
      if (value > f->short_of)
         f->short_of = value;
      f->retry_ns = npt_fence11_now_ns() + NPT_FENCE11_RETRY_NS;
      cnd_signal(&ctx->fence11_cond);
   }
   return hr;
}

/* Remove slot f and transfer its fence reference to the caller. */
static void *
npt_fence11_remove_locked(struct npt_context *ctx, struct npt_fence11 *f)
{
   void *fence = f->fence;
   const uint32_t last = ctx->fence11_count - 1;
   if (f != &ctx->fence11[last])
      *f = ctx->fence11[last];
   ctx->fence11_count = last;
   atomic_store(&ctx->fence11_count_seen, last);
   return fence;
}

static int
npt_fence11_timer_thread(void *arg)
{
   struct npt_context *ctx = arg;
   char name[16];
   snprintf(name, sizeof(name), "npt-f11-%u", ctx->ctx_id);
   u_thread_setname(name);

   void *drop[NPT_FENCE11_MAX];
   mtx_lock(&ctx->fence11_mutex);
   while (!ctx->fence11_closed) {
      const uint64_t now = npt_fence11_now_ns();
      uint32_t ndrop = 0;
      const uint64_t next = npt_fence11_check(ctx, now, drop, &ndrop);
      if (ndrop) {
         mtx_unlock(&ctx->fence11_mutex);
         for (uint32_t i = 0; i < ndrop; i++)
            npt_com_release(drop[i]);
         mtx_lock(&ctx->fence11_mutex);
         continue;
      }
      if (!next)
         cnd_wait(&ctx->fence11_cond, &ctx->fence11_mutex);
      else if (next > now)
         npt_cnd_wait_rel_ns(&ctx->fence11_cond, &ctx->fence11_mutex,
                             next - now);
   }
   mtx_unlock(&ctx->fence11_mutex);
   return 0;
}

bool
npt_fence11_init(struct npt_context *ctx)
{
   if (mtx_init(&ctx->fence11_mutex, mtx_plain) != thrd_success)
      return false;
   if (cnd_init(&ctx->fence11_cond) != thrd_success) {
      mtx_destroy(&ctx->fence11_mutex);
      return false;
   }
   ctx->fence11_count = 0;
   atomic_store(&ctx->fence11_count_seen, 0);
   ctx->fence11_closed = false;
   ctx->fence11_timer_started = false;
   ctx->fence11_hold_max_ns = npt_fence11_hold_max_ns();
   return true;
}

HRESULT
npt_fence11_signal(struct npt_context *ctx, uint64_t fence_id, uint64_t value)
{
   const PFN_dxn_d3d11_fence_signal signal = npt_fence11_backend();
   if (!signal)
      return NPT_E_NOTIMPL;
   void *identity = NULL;
   void *fence = npt_context_hold_object_as(ctx, fence_id,
                                            NPT_OBJECT_TYPE_ID3D11FENCE,
                                            &identity);
   if (!fence)
      return NPT_E_INVALIDARG;

   HRESULT hr = NPT_S_OK;
   void *drop = fence;
   mtx_lock(&ctx->fence11_mutex);
   struct npt_fence11 *f = npt_fence11_find_locked(ctx, identity);
   if (f) {
      /* Reuse the entry retained for a pending CPU signal when the guest
       * registers the fence again. */
      f->forgotten = false;
   } else {
      /* Probe CPU signaling with value zero before taking ownership. Do not
       * retain the fence if signaling is unsupported or the context is closed
       * or full. */
      if (ctx->fence11_closed || signal(fence, 0) < 0) {
         hr = NPT_E_NOTIMPL;
         goto out;
      }
      if (ctx->fence11_count == NPT_FENCE11_MAX) {
         if (!ctx->fence11_refusal_logged) {
            ctx->fence11_refusal_logged = true;
            npt_log("fence11: cannot track %u CPU-signaled fences ("
                    "limit exceeded)",
                    (unsigned)NPT_FENCE11_MAX + 1);
         }
         hr = NPT_E_OUTOFMEMORY;
         goto out;
      }
      if (!ctx->fence11_timer_started) {
         if (thrd_create(&ctx->fence11_timer, npt_fence11_timer_thread, ctx) !=
             thrd_success) {
            hr = NPT_E_OUTOFMEMORY;
            goto out;
         }
         ctx->fence11_timer_started = true;
      }
      /* Publish the count before rechecking registration under object_mutex.
       * A concurrent final release removes the registration before reading
       * the count. Either it sees the fence and waits for fence11_mutex or we
       * see the removal and drop the fence here. */
      atomic_store(&ctx->fence11_count_seen, ctx->fence11_count + 1);
      if (!npt_context_identity_registered(ctx, identity)) {
         atomic_store(&ctx->fence11_count_seen, ctx->fence11_count);
         hr = NPT_E_NOTIMPL;
         goto out;
      }
      f = &ctx->fence11[ctx->fence11_count++];
      memset(f, 0, sizeof(*f));
      f->fence = fence;
      f->identity = identity;
      drop = NULL;
   }
   if (value && npt_fence11_raise_locked(ctx, f, value, signal) < 0)
      hr = NPT_E_FAIL;
out:
   mtx_unlock(&ctx->fence11_mutex);
   if (drop)
      npt_com_release(drop);
   return hr;
}

/* A Wait on a kept fence: the newest value it holds for, and when.  Called
 * before the Wait reaches the back end. */
void
npt_fence11_note_wait(struct npt_context *ctx, void *fence, uint64_t value)
{
   if (!atomic_load(&ctx->fence11_count_seen))
      return;
   mtx_lock(&ctx->fence11_mutex);
   struct npt_fence11 *f = npt_fence11_find_ptr_locked(ctx, fence);
   if (f && value > f->waited) {
      f->waited = value;
      if (value > f->raised && !ctx->fence11_closed) {
         const uint64_t now = npt_fence11_now_ns();
         if (f->held_count == NPT_FENCE11_HELD_MAX) {
            /* Merge into the newest entry without extending its deadline. */
            f->held[f->held_count - 1].value = value;
         } else {
            f->held[f->held_count].value = value;
            f->held[f->held_count].since_ns = now;
            f->held_count++;
         }
         /* Wake the timer when adding the first wait. */
         if (f->held_count == 1)
            cnd_signal(&ctx->fence11_cond);
      }
   }
   mtx_unlock(&ctx->fence11_mutex);
}

void
npt_fence11_after_wait(struct npt_context *ctx, void *fence, uint64_t value)
{
   const PFN_dxn_d3d11_fence_signal signal = npt_fence11_backend();
   if (!signal || !atomic_load(&ctx->fence11_count_seen))
      return;
   mtx_lock(&ctx->fence11_mutex);
   /* The context is closing. Release the wait before the backend can block a
    * ring thread. */
   struct npt_fence11 *f =
      ctx->fence11_closed ? npt_fence11_find_ptr_locked(ctx, fence) : NULL;
   if (f)
      npt_fence11_raise_locked(ctx, f, value, signal);
   mtx_unlock(&ctx->fence11_mutex);
}

void
npt_fence11_forget(struct npt_context *ctx, void *identity)
{
   if (!atomic_load(&ctx->fence11_count_seen))
      return;
   const PFN_dxn_d3d11_fence_signal signal = npt_fence11_backend();
   void *drop = NULL;
   mtx_lock(&ctx->fence11_mutex);
   struct npt_fence11 *f = npt_fence11_find_locked(ctx, identity);
   /* Another ID may have registered this object since the release began. */
   if (f && !npt_context_identity_registered(ctx, identity)) {
      /* Advance only to the highest outstanding wait because the fence may be
       * shared. */
      if (signal)
         npt_fence11_raise_locked(ctx, f, f->waited, signal);
      if (f->short_of)
         f->forgotten = true;
      else
         drop = npt_fence11_remove_locked(ctx, f);
   }
   mtx_unlock(&ctx->fence11_mutex);
   if (drop)
      npt_com_release(drop);
}

void
npt_fence11_close(struct npt_context *ctx)
{
   const PFN_dxn_d3d11_fence_signal signal = npt_fence11_backend();
   mtx_lock(&ctx->fence11_mutex);
   if (!ctx->fence11_closed) {
      ctx->fence11_closed = true;
      for (uint32_t i = 0; i < ctx->fence11_count; i++) {
         struct npt_fence11 *f = &ctx->fence11[i];
         if (signal)
            npt_fence11_raise_locked(ctx, f, f->waited, signal);
         f->held_count = 0;
      }
      cnd_broadcast(&ctx->fence11_cond);
   }
   mtx_unlock(&ctx->fence11_mutex);
}

void
npt_fence11_fini(struct npt_context *ctx)
{
   if (ctx->fence11_timer_started) {
      npt_fence11_close(ctx);
      thrd_join(ctx->fence11_timer, NULL);
      ctx->fence11_timer_started = false;
   }
   for (uint32_t i = 0; i < ctx->fence11_count; i++)
      npt_com_release(ctx->fence11[i].fence);
   ctx->fence11_count = 0;
   cnd_destroy(&ctx->fence11_cond);
   mtx_destroy(&ctx->fence11_mutex);
}

uint64_t
npt_fence11_hold_max_ns(void)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   if (lib && lib->backend == NPT_BACKEND_DXMT)
      return 3ull * 1000 * 1000 * 1000;
   return 20ull * 1000 * 1000 * 1000;
}

uint64_t
npt_fence11_check(struct npt_context *ctx, uint64_t now_ns, void **drop,
                  uint32_t *ndrop)
{
   const PFN_dxn_d3d11_fence_signal signal = npt_fence11_backend();
   const uint64_t hold_max = ctx->fence11_hold_max_ns;
   uint64_t next = 0;
   for (uint32_t i = 0; signal && i < ctx->fence11_count; i++) {
      struct npt_fence11 *f = &ctx->fence11[i];
      if (!f->held_count && !f->short_of && !f->forgotten)
         continue;
      /* A GPU or another process can advance a shared fence independently of
       * CPU signals. */
      PFN_ID3D11Fence_GetCompletedValue completed = NPT_COM_VTBL_FUNC(
         PFN_ID3D11Fence_GetCompletedValue, npt_com_vtable(f->fence),
         NPT_VTBL_ID3D11Fence_GetCompletedValue);
      const uint64_t done = completed(f->fence);
      npt_fence11_reached_locked(f, done);
      if (f->short_of && (done >= f->short_of || f->raised >= f->short_of))
         f->short_of = 0;
      if (f->short_of && now_ns >= f->retry_ns)
         npt_fence11_raise_locked(ctx, f, f->short_of, signal);
      if (f->forgotten && !f->short_of) {
         drop[(*ndrop)++] = npt_fence11_remove_locked(ctx, f);
         i--; /* the last slot moved into this one */
         continue;
      }
      /* Expire waits in arrival order. Preserve the deadlines of later waits.
       */
      uint32_t expired = 0;
      while (expired < f->held_count &&
             now_ns >= f->held[expired].since_ns &&
             now_ns - f->held[expired].since_ns >= hold_max)
         expired++;
      if (expired && now_ns >= f->retry_ns) {
         /* Release stalled work before the backend's own GPU timeout expires.
          */
         const uint64_t value = f->held[expired - 1].value;
         if (!ctx->fence11_hold_logged) {
            ctx->fence11_hold_logged = true;
            npt_log("fence11: wait for %" PRIu64 " stalled for %" PRIu64
                    " ms without a guest signal, releasing wait (further "
                    "occurrences on this context are not logged)", value,
                    (now_ns - f->held[0].since_ns) / 1000000);
         }
         if (npt_fence11_raise_locked(ctx, f, value, signal) < 0)
            f->retry_ns = now_ns + NPT_FENCE11_RETRY_NS;
      }
      uint64_t due = 0;
      if (f->held_count) {
         due = f->held[0].since_ns + hold_max;
         if (f->retry_ns > due)
            due = f->retry_ns;
      }
      if (f->short_of && (!due || f->retry_ns < due))
         due = f->retry_ns;
      if (!due)
         continue;
      if (!next || due < next)
         next = due;
   }
   return next;
}

/* Track waits before entering the backend because the call itself can block.
 */
static HRESULT
npt_override_DC4_Wait(struct npt_dispatch_context *dctx,
                      struct npt_command_ID3D11DeviceContext4_Wait *args,
                      PFN_ID3D11DeviceContext4_Wait original)
{
   struct npt_context *ctx = npt_context_from_dispatch(dctx);
   if (args->pFence)
      npt_fence11_note_wait(ctx, args->pFence, args->Value);
   args->ret = original(args->_self, args->pFence, args->Value);
   if (args->pFence)
      npt_fence11_after_wait(ctx, args->pFence, args->Value);
   return args->ret;
}

struct npt_dispatch_id3d11devicecontext4_overrides
npt_fence_dc4_overrides = {
   .Signal = npt_override_DC4_Signal,
   .Wait = npt_override_DC4_Wait,
};
