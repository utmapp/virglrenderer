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

/* ---- GATE_WAIT bridge, the ID3D11Fence half ------------------------------ */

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
   /* Without the device there is nothing to wait for. */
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

/* ---- D3D11 fences raised from the CPU (EVENT_FENCE11_SIGNAL) -------------- */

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

/* The kept fence of COM identity `identity`, or NULL.  Caller holds
 * fence11_mutex. */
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

/* Drop the Waits the fence has reached.  Caller holds fence11_mutex. */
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

/* Every raise of a kept fence goes through here, under fence11_mutex, so
 * that two (the guest's, a let-go, a release's, a close's) cannot lower
 * it between the back end's read and its write.  S_FALSE from the back end
 * (it stopped short: a GPU signal of the fence pending, or its limit) is
 * not counted as a raise: the value is asked again from the timer after
 * NPT_FENCE11_RETRY_NS, for the work its Waits hold would otherwise wait
 * out the hold limit (or, on a fence the guest let go of, for ever). */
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

/* Remove slot `f`; returns its fence, whose reference the caller drops
 * once fence11_mutex is released.  Caller holds fence11_mutex. */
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
      /* Let go of by an earlier registration and kept for a raise still
       * short; registered again, it is the guest's once more. */
      f->forgotten = false;
   } else {
      /* Taken on with the reference just taken: the back end is asked
       * first, with a raise to 0, which changes nothing; a fence it cannot
       * raise (one it has no event for) is not kept, nor is any once the
       * context is closed or full. */
      if (ctx->fence11_closed || signal(fence, 0) < 0) {
         hr = NPT_E_NOTIMPL;
         goto out;
      }
      if (ctx->fence11_count == NPT_FENCE11_MAX) {
         if (!ctx->fence11_refusal_logged) {
            ctx->fence11_refusal_logged = true;
            npt_log("fence11: a %uth fence raised from the CPU refused (the "
                    "guest holds no work behind it)",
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
      /* The guest may have released its last reference since the lookup:
       * keep the fence only while a registration of it is left.  The count
       * is published first: a release unregisters (object_mutex) before it
       * reads the count, and this side reads the registration (the same
       * mutex) after, so either the release sees a fence to let go and
       * waits for fence11_mutex, or this side sees no registration. */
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
            /* Into the newest, whose older clock it keeps: let go no
             * later than its own would. */
            f->held[f->held_count - 1].value = value;
         } else {
            f->held[f->held_count].value = value;
            f->held[f->held_count].since_ns = now;
            f->held_count++;
         }
         /* The first hold of this fence: the timer may be sleeping with
          * nothing to time. */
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
   /* Closed: nothing will raise it now, and a ring thread may block in
    * the back end on what the Wait holds. */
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
   /* Registered again (under another id) since the release that calls
    * this: the guest holds it, and its Waits are still to be noted. */
   if (f && !npt_context_identity_registered(ctx, identity)) {
      /* What the guest's Waits on it hold goes on; no further, since the
       * fence may be shared with a process which waits for more.  A raise
       * the back end stops short of keeps the fence until it lands. */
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
      /* What the fence reached by itself -- a GPU signal of it, a raise
       * another process made of a shared one -- holds nothing. */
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
      /* The Waits held past the bound, oldest first; a later one keeps its
       * own clock. */
      uint32_t expired = 0;
      while (expired < f->held_count &&
             now_ns >= f->held[expired].since_ns &&
             now_ns - f->held[expired].since_ns >= hold_max)
         expired++;
      if (expired && now_ns >= f->retry_ns) {
         /* The guest's raise has not come: let the work go rather than have
          * the back end drop it, and on D3DMetal the context's queue with
          * it.  It runs unordered against whatever the guest's kernel held
          * the raise for. */
         const uint64_t value = f->held[expired - 1].value;
         if (!ctx->fence11_hold_logged) {
            ctx->fence11_hold_logged = true;
            npt_log("fence11: work behind a Wait for %" PRIu64 " held %" PRIu64
                    " ms with no raise from the guest; let go (further "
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

/* A Wait on a fence the guest raises from the CPU: noted before it can
 * hold anything, raised at once on a closed context. */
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
