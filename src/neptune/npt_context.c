/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_library.h"
#include "npt_context.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "npt_com.h"
#include "npt_dispatch.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_heap12.h"
#include "npt_hostmem.h"
#include "npt_overrides.h"
#include "npt_profile.h"
#include "npt_queue.h"
#include "npt_ring.h"
#include "npt_shared.h"
#include "neptune-protocol/npt_protocol_host_dispatch.h"
#include "util/anon_file.h"
#include "util/os_file.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

static uint32_t
hash_uint32(const void *key)
{
   return *(const uint32_t *)key;
}

static bool
equal_uint32(const void *a, const void *b)
{
   return *(const uint32_t *)a == *(const uint32_t *)b;
}

/* Pointer-based IDs share low zero-bits on aligned objects; XXH32
 * spreads them uniformly. */
static uint32_t
hash_uint64(const void *key)
{
   return XXH32(key, sizeof(uint64_t), 0);
}

static bool
equal_uint64(const void *a, const void *b)
{
   return *(const uint64_t *)a == *(const uint64_t *)b;
}

static void
npt_context_ring_monitor_fini(struct npt_context *ctx);

static void
npt_resource_free(struct npt_resource *res)
{
   switch (res->fd_type) {
   case VIRGL_RESOURCE_FD_SHM:
      if (res->window_backing)
         munmap(res->window_backing, res->size);
      else if (res->u.data && !res->iov_owned)
         munmap(res->u.data, res->size);
      if (res->u.fd >= 0)
         close(res->u.fd);
      break;
   case VIRGL_RESOURCE_FD_DMABUF:
   case VIRGL_RESOURCE_FD_OPAQUE:
      if (res->u.fd >= 0)
         close(res->u.fd);
      break;
   default:
      break;
   }

   free(res);
}

static void
npt_context_free_resource(struct hash_entry *entry)
{
   npt_resource_free(entry->data);
}

void
npt_context_free_detached_resource(struct npt_resource *res)
{
   npt_resource_free(res);
}

static void
npt_context_timeline_drain(struct npt_context *ctx);

struct npt_resource *
npt_context_pin_shm_resource(struct npt_context *ctx, uint32_t res_id)
{
   mtx_lock(&ctx->resource_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->resource_table, &res_id);
   struct npt_resource *res = entry ? entry->data : NULL;
   if (res && res->fd_type == VIRGL_RESOURCE_FD_SHM && res->u.data)
      res->pin_count++;
   else
      res = NULL;
   mtx_unlock(&ctx->resource_mutex);

   return res;
}

void
npt_context_unpin_resource(struct npt_context *ctx, struct npt_resource *res)
{
   mtx_lock(&ctx->resource_mutex);
   assert(res->pin_count > 0);
   res->pin_count--;
   const bool free_now = res->zombie && res->pin_count == 0;
   const uint32_t res_id = res->res_id;
   mtx_unlock(&ctx->resource_mutex);

   if (free_now) {
      npt_log("last pin on destroyed res %u dropped; completing deferred "
              "munmap", res_id);
      npt_context_free_detached_resource(res);
   }
}

/* Overrides are set only where the default dispatcher cannot cope:
 * top-level functions (no _self for dlsym to bind against),
 * shared-HANDLE rejection, and feedback lifecycle hooks.  All other
 * dispatch slots stay NULL and fall through. */
static void
npt_context_init_dispatch(struct npt_context *ctx)
{
   struct npt_dispatch_context *d = &ctx->dispatch;
   memset(d, 0, sizeof(*d));

   d->data = ctx;

   d->decoder = &ctx->decoder;
   d->encoder = &ctx->encoder;

   d->toplevel_dispatch_overrides = &npt_toplevel_overrides;
   d->idxgiresource_dispatch_overrides = &npt_idxgiresource_overrides;
   d->idxgiresource1_dispatch_overrides = &npt_idxgiresource1_overrides;
   d->id3d11device_dispatch_overrides = &npt_id3d11device_overrides;
   d->id3d11device1_dispatch_overrides = &npt_id3d11device1_overrides;
   d->id3d11device3_dispatch_overrides = &npt_id3d11device3_overrides;
   d->id3d11device5_dispatch_overrides = &npt_id3d11device5_overrides;
   d->id3d11fence_dispatch_overrides = &npt_id3d11fence_overrides;
   d->id3d11neptuneextcontext_dispatch_overrides =
      &npt_id3d11neptuneextcontext_overrides;
   d->id3d12device_dispatch_overrides = &npt_id3d12device_overrides;
   d->id3d12device2_dispatch_overrides = &npt_id3d12device2_overrides;
   d->id3d12device5_dispatch_overrides = &npt_id3d12device5_overrides;
   d->id3d12device7_dispatch_overrides = &npt_id3d12device7_overrides;
   d->id3d12pipelinelibrary_dispatch_overrides =
      &npt_id3d12pipelinelibrary_overrides;
   d->id3d12pipelinelibrary1_dispatch_overrides =
      &npt_id3d12pipelinelibrary1_overrides;
   d->id3d11devicecontext_dispatch_overrides = &npt_query_dc_overrides;
   d->id3d11devicecontext4_dispatch_overrides = &npt_fence_dc4_overrides;
   d->id3d12commandqueue_dispatch_overrides =
      &npt_id3d12commandqueue_overrides;
   d->id3d12fence_dispatch_overrides = &npt_id3d12fence_overrides;
}

/* `id` is the guest-minted handle; `host_ptr` the host-library pointer
 * for the interface the id was registered as; `identity` the object
 * itself (its IUnknown), shared by every id registered for it.  `regs`
 * counts the registrations the id stands for -- its first, plus one per
 * canonical answer that named it again -- each holding one host-library
 * ref and each dropped by one COM_RELEASE.  A failed Create's record
 * has no host_ptr and no identity, and neither does a pending one: an
 * asynchronous Create (`pending`, see npt_context_create_async) that has
 * not run yet. */
struct npt_object {
   uint64_t id;
   npt_object_type type;
   void *host_ptr;
   void *identity;
   uint32_t regs;
   struct npt_async_create *pending;
};

/* Every id registered for one host object, keyed by its IUnknown.  The
 * primary is the id QueryInterface(IID_IUnknown) answers with: the
 * object's first registration while it lives, then the oldest left.
 * `unlisted` counts registrations whose id could not be added to `ids`
 * (out of memory), so the record outlives them all.  `maybe_heap`: some
 * registration was of a type a D3D12 descriptor heap can be registered
 * as, so the object may be one npt_descriptor.c records. */
struct npt_identity {
   void *unknown;
   uint64_t primary_id;
   uint64_t *ids;
   uint32_t count;
   uint32_t cap;
   uint32_t unlisted;
   bool maybe_heap;
};

/* The object behind an interface pointer, as COM defines it. */
static void *
npt_object_identity_of(void *obj)
{
   void *unknown = NULL;
   if (NPT_FAILED(npt_com_query_interface(obj, &NPT_IID_IUnknown, &unknown)) ||
       !unknown)
      return obj;
   npt_com_release(unknown);
   return unknown;
}

/* Caller holds object_mutex. */
static struct npt_identity *
npt_identity_find_locked(struct npt_context *ctx, void *unknown)
{
   struct hash_entry *entry =
      _mesa_hash_table_search(ctx->identity_table, unknown);
   return entry ? entry->data : NULL;
}

static bool
npt_object_type_has_ancestor(npt_object_type t, npt_object_type target);

/* Whether an object registered as `type` can be a D3D12 descriptor heap:
 * CreateDescriptorHeap registers its heap as the interface its riid
 * names, which may be any the heap derives from, or one the IID table
 * does not know (IUNKNOWN). */
static bool
npt_object_type_may_be_descriptor_heap(npt_object_type type)
{
   return type == NPT_OBJECT_TYPE_IUNKNOWN ||
          npt_object_type_has_ancestor(NPT_OBJECT_TYPE_ID3D12DESCRIPTORHEAP,
                                       type);
}

/* Caller holds object_mutex.  Records `id`, registered as `type`, as a
 * registration of the object `unknown`; the first one becomes the
 * primary. */
static void
npt_identity_add_locked(struct npt_context *ctx, void *unknown, uint64_t id,
                        npt_object_type type)
{
   struct npt_identity *ident = npt_identity_find_locked(ctx, unknown);
   if (!ident) {
      ident = calloc(1, sizeof(*ident));
      if (!ident)
         return;
      ident->unknown = unknown;
      ident->primary_id = id;
      _mesa_hash_table_insert(ctx->identity_table, ident->unknown, ident);
   }
   ident->maybe_heap |= npt_object_type_may_be_descriptor_heap(type);
   if (ident->count == ident->cap) {
      const uint32_t cap = ident->cap ? ident->cap * 2 : 4;
      uint64_t *ids = realloc(ident->ids, cap * sizeof(*ids));
      if (!ids) {
         /* Still a registration: the record must not count down to its
          * last one while this id lives. */
         ident->unlisted++;
         return;
      }
      ident->ids = ids;
      ident->cap = cap;
   }
   ident->ids[ident->count++] = id;
}

/* Caller holds object_mutex.  Forgets `id` as a registration of its
 * object; the primary moves to the oldest remaining id.  True when it was
 * the context's last registration of the object (or may have been). */
static bool
npt_identity_remove_locked(struct npt_context *ctx, const struct npt_object *e)
{
   if (!e->identity)
      return false;
   struct npt_identity *ident = npt_identity_find_locked(ctx, e->identity);
   if (!ident) {
      /* Untracked (its record failed to allocate): this may be the last
       * registration, so a descriptor heap it is takes no more handles. */
      npt_descriptor_heap_forget(ctx, e->identity);
      return true;
   }
   bool listed = false;
   for (uint32_t i = 0; i < ident->count; i++) {
      if (ident->ids[i] != e->id)
         continue;
      memmove(&ident->ids[i], &ident->ids[i + 1],
              (ident->count - i - 1) * sizeof(ident->ids[0]));
      ident->count--;
      listed = true;
      break;
   }
   if (!listed && ident->unlisted)
      ident->unlisted--;
   if (ident->count == 0 && ident->unlisted == 0) {
      /* The context's last registration of the object: a descriptor heap
       * it is stops taking handles before the release that may free it. */
      if (ident->maybe_heap)
         npt_descriptor_heap_forget(ctx, ident->unknown);
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->identity_table, ident->unknown);
      if (entry)
         _mesa_hash_table_remove(ctx->identity_table, entry);
      free(ident->ids);
      free(ident);
      return true;
   }
   if (ident->primary_id == e->id && ident->count)
      ident->primary_id = ident->ids[0];
   return false;
}

static uint64_t
npt_identity_primary_locked(struct npt_context *ctx, const struct npt_object *e)
{
   struct npt_identity *ident =
      e->identity ? npt_identity_find_locked(ctx, e->identity) : NULL;
   /* With only unlisted ids left the primary may be one that is gone. */
   return ident && ident->count ? ident->primary_id : e->id;
}

static bool
npt_object_type_same_family(npt_object_type a, npt_object_type b)
{
   return a > 0 && b > 0 && a < NPT_OBJECT_TYPE_COUNT &&
          b < NPT_OBJECT_TYPE_COUNT &&
          npt_object_type_family[a] == npt_object_type_family[b];
}

/* Steps from `t` to the root of its inheritance chain. */
static uint32_t
npt_object_type_depth(npt_object_type t)
{
   uint32_t depth = 0;
   while (t > 0 && t < NPT_OBJECT_TYPE_COUNT && depth < NPT_OBJECT_TYPE_COUNT) {
      t = npt_object_type_parent[t];
      depth++;
   }
   return depth;
}

/* Bounded by NPT_OBJECT_TYPE_COUNT so a malformed parent table can't
 * loop. */
static bool
npt_object_type_has_ancestor(npt_object_type t, npt_object_type target)
{
   for (uint32_t i = 0; i < (uint32_t)NPT_OBJECT_TYPE_COUNT; i++) {
      if (t == target)
         return true;
      if (t == 0 || t >= NPT_OBJECT_TYPE_COUNT)
         return false;
      t = npt_object_type_parent[t];
   }
   return false;
}

static inline uint32_t
npt_lookup_cache_slot(uint64_t id)
{
   /* ids are COM pointers (16-byte aligned) or small monotonic guest
    * counters.  Fibonacci hashing: the multiply mixes every input bit into
    * the top bits, so aligned pointers and consecutive counters both spread
    * evenly across the slots. */
   return (uint32_t)((id * 0x9E3779B97F4A7C15ull) >>
                     (64u - NPT_CS_LOOKUP_CACHE_BITS));
}

/* Caller holds object_mutex.  Raises an entry's type to `type` when
 * that is more derived (COM objects share one pointer across the tiers
 * of an interface, so a QI or getter can confirm a higher one). */
static void
npt_object_upgrade_type_locked(struct npt_context *ctx, struct npt_object *e,
                               npt_object_type type)
{
   if (e->type == type)
      return;
   if (e->type == NPT_OBJECT_TYPE_IUNKNOWN ||
       npt_object_type_has_ancestor(type, e->type)) {
      e->type = type;
      atomic_fetch_add_explicit(&ctx->object_gen[npt_lookup_cache_slot(e->id)],
                                1, memory_order_release);
   } else if (type != NPT_OBJECT_TYPE_IUNKNOWN &&
              !npt_object_type_has_ancestor(e->type, type)) {
      npt_log("object table: id 0x%016" PRIx64
              " re-registered with unrelated type %u (was %u)",
              e->id, (unsigned)type, (unsigned)e->type);
   }
}

/* Caller holds object_mutex.  Whether `obj` (of COM identity `identity`)
 * may be registered again under the id of `e`: only as the same object.
 * An id the guest gives another object while it still holds it would have
 * the entry's type raised over a pointer of the first object -- calls
 * through the new type's slots on an object without them -- so it makes
 * the context fatal. */
static bool
npt_object_reuse_ok_locked(struct npt_context *ctx, struct npt_object *e,
                           void *obj, void *identity)
{
   if (e->host_ptr == obj || e->identity == identity)
      return true;
   npt_log("object table: id 0x%016" PRIx64 " the guest still holds named "
           "for another object; the context is fatal", e->id);
   ctx->cs_fatal_error = true;
   return false;
}

/* Caller holds object_mutex.  Inserts a new id for `obj`. */
static struct npt_object *
npt_object_insert_locked(struct npt_context *ctx, uint64_t id, void *obj,
                         void *identity, npt_object_type type)
{
   struct npt_object *e = calloc(1, sizeof(*e));
   if (!e)
      return NULL;
   e->id = id;
   e->type = type;
   e->host_ptr = obj;
   e->identity = identity;
   e->regs = 1;

   /* Key points into e->id so the hash key stays valid for e's lifetime. */
   _mesa_hash_table_insert(ctx->object_table, &e->id, e);
   npt_identity_add_locked(ctx, identity, id, type);
   if (ctx->object_waiters)
      cnd_broadcast(&ctx->object_cond);
   return e;
}

void
npt_context_register_object(struct npt_context *ctx,
                            uint64_t id,
                            void *obj,
                            npt_object_type type)
{
   if (!id || !obj || !type || !ctx || !ctx->object_table)
      return;

   void *identity = npt_object_identity_of(obj);

   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
   struct npt_object *e = entry ? entry->data : NULL;
   const bool taken = e && !npt_object_reuse_ok_locked(ctx, e, obj, identity);
   if (e && !taken && e->host_ptr == obj)
      npt_object_upgrade_type_locked(ctx, e, type);
   else if (!e)
      npt_object_insert_locked(ctx, id, obj, identity, type);
   /* A descriptor heap is recorded as it is made (npt_descriptor.h); one
    * released here unregistered would leave its range to handles into
    * freed descriptors.  An object the context knows under another id
    * keeps its record. */
   if (taken && !npt_identity_find_locked(ctx, identity))
      npt_descriptor_heap_forget(ctx, identity);
   mtx_unlock(&ctx->object_mutex);
   if (taken)
      npt_com_release(obj);
}

/* Caller holds object_mutex.  The id already registered for `ident`'s
 * object that can stand in for a `type` interface: one whose type is
 * in `type`'s family (the same interface at some version) or derives
 * from `type` (the object's own wrapper serves a base interface).  The
 * most derived wins, the primary on a tie; `IUNKNOWN` asks for the
 * primary itself.  NULL when no registered id qualifies. */
static struct npt_object *
npt_identity_pick_locked(struct npt_context *ctx,
                         const struct npt_identity *ident,
                         npt_object_type type)
{
   struct npt_object *best = NULL;
   uint32_t best_depth = 0;
   for (uint32_t i = 0; i < ident->count; i++) {
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->object_table, &ident->ids[i]);
      if (!entry)
         continue;
      struct npt_object *e = entry->data;
      if (!e->host_ptr)
         continue;
      if (type == NPT_OBJECT_TYPE_IUNKNOWN) {
         if (e->id == ident->primary_id)
            return e;
         continue;
      }
      if (!npt_object_type_same_family(e->type, type) &&
          !npt_object_type_has_ancestor(e->type, type))
         continue;
      const uint32_t depth = npt_object_type_depth(e->type);
      if (!best || depth > best_depth ||
          (depth == best_depth && e->id == ident->primary_id)) {
         best = e;
         best_depth = depth;
      }
   }
   return best;
}

/* `identity` is the object `obj` belongs to; NULL asks the pointer. */
static void
npt_context_register_canonical_as(struct npt_context *ctx,
                                  uint64_t id,
                                  void *obj,
                                  void *identity,
                                  npt_object_type type,
                                  struct npt_wire_object_ref *ref)
{
   memset(ref, 0, sizeof(*ref));
   if (!obj)
      return;
   if (!id || !type || !ctx || !ctx->object_table) {
      npt_com_release(obj);
      return;
   }

   if (!identity)
      identity = npt_object_identity_of(obj);

   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
   struct npt_object *e = entry ? entry->data : NULL;
   if (e && !npt_object_reuse_ok_locked(ctx, e, obj, identity)) {
      mtx_unlock(&ctx->object_mutex);
      npt_com_release(obj);
      return;
   }
   if (e) {
      /* The guest reused an id it still holds: another registration of
       * it. */
      if (e->host_ptr == obj)
         npt_object_upgrade_type_locked(ctx, e, type);
      e->regs++;
   } else {
      struct npt_identity *ident = npt_identity_find_locked(ctx, identity);
      e = ident ? npt_identity_pick_locked(ctx, ident, type) : NULL;
      if (e) {
         if (npt_object_type_same_family(e->type, type))
            npt_object_upgrade_type_locked(ctx, e, type);
         e->regs++;
      } else {
         e = npt_object_insert_locked(ctx, id, obj, identity, type);
      }
   }
   /* A registration's ref is released through host_ptr, so a different
    * pointer's ref moves onto it: an interface a backend mints fresh per
    * call (a DXGI resource view) has a count of its own. */
   void *drop = e ? NULL : obj;
   if (e) {
      if (e->host_ptr != obj) {
         npt_com_add_ref(e->host_ptr);
         drop = obj;
      }
      ref->id = e->id;
      ref->primary_id = npt_identity_primary_locked(ctx, e);
      ref->type = (uint32_t)e->type;
   }
   mtx_unlock(&ctx->object_mutex);

   if (drop)
      npt_com_release(drop);
}

void
npt_context_register_canonical_object(struct npt_context *ctx,
                                      uint64_t id,
                                      void *obj,
                                      npt_object_type type,
                                      struct npt_wire_object_ref *ref)
{
   npt_context_register_canonical_as(ctx, id, obj, NULL, type, ref);
}

void
npt_context_register_failed_object(struct npt_context *ctx, uint64_t id)
{
   if (!id || !ctx || !ctx->object_table)
      return;

   /* An id already in the table has its own outcome: in particular a
    * Create handed to a worker (npt_context_create_async) registers the
    * id first and reports a failure itself. */
   mtx_lock(&ctx->object_mutex);
   if (_mesa_hash_table_search(ctx->object_table, &id)) {
      mtx_unlock(&ctx->object_mutex);
      return;
   }
   struct npt_object *e = calloc(1, sizeof(*e));
   if (e) {
      e->id = id;
      _mesa_hash_table_insert(ctx->object_table, &e->id, e);
      if (ctx->object_waiters)
         cnd_broadcast(&ctx->object_cond);
   }
   mtx_unlock(&ctx->object_mutex);
   npt_log("object table: Create for id 0x%016" PRIx64 " failed on the "
           "host; its calls will be dropped", id);
}

/* Run a job taken off the queue (its `started` already set) and publish
 * the outcome on its pending entry.  Called without object_mutex. */
static void
npt_async_create_execute(struct npt_context *ctx, struct npt_async_create *job)
{
   void *obj = job->run(job);
   const bool failed = !obj;
   void *identity = obj ? npt_object_identity_of(obj) : NULL;

   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &job->guest_id);
   /* Every path that removes an id settles it first, so the entry is
    * still there and still ours. */
   struct npt_object *e = entry ? entry->data : NULL;
   assert(e && e->pending == job);
   if (e) {
      e->pending = NULL;
      if (obj) {
         e->host_ptr = obj;
         e->identity = identity;
         npt_identity_add_locked(ctx, identity, e->id, e->type);
         obj = NULL;
      }
   }
   if (ctx->object_waiters)
      cnd_broadcast(&ctx->object_cond);
   mtx_unlock(&ctx->object_mutex);

   if (obj)
      npt_com_release(obj);
   if (failed)
      npt_log("object table: Create for id 0x%016" PRIx64 " failed on the "
              "host; its calls will be dropped", job->guest_id);
   job->destroy(job);
}

/* Caller holds object_mutex.  An entry whose Create is still pending is
 * settled before anyone uses it: run here when no worker has started it
 * (a use is waiting, so it jumps the queue), otherwise wait for the
 * worker.  Returns the entry for the same id, now settled. */
static struct npt_object *
npt_context_settle_locked(struct npt_context *ctx, struct npt_object *e)
{
   while (e && e->pending) {
      struct npt_async_create *job = e->pending;
      const uint64_t id = e->id;
      if (!job->started) {
         job->started = true;
         list_del(&job->head);
         mtx_unlock(&ctx->object_mutex);
         npt_async_create_execute(ctx, job);
         mtx_lock(&ctx->object_mutex);
      } else {
         ctx->object_waiters++;
         cnd_wait(&ctx->object_cond, &ctx->object_mutex);
         ctx->object_waiters--;
      }
      struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
      e = entry ? entry->data : NULL;
   }
   return e;
}

static int
npt_async_create_worker(void *arg)
{
   struct npt_context *ctx = arg;

   char thread_name[16];
   snprintf(thread_name, ARRAY_SIZE(thread_name), "npt-create-%u",
            ctx->ctx_id);
   u_thread_setname(thread_name);

   mtx_lock(&ctx->object_mutex);
   for (;;) {
      if (ctx->async_create.stop)
         break;
      if (list_is_empty(&ctx->async_create.queue)) {
         cnd_wait(&ctx->async_create.cond, &ctx->object_mutex);
         continue;
      }
      struct npt_async_create *job =
         list_first_entry(&ctx->async_create.queue, struct npt_async_create,
                          head);
      list_del(&job->head);
      job->started = true;
      mtx_unlock(&ctx->object_mutex);
      npt_async_create_execute(ctx, job);
      mtx_lock(&ctx->object_mutex);
   }
   mtx_unlock(&ctx->object_mutex);
   return 0;
}

bool
npt_context_create_async(struct npt_context *ctx,
                         struct npt_async_create *job)
{
   if (!job->guest_id || !ctx->object_table)
      return false;

   mtx_lock(&ctx->object_mutex);
   if (ctx->async_create.stop ||
       _mesa_hash_table_search(ctx->object_table, &job->guest_id)) {
      mtx_unlock(&ctx->object_mutex);
      return false;
   }
   while (ctx->async_create.thread_count < NPT_ASYNC_CREATE_THREADS) {
      thrd_t *t = &ctx->async_create.threads[ctx->async_create.thread_count];
      if (thrd_create(t, npt_async_create_worker, ctx) != thrd_success)
         break;
      ctx->async_create.thread_count++;
   }
   struct npt_object *e = ctx->async_create.thread_count ?
                          calloc(1, sizeof(*e)) : NULL;
   if (!e) {
      mtx_unlock(&ctx->object_mutex);
      return false;
   }
   e->id = job->guest_id;
   e->type = job->type;
   e->regs = 1;
   e->pending = job;
   job->started = false;
   _mesa_hash_table_insert(ctx->object_table, &e->id, e);
   list_addtail(&job->head, &ctx->async_create.queue);
   cnd_signal(&ctx->async_create.cond);
   if (ctx->object_waiters)
      cnd_broadcast(&ctx->object_cond);
   mtx_unlock(&ctx->object_mutex);
   return true;
}

/* Context teardown, after every ring has stopped: nothing can queue or
 * wait any more.  Running jobs finish; queued ones are dropped with
 * their entries. */
static void
npt_async_create_fini(struct npt_context *ctx)
{
   mtx_lock(&ctx->object_mutex);
   ctx->async_create.stop = true;
   cnd_broadcast(&ctx->async_create.cond);
   mtx_unlock(&ctx->object_mutex);
   for (uint32_t i = 0; i < ctx->async_create.thread_count; i++)
      thrd_join(ctx->async_create.threads[i], NULL);
   ctx->async_create.thread_count = 0;
   list_for_each_entry_safe(struct npt_async_create, job,
                            &ctx->async_create.queue, head) {
      list_del(&job->head);
      job->destroy(job);
   }
}

/* Caller holds object_mutex.  Wait (bounded) for `id` to be registered
 * by another ring: a use decoded here can only have been written after
 * the guest wrote the Create, so the Create is published on some ring
 * and will be decoded unless that ring is wedged.  Returns the entry,
 * or NULL after the timeout / on fatal. */
static struct npt_object *
npt_context_await_object_locked(struct npt_context *ctx, uint64_t id)
{
   const uint64_t slice_ns = 10ull * 1000 * 1000;
   /* Longer than any legitimate cross-ring lag by orders of magnitude,
    * shorter than the guest's GPU timeout, so a ring wedged on a
    * registration that never comes drops the call before dxgkrnl
    * declares the device hung. */
   const uint64_t give_up_ns = 1000ull * 1000 * 1000;
   uint64_t waited_ns = 0;
   struct npt_ring *self = npt_ring_current();

   ctx->object_waiters++;
   for (;;) {
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->object_table, &id);
      if (entry || ctx->cs_fatal_error || (self && !self->started)) {
         ctx->object_waiters--;
         /* Ended by the ring's stop: the call is dropped, not run. */
         if (!entry && self && !self->started)
            self->cut = true;
         return entry ? entry->data : NULL;
      }
      if (waited_ns >= give_up_ns) {
         ctx->object_waiters--;
         npt_log("object table: id 0x%016" PRIx64 " still unregistered "
                 "after %" PRIu64 " ms; giving up", id,
                 waited_ns / 1000000);
         return NULL;
      }
      npt_cnd_wait_rel_ns(&ctx->object_cond, &ctx->object_mutex, slice_ns);
      waited_ns += slice_ns;
   }
}

/* Caller holds object_mutex.  Returns the object's identity when this was
 * the context's last registration of it, for npt_fence11_forget once the
 * lock is dropped; NULL otherwise. */
static void *
npt_context_unregister_locked(struct npt_context *ctx, struct hash_entry *entry)
{
   struct npt_object *e = entry->data;
   const uint64_t id = e->id;
   void *last = npt_identity_remove_locked(ctx, e) ? e->identity : NULL;
   free(e);
   _mesa_hash_table_remove(ctx->object_table, entry);
   /* Invalidate this id's slot in every decoder's lookup cache before
    * the id can be reused by a new object. */
   atomic_fetch_add_explicit(&ctx->object_gen[npt_lookup_cache_slot(id)],
                             1, memory_order_release);
   return last;
}

void *
npt_context_object_identity(void *obj)
{
   return npt_object_identity_of(obj);
}

void
npt_context_unregister_object(struct npt_context *ctx, uint64_t id)
{
   if (!id || !ctx || !ctx->object_table)
      return;

   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
   void *last = entry ? npt_context_unregister_locked(ctx, entry) : NULL;
   mtx_unlock(&ctx->object_mutex);
   if (last)
      npt_fence11_forget(ctx, last);
}

/* Accept on exact match, downcast (registered is a descendant of
 * expected), upcast (expected is a descendant of registered), or
 * IUnknown either way.  For npt_context_object_is, which picks an API
 * family; a lookup whose result has slots called on it uses
 * npt_object_type_has_slots_of instead. */
static bool
npt_object_type_is_compatible(npt_object_type actual,
                              npt_object_type expected)
{
   if (actual == expected)
      return true;
   if (expected == NPT_OBJECT_TYPE_IUNKNOWN ||
       actual == NPT_OBJECT_TYPE_IUNKNOWN)
      return true;
   return npt_object_type_has_ancestor(actual, expected) ||
          npt_object_type_has_ancestor(expected, actual);
}

/* Callers pick an API family with this for an id that is legitimately
 * either one, so a mismatch is an expected answer rather than a violation
 * to diagnose. */
bool
npt_context_object_is(struct npt_context *ctx, uint64_t id,
                      npt_object_type want)
{
   if (!id)
      return false;
   mtx_lock(&ctx->object_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &id);
   struct npt_object *obj = entry ? entry->data : NULL;
   if (!obj && npt_ring_current())
      obj = npt_context_await_object_locked(ctx, id);
   obj = npt_context_settle_locked(ctx, obj);
   const npt_object_type actual = obj ? obj->type : (npt_object_type)0;
   const bool present = obj && obj->host_ptr;
   mtx_unlock(&ctx->object_mutex);
   return present && npt_object_type_is_compatible(actual, want);
}

bool
npt_context_object_failed(struct npt_context *ctx, uint64_t id)
{
   if (!id)
      return false;
   mtx_lock(&ctx->object_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &id);
   const struct npt_object *obj =
      npt_context_settle_locked(ctx, entry ? entry->data : NULL);
   const bool failed = obj && !obj->host_ptr;
   mtx_unlock(&ctx->object_mutex);
   return failed;
}

/* Whether an object registered as `type` has every vtable slot of `want`:
 * the same interface or one derived from it.  Unlike
 * npt_object_type_is_compatible, neither IUnknown nor a base interface
 * qualifies. */
static bool
npt_object_type_has_slots_of(npt_object_type type, npt_object_type want)
{
   return type == want || npt_object_type_has_ancestor(type, want);
}

/* The object `id` names as the first of the `n` types of `expected` it
 * can be called as, that type's index in *which.  On a non-permissive
 * failure of a nonzero id, sets *miss and leaves the error policy to the
 * caller: npt_context_lookup_object goes decoder-fatal,
 * npt_cs_handle_lookup records a decoder-private miss the generated
 * dispatch may absorb.  `wait_always`: wait for a pending Create even
 * when permissive (an IUnknown argument the call requires). */
static void *
npt_context_lookup_object_impl(struct npt_context *ctx,
                               struct npt_cs_decoder *dec,
                               uint64_t id,
                               const npt_object_type *expected,
                               unsigned n,
                               unsigned *which,
                               bool *miss,
                               bool wait_always)
{
   if (!id)
      return NULL;

   /* Fast path: this decoder's private cache, valid while the slot's
    * generation has not moved since the entry was filled (see npt_cs.h).
    * The acquire load pairs with the release bump in unregister / type
    * change, so a hit can never hand out an id that was removed before
    * this call. */
   struct npt_cs_lookup_entry *ce = NULL;
   uint64_t gen = 0;
   if (likely(dec)) {
      const uint32_t slot = npt_lookup_cache_slot(id);
      gen = atomic_load_explicit(&ctx->object_gen[slot],
                                 memory_order_acquire);
      ce = &dec->lookup_cache[slot];
      if (likely(ce->id == id && ce->gen == gen)) {
         for (unsigned i = 0; i < n; i++) {
            if (likely(expected[i] == NPT_OBJECT_TYPE_IUNKNOWN ||
                       npt_object_type_has_slots_of(
                          (npt_object_type)ce->type, expected[i]))) {
               if (npt_profile_enabled())
                  npt_profile_record_lookup(0, false, 0);
               if (which)
                  *which = i;
               return ce->host_ptr;
            }
         }
      }
   }

   /* IUNKNOWN lookups are permissive: COM_RELEASE doesn't deref by type
    * and can legitimately race a Create that would register the id, and
    * an optional argument may name an object only the guest has.  They
    * wait for the Create only when asked to (`wait_always`): for an
    * argument the call requires. */
   bool permissive = false;
   for (unsigned i = 0; i < n; i++)
      permissive |= expected[i] == NPT_OBJECT_TYPE_IUNKNOWN;

   const uint64_t prof_t0 =
      npt_profile_enabled() ? npt_profile_now_ns() : 0;
   mtx_lock(&ctx->object_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &id);
   struct npt_object *obj = entry ? entry->data : NULL;
   /* Rings decode in parallel, so a use can reach this ring before the
    * ring carrying the Create has registered the id.  Wait for it here
    * rather than have the guest serialise the two rings. */
   if (!obj && (!permissive || wait_always) && npt_ring_current())
      obj = npt_context_await_object_locked(ctx, id);
   obj = npt_context_settle_locked(ctx, obj);
   const bool failed_create = obj && !obj->host_ptr;
   if (failed_create)
      obj = NULL;
   const npt_object_type actual = obj ? obj->type : (npt_object_type)0;
   void *host_ptr = obj ? obj->host_ptr : NULL;
   /* The generated dispatch calls `expected`'s vtable slots on what this
    * returns, so the object must be registered as `expected` or an
    * interface derived from it.  An id registered as IUnknown or as a
    * base interface is resolved through the object's other ids to one
    * registered so, which is then the pointer returned; with none it is
    * refused.  Not cached: the generation the cache checks is this id's,
    * not the other one's.  Each type is tried in turn, both ways, before
    * the next. */
   bool ok = false;
   bool resolved = false;
   struct npt_identity *ident = NULL;
   for (unsigned i = 0; obj && !ok && i < n; i++) {
      if (expected[i] == NPT_OBJECT_TYPE_IUNKNOWN ||
          npt_object_type_has_slots_of(actual, expected[i])) {
         ok = true;
      } else {
         if (!ident)
            ident = npt_identity_find_locked(ctx, obj->identity);
         const struct npt_object *as =
            ident ? npt_identity_pick_locked(ctx, ident, expected[i]) : NULL;
         if (as && npt_object_type_has_slots_of(as->type, expected[i])) {
            host_ptr = as->host_ptr;
            ok = resolved = true;
         }
      }
      if (ok && which)
         *which = i;
   }
   mtx_unlock(&ctx->object_mutex);
   if (obj && ce && !resolved) {
      /* Stamp the generation read before the table lookup: an unregister
       * that raced it bumps past this value and the entry reads stale. */
      ce->id = id;
      ce->host_ptr = host_ptr;
      ce->gen = gen;
      ce->type = (uint32_t)actual;
   }
   if (npt_profile_enabled()) {
      /* cmd_type=0: per-method attribution happens at the ring loop. */
      npt_profile_record_lookup(npt_profile_now_ns() - prof_t0, !ok, 0);
   }

   if (likely(ok))
      return host_ptr;

   /* Without `miss` the caller is only asking, and says nothing. */
   if (!miss)
      return NULL;

   char want[64] = "";
   for (unsigned i = 0, len = 0; i < n && len < sizeof(want); i++)
      len += snprintf(want + len, sizeof(want) - len, "%s%u",
                      i ? " or " : "", (unsigned)expected[i]);
   if (obj) {
      npt_log("object table: id 0x%016" PRIx64 " type mismatch "
              "(expected %s, registered %u)", id, want, (unsigned)actual);
   } else if (failed_create) {
      /* Reported once, at registration. */
   } else if (!permissive) {
      npt_log("object table: unregistered id 0x%016" PRIx64
              " (expected type %s)", id, want);
   }

   *miss = !permissive;
   return NULL;
}

void *
npt_context_lookup_object(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t id,
                          npt_object_type expected)
{
   bool miss = false;
   void *obj = npt_context_lookup_object_impl(ctx, dec, id, &expected, 1,
                                              NULL, &miss, false);
   if (miss && dec)
      npt_cs_decoder_set_fatal(dec);
   return obj;
}

void *
npt_context_lookup_object_any(struct npt_context *ctx,
                              struct npt_cs_decoder *dec,
                              uint64_t id,
                              const npt_object_type *expected,
                              unsigned n,
                              unsigned *which)
{
   bool miss = false;
   void *obj = npt_context_lookup_object_impl(ctx, dec, id, expected, n,
                                              which, &miss, false);
   if (miss && dec)
      npt_cs_decoder_set_fatal(dec);
   return obj;
}

void *
npt_context_try_lookup_object(struct npt_context *ctx,
                              struct npt_cs_decoder *dec,
                              uint64_t id,
                              npt_object_type expected)
{
   return npt_context_lookup_object_impl(ctx, dec, id, &expected, 1, NULL,
                                         NULL, false);
}

void *
npt_context_lookup_object_as(struct npt_context *ctx, uint64_t id,
                             npt_object_type want)
{
   return npt_context_lookup_object_impl(ctx, NULL, id, &want, 1, NULL, NULL,
                                         false);
}

void *
npt_context_lookup_object_as_any(struct npt_context *ctx, uint64_t id,
                                 const npt_object_type *want, unsigned n,
                                 unsigned *which)
{
   return npt_context_lookup_object_impl(ctx, NULL, id, want, n, which, NULL,
                                         false);
}

/* == Releases a decoder may still be using ================================
 * The guest releases an object on one thread -- the context path, or any
 * ring -- while another may be inside a call it looked the object up for:
 * calls hold no reference of their own, and a guest that releases out of
 * order would have the host library free the object under the call.  So
 * the last host reference goes only once every decoder that was inside a
 * command when the id left the table has left it: none can find the id
 * after that (the table and every lookup cache lose it first), and what a
 * command looked up it uses only until its end.  A command that waits
 * long (a peer ring, a back-end call) holds the releases made meanwhile;
 * a decoder that runs no command holds none. */
struct npt_retire {
   struct list_head head;
   void *obj;
   void *heap_import;
   uint32_t count;
   struct {
      struct npt_cs_decoder *dec;
      uint32_t seq;
   } wait[];
};

static void
npt_context_retire_now(struct npt_context *ctx, void *obj, void *heap_import)
{
   npt_com_release(obj);
   /* Only after the host library dropped the heap, and with it the
    * import: releasing the pin can complete a deferred munmap. */
   npt_heap12_drop_released(ctx, heap_import);
}

/* Release what no decoder waits out any more. */
static void
npt_context_retire_run(struct npt_context *ctx)
{
   struct list_head ready;
   list_inithead(&ready);
   mtx_lock(&ctx->deferred_mutex);
   list_for_each_entry_safe(struct npt_retire, r, &ctx->retires, head) {
      for (uint32_t i = 0; i < r->count;) {
         if (atomic_load(&r->wait[i].dec->cmd_seq) != r->wait[i].seq)
            r->wait[i] = r->wait[--r->count];
         else
            i++;
      }
      if (!r->count) {
         list_del(&r->head);
         list_addtail(&r->head, &ready);
      }
   }
   atomic_store(&ctx->retire_pending, !list_is_empty(&ctx->retires));
   mtx_unlock(&ctx->deferred_mutex);

   list_for_each_entry_safe(struct npt_retire, r, &ready, head) {
      list_del(&r->head);
      npt_context_retire_now(ctx, r->obj, r->heap_import);
      free(r);
   }
}

/* The decoder of the thread this is: a ring's, or else the context's
 * (the context path, or its teardown, when no command runs). */
static struct npt_cs_decoder *
npt_context_current_decoder(struct npt_context *ctx)
{
   struct npt_ring *ring = npt_ring_current();
   return ring ? &ring->decoder : &ctx->decoder;
}

/* Whether a release waits for `dec`: inside a command, and not the
 * releasing thread's own -- the release is its current command, and what
 * its earlier ones looked up they no longer use. */
static bool
npt_context_retire_waits(const struct npt_cs_decoder *dec,
                         const struct npt_cs_decoder *self, uint32_t seq)
{
   return dec != self && (seq & 1);
}

/* The guest's last host reference to `obj`, whose id has left the table:
 * released now when no other decoder is inside a command, else once each
 * one that is has left it. */
static void
npt_context_retire_object(struct npt_context *ctx, void *obj,
                          void *heap_import)
{
   const struct npt_cs_decoder *self = npt_context_current_decoder(ctx);
   /* Pairs with npt_context_decoder_enter: either the decoder's command
    * began after the id left the table and cannot find it, or it is seen
    * inside its command here. */
   atomic_thread_fence(memory_order_seq_cst);
   mtx_lock(&ctx->deferred_mutex);
   uint32_t busy = 0;
   for (uint32_t i = 0; i < ctx->decoder_count; i++)
      busy += npt_context_retire_waits(ctx->decoders[i], self,
                                       atomic_load(&ctx->decoders[i]->cmd_seq));
   struct npt_retire *r =
      busy ? malloc(sizeof(*r) + busy * sizeof(r->wait[0])) : NULL;
   if (r) {
      r->obj = obj;
      r->heap_import = heap_import;
      r->count = 0;
      for (uint32_t i = 0; i < ctx->decoder_count; i++) {
         const uint32_t seq = atomic_load(&ctx->decoders[i]->cmd_seq);
         if (npt_context_retire_waits(ctx->decoders[i], self, seq) &&
             r->count < busy) {
            r->wait[r->count].dec = ctx->decoders[i];
            r->wait[r->count].seq = seq;
            r->count++;
         }
      }
      list_addtail(&r->head, &ctx->retires);
      atomic_store(&ctx->retire_pending, true);
   }
   mtx_unlock(&ctx->deferred_mutex);

   if (!busy) {
      npt_context_retire_now(ctx, obj, heap_import);
   } else if (!r) {
      /* Kept rather than freed under a call: a leaked reference. */
      npt_log("object table: no memory to defer a release; the object is "
              "kept");
   } else {
      /* A decoder that left before retire_pending was set did not look:
       * whatever it waited out is released here. */
      npt_context_retire_run(ctx);
   }
}

void
npt_context_decoder_enter(struct npt_cs_decoder *dec)
{
   if (dec->cmd_depth++)
      return;
   atomic_fetch_add(&dec->cmd_seq, 1);
   /* Before the command's first lookup: pairs with the fence in
    * npt_context_retire_object. */
   atomic_thread_fence(memory_order_seq_cst);
}

void
npt_context_decoder_leave(struct npt_context *ctx, struct npt_cs_decoder *dec)
{
   if (--dec->cmd_depth)
      return;
   atomic_fetch_add(&dec->cmd_seq, 1);
   if (atomic_load(&ctx->retire_pending))
      npt_context_retire_run(ctx);
}

bool
npt_context_decoder_register(struct npt_context *ctx,
                             struct npt_cs_decoder *dec)
{
   mtx_lock(&ctx->deferred_mutex);
   const bool ok = ctx->decoder_count < NPT_CONTEXT_DECODERS_MAX;
   if (ok)
      ctx->decoders[ctx->decoder_count++] = dec;
   mtx_unlock(&ctx->deferred_mutex);
   return ok;
}

void
npt_context_decoder_unregister(struct npt_context *ctx,
                               struct npt_cs_decoder *dec)
{
   mtx_lock(&ctx->deferred_mutex);
   for (uint32_t i = 0; i < ctx->decoder_count; i++) {
      if (ctx->decoders[i] == dec) {
         ctx->decoders[i] = ctx->decoders[--ctx->decoder_count];
         break;
      }
   }
   /* It runs no command any more: nothing waits for it. */
   list_for_each_entry(struct npt_retire, r, &ctx->retires, head) {
      for (uint32_t i = 0; i < r->count;) {
         if (r->wait[i].dec == dec)
            r->wait[i] = r->wait[--r->count];
         else
            i++;
      }
   }
   mtx_unlock(&ctx->deferred_mutex);
   npt_context_retire_run(ctx);
}

void
npt_context_release_object(struct npt_context *ctx, uint64_t guest_id)
{
   if (!guest_id || !ctx || !ctx->object_table)
      return;

   /* Permissive: stray RELEASE on an unregistered id (e.g. racing a
    * host-failed QI) is silent; the guest-side wrapper dtor emits
    * COM_RELEASE unconditionally. */
   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &guest_id);
   struct npt_object *e =
      npt_context_settle_locked(ctx, entry ? entry->data : NULL);
   if (!e) {
      mtx_unlock(&ctx->object_mutex);
      return;
   }
   entry = _mesa_hash_table_search(ctx->object_table, &guest_id);
   void *obj = e->host_ptr;
   if (obj && e->regs > 1) {
      /* A surplus registration: the id stays, with the state keyed by
       * it (feedback, heap pins), and only its host-library ref goes. */
      e->regs--;
      mtx_unlock(&ctx->object_mutex);
      npt_com_release(obj);
      return;
   }
   /* The id leaves the table under the lock, so no canonical answer can
    * name it again on its way out. */
   void *last = npt_context_unregister_locked(ctx, entry);
   mtx_unlock(&ctx->object_mutex);

   /* The guest's last reference to a fence it raised from the CPU: what
    * its Waits hold goes on before the guest's reference does. */
   if (last)
      npt_fence11_forget(ctx, last);

   /* Order: feedback_unregister BEFORE IUnknown::Release, otherwise a
    * between-commands poll could call GetData / GetCompletedValue on
    * a freed pointer. */
   npt_feedback_unregister(ctx, guest_id);

   /* Out of the import table now, as the id is out of the object table:
    * the guest may reuse it at once. */
   void *heap_import = npt_heap12_take_released(ctx, guest_id);
   if (!obj) {
      npt_heap12_drop_released(ctx, heap_import);
      return;
   }

   npt_context_retire_object(ctx, obj, heap_import);
}

void *
npt_context_hold_object_as(struct npt_context *ctx, uint64_t id,
                           npt_object_type want, void **identity)
{
   if (!id)
      return NULL;
   void *held = NULL;
   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry = _mesa_hash_table_search(ctx->object_table, &id);
   struct npt_object *obj = entry ? entry->data : NULL;
   /* The Create may still be on its way on a ring other than the one (or
    * the context) asking: wait for it, as a use on a ring does. */
   if (!obj)
      obj = npt_context_await_object_locked(ctx, id);
   obj = npt_context_settle_locked(ctx, obj);
   if (obj && obj->host_ptr) {
      /* Exactly the type, or a later interface of it: the caller hands the
       * pointer to code which takes nothing else.  An id registered as a
       * base interface resolves through the object's other ids, as a
       * lookup does. */
      const struct npt_object *as = obj;
      if (!npt_object_type_has_slots_of(obj->type, want)) {
         struct npt_identity *ident =
            npt_identity_find_locked(ctx, obj->identity);
         as = ident ? npt_identity_pick_locked(ctx, ident, want) : NULL;
         if (as && !npt_object_type_has_slots_of(as->type, want))
            as = NULL;
      }
      if (as) {
         held = as->host_ptr;
         npt_com_add_ref(held);
         if (identity)
            *identity = obj->identity ? obj->identity : held;
      }
   }
   mtx_unlock(&ctx->object_mutex);
   return held;
}

bool
npt_context_identity_registered(struct npt_context *ctx, void *identity)
{
   mtx_lock(&ctx->object_mutex);
   const bool registered = npt_identity_find_locked(ctx, identity) != NULL;
   mtx_unlock(&ctx->object_mutex);
   return registered;
}

HRESULT
npt_context_query_interface(struct npt_context *ctx,
                            uint64_t src_guest_id,
                            const GUID *riid,
                            uint64_t new_guest_id,
                            struct npt_wire_object_ref *ref)
{
   memset(ref, 0, sizeof(*ref));
   /* The source may have been created on another ring whose decoder
    * has not reached the Create yet, so wait for it explicitly. */
   void *src = NULL;
   void *identity = NULL;
   npt_object_type src_type = NPT_OBJECT_TYPE_INVALID;
   mtx_lock(&ctx->object_mutex);
   struct hash_entry *entry =
      _mesa_hash_table_search(ctx->object_table, &src_guest_id);
   struct npt_object *obj = entry ? entry->data : NULL;
   if (!obj && src_guest_id && npt_ring_current())
      obj = npt_context_await_object_locked(ctx, src_guest_id);
   obj = npt_context_settle_locked(ctx, obj);
   if (obj) {
      src = obj->host_ptr;
      identity = obj->identity;
      src_type = obj->type;
   }
   /* Held until the source has answered: the calls below are made without
    * the lock, and a COM_RELEASE of the id decoded meanwhile on another
    * ring would otherwise free it under them. */
   if (src && new_guest_id)
      npt_com_add_ref(src);
   mtx_unlock(&ctx->object_mutex);
   if (!src || !new_guest_id)
      return NPT_E_NOINTERFACE;

   /* The context extension is no interface of the backend's: it is the
    * immediate context itself, registered again as the extension's family,
    * whose one method the backend's embedder export serves
    * (npt_overrides_d3d11_ext.c).  A backend without the export, or any
    * other object, has no such interface.  The source must be registered
    * as a device context exactly (or a later one of the family), not as
    * anything compatible with one: an object registered only as IUnknown
    * would pass that, and the ID3D11DeviceContext vtable slot called below
    * could then be past the end of its vtable. */
   if (!memcmp(riid, &NPT_IID_ID3D11NeptuneExtContext, sizeof(GUID))) {
      const struct npt_d3d_library *lib = npt_renderer_get_library();
      if (!lib || !lib->pfn_d3d11_context_blt ||
          (src_type != NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT &&
           !npt_object_type_has_ancestor(src_type,
                                         NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT))) {
         npt_com_release(src);
         return NPT_E_NOINTERFACE;
      }
      typedef uint32_t (NPT_STDMETHODCALLTYPE *PFN_GetType)(void *self);
      PFN_GetType get_type =
         NPT_COM_VTBL_FUNC(PFN_GetType, npt_com_vtable(src),
                           NPT_VTBL_ID3D11DeviceContext_GetType);
      if (get_type(src) != 0 /* D3D11_DEVICE_CONTEXT_IMMEDIATE */) {
         npt_com_release(src);
         return NPT_E_NOINTERFACE;
      }
      /* The registration takes the hold's ref. */
      npt_context_register_canonical_as(
         ctx, new_guest_id, src, identity,
         NPT_OBJECT_TYPE_ID3D11NEPTUNEEXTCONTEXT, ref);
      return NPT_S_OK;
   }

   void *out = NULL;
   HRESULT hr = npt_com_query_interface(src, riid, &out);
   npt_com_release(src);
   /* An interface QueryInterface hands out belongs to the object it was
    * asked of, by COM's rule, so the result joins the source's identity
    * whatever the backend's own IUnknown says (a backend whose DXGI view
    * of a device answers IUnknown with another pointer would otherwise
    * split the object in two).  Resolve the type via the IID table so
    * later lookups validate exactly; unknown IIDs fall back to IUNKNOWN,
    * which answers the object's primary. */
   if (NPT_SUCCEEDED(hr) && out)
      npt_context_register_canonical_as(ctx, new_guest_id, out, identity,
                                        npt_object_type_from_iid(riid), ref);
   return hr;
}

static void *
npt_cs_handle_lookup_impl(struct npt_dispatch_context *dispatch,
                          npt_object_id id,
                          npt_object_type type,
                          bool wait_always)
{
   if (!id)
      return NULL;
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   bool miss = false;
   void *obj = npt_context_lookup_object_impl(ctx, dispatch->decoder, id,
                                              &type, 1, NULL, &miss,
                                              wait_always);
   if (miss)
      npt_cs_decoder_note_handle_miss(dispatch->decoder);
   return obj;
}

/* Out-of-line because npt_cs.h must not include npt_context.h
 * (header cycle through the generated dispatch types). */
void *
npt_cs_handle_lookup(struct npt_dispatch_context *dispatch,
                     npt_object_id id,
                     npt_object_type type)
{
   return npt_cs_handle_lookup_impl(dispatch, id, type, false);
}

void *
npt_cs_handle_lookup_wait(struct npt_dispatch_context *dispatch,
                          npt_object_id id,
                          npt_object_type type)
{
   return npt_cs_handle_lookup_impl(dispatch, id, type, true);
}

void
npt_cs_handle_note_miss(struct npt_dispatch_context *dispatch)
{
   npt_cs_decoder_note_handle_miss(dispatch->decoder);
}

void
npt_cs_handle_register_guest_id(struct npt_dispatch_context *dispatch,
                                uint64_t guest_id,
                                void *obj,
                                npt_object_type type)
{
   if (!guest_id || !obj)
      return;
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   npt_context_register_object(ctx, guest_id, obj, type);
}

void
npt_cs_handle_register_canonical_guest_id(struct npt_dispatch_context *dispatch,
                                          uint64_t guest_id,
                                          void *obj,
                                          npt_object_type type,
                                          struct npt_wire_object_ref *ref)
{
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   npt_context_register_canonical_object(ctx, guest_id, obj, type, ref);
}

void
npt_cs_handle_register_failed_guest_id(struct npt_dispatch_context *dispatch,
                                       uint64_t guest_id)
{
   if (!guest_id)
      return;
   npt_context_register_failed_object(npt_context_from_dispatch(dispatch),
                                      guest_id);
}

void
npt_cs_handle_release_guest_id(struct npt_dispatch_context *dispatch,
                               uint64_t guest_id)
{
   /* The call ran on this ring, and the guest learnt nothing of the id,
    * so nothing else can name it: no ordering with other rings. */
   npt_context_release_object(npt_context_from_dispatch(dispatch), guest_id);
}

/* ---------------------------------------------------------------------- */
/* Deferred COM_RELEASE                                                   */
/* ---------------------------------------------------------------------- */

struct npt_deferred_release {
   struct list_head head;
   uint64_t guest_id;
   _Atomic uint32_t pending;
   uint32_t count;
   struct npt_ring_watch watch[];
};

void
npt_context_deferred_release_settle(struct npt_context *ctx,
                                    struct npt_deferred_release *d)
{
   if (atomic_fetch_sub_explicit(&d->pending, 1, memory_order_acq_rel) != 1)
      return;

   mtx_lock(&ctx->deferred_mutex);
   list_del(&d->head);
   mtx_unlock(&ctx->deferred_mutex);

   npt_context_release_object(ctx, d->guest_id);
   free(d);
}

void
npt_context_release_object_ordered(struct npt_context *ctx,
                                   uint64_t guest_id,
                                   const struct npt_cmd_com_release_wait *wait,
                                   uint32_t count)
{
   if (!guest_id)
      return;

   /* Each named ring that has not yet decoded past its position gets a
    * watch; the ring thread that settles the last watch runs the
    * release.  Rings are resolved under ring_mutex, which keeps them
    * alive while the watch is placed; one that is gone decodes nothing
    * more, and one the context path has not registered yet is waited
    * for, since the guest can name a ring before the host has seen its
    * CREATE_RING -- for a bounded time, after which the context is fatal
    * (npt_ring_lookup_wait_locked). */
   mtx_lock(&ctx->ring_mutex);
   struct npt_deferred_release *d =
      count ? malloc(sizeof(*d) + count * sizeof(d->watch[0])) : NULL;
   if (!d) {
      mtx_unlock(&ctx->ring_mutex);
      npt_context_release_object(ctx, guest_id);
      return;
   }
   d->guest_id = guest_id;
   d->count = 0;
   /* Held by this registration pass, so a watch settled by a fast ring
    * cannot run the release before every watch is placed. */
   atomic_store_explicit(&d->pending, 1, memory_order_relaxed);
   mtx_lock(&ctx->deferred_mutex);
   list_addtail(&d->head, &ctx->deferred_releases);
   mtx_unlock(&ctx->deferred_mutex);

   for (uint32_t i = 0; i < count; i++) {
      /* A ring the guest named but the context path has not registered
       * yet is waited for (ring_mutex is dropped inside); one that was
       * destroyed decoded everything it will ever decode.  NULL once the
       * context is fatal, as it is when the ring never came: what is
       * left is placed no watch, and the release settles below. */
      struct npt_ring *r = npt_ring_lookup_wait_locked(ctx, wait[i].ring_id);
      if (!r)
         continue;
      /* The guest names the position it had published on each ring; one
       * past the tail may never be reached, and its watch would hold the
       * release for as long as the ring lives. */
      if (!npt_ring_seqno_published(r, wait[i].seqno)) {
         npt_log("com_release: object 0x%016" PRIx64 " ordered after ring %"
                 PRIu64 " reaching %u, past its tail %u; the context is "
                 "fatal", guest_id, r->id, wait[i].seqno,
                 npt_ring_load_tail(r));
         ctx->cs_fatal_error = true;
         break;
      }
      if (npt_seqno_ge(npt_ring_load_head(r), wait[i].seqno))
         continue;
      struct npt_ring_watch *w = &d->watch[d->count++];
      w->release = d;
      w->seqno = wait[i].seqno;
      atomic_fetch_add_explicit(&d->pending, 1, memory_order_relaxed);
      npt_ring_watch_add(r, w);
   }
   mtx_unlock(&ctx->ring_mutex);

   npt_context_deferred_release_settle(ctx, d);
}

struct npt_context *
npt_context_create(uint32_t ctx_id,
                   npt_renderer_retire_fence_callback_type retire_fence,
                   size_t debug_len,
                   const char *debug_name)
{
   struct npt_context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return NULL;

   ctx->ctx_id = ctx_id;
   ctx->retire_fence = retire_fence;

#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   ctx->on_worker_thread = true;
#else
   ctx->on_worker_thread = false;
#endif

   if (debug_name && debug_len) {
      ctx->debug_name = malloc(debug_len + 1);
      if (!ctx->debug_name)
         goto err_debug_name;
      memcpy(ctx->debug_name, debug_name, debug_len);
      ctx->debug_name[debug_len] = '\0';
   }

   if (mtx_init(&ctx->ring_mutex, mtx_plain) != thrd_success)
      goto err_ring_mutex;
   if (cnd_init(&ctx->ring_cond) != thrd_success)
      goto err_ring_cond;

   list_inithead(&ctx->rings);

   if (mtx_init(&ctx->wait_ring.mutex, mtx_plain) != thrd_success)
      goto err_wait_ring_mutex;

   if (cnd_init(&ctx->wait_ring.cond) != thrd_success)
      goto err_wait_ring_cond;

   if (mtx_init(&ctx->resource_mutex, mtx_plain) != thrd_success)
      goto err_resource_mutex;

   ctx->resource_table = _mesa_hash_table_create(NULL, hash_uint32, equal_uint32);
   if (!ctx->resource_table)
      goto err_resource_table;

   if (mtx_init(&ctx->pending_blob_mutex, mtx_plain) != thrd_success)
      goto err_pending_blob_mutex;

   ctx->pending_blob_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->pending_blob_table)
      goto err_pending_blob_table;

   if (mtx_init(&ctx->heap_import_mutex, mtx_plain) != thrd_success)
      goto err_heap_import_mutex;

   ctx->heap_import_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->heap_import_table)
      goto err_heap_import_table;

   if (mtx_init(&ctx->sync_queues_mutex, mtx_plain) != thrd_success)
      goto err_sync_queues_mutex;
   if (mtx_init(&ctx->timeline_mutex, mtx_plain) != thrd_success)
      goto err_timeline_mutex;
   for (uint32_t i = 0; i < NPT_EVENT_RING_BASE; i++)
      list_inithead(&ctx->timelines[i]);

   if (!npt_event_init(ctx))
      goto err_event;

   if (mtx_init(&ctx->object_mutex, mtx_plain) != thrd_success)
      goto err_object_mutex;
   if (cnd_init(&ctx->object_cond) != thrd_success)
      goto err_object_cond;
   ctx->object_waiters = 0;
   if (cnd_init(&ctx->async_create.cond) != thrd_success)
      goto err_async_create_cond;
   list_inithead(&ctx->async_create.queue);
   for (uint32_t i = 0; i < NPT_CS_LOOKUP_CACHE_SIZE; i++)
      atomic_store_explicit(&ctx->object_gen[i], 0, memory_order_relaxed);

   if (mtx_init(&ctx->deferred_mutex, mtx_plain) != thrd_success)
      goto err_deferred_mutex;
   if (!npt_fence11_init(ctx)) {
      mtx_destroy(&ctx->deferred_mutex);
      goto err_deferred_mutex;
   }
   list_inithead(&ctx->deferred_releases);
   list_inithead(&ctx->retires);
   atomic_store(&ctx->retire_pending, false);
   ctx->decoder_count = 0;

   ctx->object_table =
      _mesa_hash_table_create(NULL, hash_uint64, equal_uint64);
   if (!ctx->object_table)
      goto err_object_table;
   ctx->identity_table = _mesa_pointer_hash_table_create(NULL);
   if (!ctx->identity_table)
      goto err_identity_table;

   if (!npt_descriptor_heaps_init(&ctx->descriptor_heaps))
      goto err_descriptor_heaps;

   if (npt_cs_encoder_init(&ctx->encoder, &ctx->cs_fatal_error))
      goto err_encoder;

   if (npt_cs_decoder_init(&ctx->decoder, &ctx->cs_fatal_error))
      goto err_decoder;
   npt_context_decoder_register(ctx, &ctx->decoder);

   npt_feedback_init(ctx);

   npt_context_init_dispatch(ctx);

   list_inithead(&ctx->head);

   npt_log("created Neptune context %u (%.*s)", ctx_id, (int)debug_len,
           debug_name ? debug_name : "");

   return ctx;

err_decoder:
   npt_cs_encoder_fini(&ctx->encoder);
err_encoder:
   npt_descriptor_heaps_fini(&ctx->descriptor_heaps);
err_descriptor_heaps:
   _mesa_hash_table_destroy(ctx->identity_table, NULL);
err_identity_table:
   _mesa_hash_table_destroy(ctx->object_table, NULL);
err_object_table:
   npt_fence11_fini(ctx);
   mtx_destroy(&ctx->deferred_mutex);
err_deferred_mutex:
   cnd_destroy(&ctx->async_create.cond);
err_async_create_cond:
   cnd_destroy(&ctx->object_cond);
err_object_cond:
   mtx_destroy(&ctx->object_mutex);
err_object_mutex:
   npt_event_fini(ctx);
err_event:
   mtx_destroy(&ctx->timeline_mutex);
err_timeline_mutex:
   mtx_destroy(&ctx->sync_queues_mutex);
err_sync_queues_mutex:
   _mesa_hash_table_destroy(ctx->heap_import_table, NULL);
err_heap_import_table:
   mtx_destroy(&ctx->heap_import_mutex);
err_heap_import_mutex:
   _mesa_hash_table_destroy(ctx->pending_blob_table, NULL);
err_pending_blob_table:
   mtx_destroy(&ctx->pending_blob_mutex);
err_pending_blob_mutex:
   _mesa_hash_table_destroy(ctx->resource_table, NULL);
err_resource_table:
   mtx_destroy(&ctx->resource_mutex);
err_resource_mutex:
   cnd_destroy(&ctx->wait_ring.cond);
err_wait_ring_cond:
   mtx_destroy(&ctx->wait_ring.mutex);
err_wait_ring_mutex:
   cnd_destroy(&ctx->ring_cond);
err_ring_cond:
   mtx_destroy(&ctx->ring_mutex);
err_ring_mutex:
   free(ctx->debug_name);
err_debug_name:
   free(ctx);
   return NULL;
}

void
npt_context_destroy(struct npt_context *ctx)
{
   npt_log("destroying Neptune context %u", ctx->ctx_id);

   /* Stop the ring monitor before the rings so it can't touch a ring
    * mid-teardown. */
   npt_context_ring_monitor_fini(ctx);

   /* Before the rings stop: a ring thread blocked in the back end on work
    * held behind a fence the guest raises would never return. */
   npt_fence11_close(ctx);

   /* A ring thread waiting for a ring the guest named and never created
    * gives up now, rather than when its own ring's stop reaches it. */
   mtx_lock(&ctx->ring_mutex);
   ctx->rings_closing = true;
   cnd_broadcast(&ctx->ring_cond);
   mtx_unlock(&ctx->ring_mutex);

   /* Stopped without ring_mutex, which a ring thread may take on its way
    * out; unlinked under it, since the rings left and the sync queues may
    * still walk the list (npt_context_set_rings_fatal).  Every ring is
    * stopped before any is freed: a ring's thread waiting on another
    * (WAIT_PEER) wakes from that one's stop still holding it. */
   list_for_each_entry (struct npt_ring, ring, &ctx->rings, head)
      npt_ring_stop(ring);
   /* Nothing more is decoded: every deferred release watching a ring has
    * what it waits for, and runs now, while the back end's objects are
    * all there. */
   list_for_each_entry (struct npt_ring, ring, &ctx->rings, head)
      npt_ring_settle_all_watches(ring);
   list_for_each_entry_safe (struct npt_ring, ring, &ctx->rings, head) {
      mtx_lock(&ctx->ring_mutex);
      npt_ring_destroy(ring);
      mtx_unlock(&ctx->ring_mutex);
   }
   /* No decoder runs a command now: what the guest released while one did
    * goes, while the back end's objects are all there. */
   npt_context_decoder_unregister(ctx, &ctx->decoder);

   for (uint32_t i = 0; i < ARRAY_SIZE(ctx->sync_queues); i++) {
      if (ctx->sync_queues[i]) {
         npt_queue_destroy(ctx->sync_queues[i]);
         ctx->sync_queues[i] = NULL;
      }
   }
   mtx_destroy(&ctx->sync_queues_mutex);

   npt_context_timeline_drain(ctx);
   mtx_destroy(&ctx->timeline_mutex);

   /* Retire fences still parked awaiting their ARM before the event
    * state (and its lists) go away, so guest waiters unblock. */
   npt_event_drain_parked_fences(ctx);
   npt_event_fini(ctx);

   /* Every watch of every ring was settled above, which ran every
    * deferred release. */
   assert(list_is_empty(&ctx->deferred_releases));
   cnd_destroy(&ctx->ring_cond);
   free(ctx->destroyed_ring_ids);
   mtx_destroy(&ctx->deferred_mutex);

   npt_async_create_fini(ctx);
   npt_fence11_fini(ctx);

   /* Guests are expected to release every COM object before context
    * teardown.  Free any straggler entries to plug a guest leak. */
   hash_table_foreach(ctx->object_table, entry) {
      free(entry->data);
   }
   _mesa_hash_table_destroy(ctx->object_table, NULL);
   hash_table_foreach(ctx->identity_table, entry) {
      struct npt_identity *ident = entry->data;
      free(ident->ids);
      free(ident);
   }
   _mesa_hash_table_destroy(ctx->identity_table, NULL);
   cnd_destroy(&ctx->async_create.cond);
   cnd_destroy(&ctx->object_cond);
   mtx_destroy(&ctx->object_mutex);
   npt_descriptor_heaps_fini(&ctx->descriptor_heaps);

   npt_feedback_fini(ctx);

   npt_cs_decoder_fini(&ctx->decoder);
   npt_cs_encoder_fini(&ctx->encoder);

   /* Before the resource table goes away, so a zombie held up only by
    * the import table is not freed twice. */
   npt_heap12_context_fini(ctx);
   _mesa_hash_table_destroy(ctx->heap_import_table, NULL);
   mtx_destroy(&ctx->heap_import_mutex);

   _mesa_hash_table_destroy(ctx->resource_table, npt_context_free_resource);
   mtx_destroy(&ctx->resource_mutex);

   if (ctx->sync_maps.count)
      npt_log("context destroyed with %u sync map(s) still active",
              ctx->sync_maps.count);
   free(ctx->sync_maps.entries);

   hash_table_foreach(ctx->pending_blob_table, entry) {
      struct npt_pending_blob *pb = entry->data;
      if (pb->fd >= 0)
         close(pb->fd);
      free(pb);
   }
   _mesa_hash_table_destroy(ctx->pending_blob_table, NULL);
   mtx_destroy(&ctx->pending_blob_mutex);

   cnd_destroy(&ctx->wait_ring.cond);
   mtx_destroy(&ctx->wait_ring.mutex);

   mtx_destroy(&ctx->ring_mutex);

   free(ctx->debug_name);
   free(ctx);
}

void
npt_context_on_ring_seqno_update(struct npt_context *ctx,
                                 uint64_t ring_id,
                                 uint32_t ring_seqno)
{
   /* Steady-state fast path skips the per-command mutex.  Writers
    * publish .id under the mutex with release semantics; an acquire
    * load returning 0 or a different ring_id means there is nothing
    * to signal.  The wait path re-checks the ring head after setting
    * .id, so a wakeup racing with a setter falls through to the
    * producer's next call. */
   if (likely(atomic_load_explicit(&ctx->wait_ring.id,
                                   memory_order_acquire) != ring_id))
      return;

   mtx_lock(&ctx->wait_ring.mutex);
   if (ctx->wait_ring.id == ring_id &&
       npt_seqno_ge(ring_seqno, ctx->wait_ring.seqno))
      cnd_signal(&ctx->wait_ring.cond);
   mtx_unlock(&ctx->wait_ring.mutex);
}

bool
npt_context_get_wait_ring_seqno(struct npt_context *ctx,
                                uint64_t ring_id,
                                uint32_t *out_seqno)
{
   /* Same lockless check as on_ring_seqno_update: .id is published
    * under the mutex with release semantics, so an acquire load that
    * names another ring, or none, needs no lock.  Only a ring that is
    * being waited on takes the mutex to read the seqno. */
   if (likely(atomic_load_explicit(&ctx->wait_ring.id,
                                   memory_order_acquire) != ring_id))
      return false;

   bool wait_ring = false;
   mtx_lock(&ctx->wait_ring.mutex);
   if (ctx->wait_ring.id == ring_id) {
      wait_ring = true;
      *out_seqno = ctx->wait_ring.seqno;
   }
   mtx_unlock(&ctx->wait_ring.mutex);
   return wait_ring;
}

static void
npt_context_wake_rings(struct npt_context *ctx,
                       void (*wake)(struct npt_ring *ring))
{
   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
      wake(r);
   }
   mtx_unlock(&ctx->ring_mutex);
}

/* A feedback entry can be armed from a thread other than the ring
 * thread that will poll it, and a ring thread with an empty pending list
 * parks in an unbounded wait.  Without this the entry would sit unpolled
 * and the guest would wait forever on a value that is never published. */
void
npt_context_notify_rings_feedback(struct npt_context *ctx)
{
   if (!ctx)
      return;

   npt_context_wake_rings(ctx, npt_ring_notify_feedback);
}

void
npt_context_set_rings_fatal(struct npt_context *ctx)
{
   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head)
      npt_ring_set_status_bits(r, NPT_RING_STATUS_FATAL_BIT);
   mtx_unlock(&ctx->ring_mutex);
}

void
npt_context_on_ring_fatal(struct npt_context *ctx)
{
   ctx->cs_fatal_error = true;
   npt_context_set_rings_fatal(ctx);
   /* A ring thread may be blocked in the back end on work held behind
    * such a fence, which nothing will raise now. */
   npt_fence11_close(ctx);

   mtx_lock(&ctx->wait_ring.mutex);
   cnd_signal(&ctx->wait_ring.cond);
   mtx_unlock(&ctx->wait_ring.mutex);

   /* Wake any ring thread parked in WAIT_VIRTQUEUE_SEQNO or idle so
    * it observes the fatal flag (both waits share ring->mutex/cond). */
   npt_context_wake_rings(ctx, npt_ring_wake);

   /* A fence parked for its arm waits for a command nothing decodes any
    * more; the rings say FATAL by now. */
   npt_event_drain_parked_fences(ctx);
}

/* Ring monitor (ALIVE-bit reporter) */

static int
npt_context_ring_monitor_thread(void *arg)
{
   struct npt_context *ctx = arg;

   char thread_name[16];
   snprintf(thread_name, ARRAY_SIZE(thread_name), "npt-mon-%u", ctx->ctx_id);
   u_thread_setname(thread_name);

   int ret = thrd_busy;
   while (ctx->ring_monitor.started) {
      /* Fire ALIVE on first iteration AND on every period timeout.
       * Treating thrd_timeout as an error would silently wedge the
       * guest watchdog on the first period; only real errors break. */
      if (ret == thrd_busy || ret == thrd_timeout) {
         mtx_lock(&ctx->ring_mutex);
         list_for_each_entry (struct npt_ring, ring, &ctx->rings, head) {
            if (ring->monitor)
               npt_ring_heartbeat(ring);
         }
         mtx_unlock(&ctx->ring_mutex);
         ret = 0;
      } else if (ret) {
         break;
      }
      /* ret == 0: thrd_success (explicit signal from monitor_fini or
       * period-tightening); re-check started flag at top of loop. */

      mtx_lock(&ctx->ring_monitor.mutex);
      ret = npt_cnd_wait_rel_ns(&ctx->ring_monitor.cond,
                                &ctx->ring_monitor.mutex,
                                ctx->ring_monitor.report_period_us * 1000ull);
      mtx_unlock(&ctx->ring_monitor.mutex);
   }

   return ret;
}

bool
npt_context_ring_monitor_init(struct npt_context *ctx,
                              uint32_t report_period_us)
{
   assert(report_period_us > 0);

   /* Already started: tighten the period if shorter, kick the thread
    * so it observes the new period. */
   if (ctx->ring_monitor.started) {
      mtx_lock(&ctx->ring_monitor.mutex);
      if (report_period_us < ctx->ring_monitor.report_period_us) {
         ctx->ring_monitor.report_period_us = report_period_us;
         cnd_signal(&ctx->ring_monitor.cond);
      }
      mtx_unlock(&ctx->ring_monitor.mutex);
      return true;
   }

   if (mtx_init(&ctx->ring_monitor.mutex, mtx_plain) != thrd_success)
      goto err_mtx;
   if (cnd_init(&ctx->ring_monitor.cond) != thrd_success)
      goto err_cnd;

   ctx->ring_monitor.report_period_us = report_period_us;
   ctx->ring_monitor.started = true;

   if (thrd_create(&ctx->ring_monitor.thread, npt_context_ring_monitor_thread,
                   ctx) != thrd_success)
      goto err_thrd;

   return true;

err_thrd:
   ctx->ring_monitor.started = false;
   cnd_destroy(&ctx->ring_monitor.cond);
err_cnd:
   mtx_destroy(&ctx->ring_monitor.mutex);
err_mtx:
   return false;
}

static void
npt_context_ring_monitor_fini(struct npt_context *ctx)
{
   if (!ctx->ring_monitor.started)
      return;

   mtx_lock(&ctx->ring_monitor.mutex);
   ctx->ring_monitor.started = false;
   cnd_signal(&ctx->ring_monitor.cond);
   mtx_unlock(&ctx->ring_monitor.mutex);

   thrd_join(ctx->ring_monitor.thread, NULL);

   cnd_destroy(&ctx->ring_monitor.cond);
   mtx_destroy(&ctx->ring_monitor.mutex);
}

bool
npt_context_wait_ring_seqno(struct npt_context *ctx,
                            struct npt_ring *ring,
                            uint32_t ring_seqno)
{
   bool ok = true;

   mtx_lock(&ctx->wait_ring.mutex);
   /* Release-store so the producer's lockless acquire-load in
    * on_ring_seqno_update sees this assignment before any subsequent
    * cmd-publish + on_ring_seqno_update races to wake us. */
   atomic_store_explicit(&ctx->wait_ring.id, ring->id,
                         memory_order_release);
   ctx->wait_ring.seqno = ring_seqno;
   while (!ctx->cs_fatal_error && ok &&
          !npt_seqno_ge(npt_ring_load_head(ring), ring_seqno)) {
      ok = cnd_wait(&ctx->wait_ring.cond, &ctx->wait_ring.mutex) ==
           thrd_success;
   }
   atomic_store_explicit(&ctx->wait_ring.id, (uint64_t)0,
                         memory_order_release);
   mtx_unlock(&ctx->wait_ring.mutex);

   return ok;
}

/* cmd_type groups: 0 = transport (consumer-defined), 1-3 = top-level,
 * 255 = COM.  Transport commands must be intercepted here; the
 * protocol's default dispatcher sets fatal on them. */
bool
npt_context_dispatch_one_command(struct npt_context *ctx,
                                 struct npt_dispatch_context *dispatch,
                                 struct npt_cs_decoder *dec,
                                 struct npt_cs_encoder *enc)
{
   struct npt_command_header peek;
   npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
   if (npt_cs_decoder_get_fatal(dec))
      return false;

   npt_context_decoder_enter(dec);
   const uint32_t group = (peek.cmd_type >> 24) & 0xFFu;

   if (group == 0) {
      npt_cs_decoder_read(dec, sizeof(peek), &peek, sizeof(peek));
      if (!npt_transport_dispatch(ctx, dispatch, dec, enc, &peek)) {
         npt_log("unhandled transport command: cmd_type=0x%08x",
                 peek.cmd_type);
         npt_cs_decoder_set_fatal(dec);
         npt_context_decoder_leave(ctx, dec);
         return false;
      }
      /* A matched transport handler may still set fatal; the common
       * tail check catches that. */
   } else {
      /* Generated dispatcher reads its own header. */
      npt_dispatch_command(dispatch);
      /* Event handles the decode substituted stay pinned for the
       * duration of the call they were passed to. */
      npt_event_unpin_dispatched(ctx);
   }
   /* So do the descriptor heaps the call's CPU descriptor handles were
    * checked in; and a transport command (a COM_RELEASE among them) may
    * have dropped one this decoder still holds. */
   npt_descriptor_command_done(ctx, dispatch->decoder);
   npt_context_decoder_leave(ctx, dec);

   return !npt_cs_decoder_get_fatal(dec);
}

bool
npt_context_submit_cmd(struct npt_context *ctx, const void *buffer, size_t size)
{
   /* A fatal context decodes nothing more, but its submits must still
    * succeed: the render server tears the whole context down on a failed
    * op, and the fences the guest has in flight on it then never retire.
    * Under WDDM a fence that never retires is a hung engine, and dxgkrnl
    * resets the whole adapter -- every guest process loses its device for
    * one process's bad command.  The guest learns of the failure from the
    * ring's FATAL status instead.  That holds for the submit which goes
    * fatal (or meets a ring thread's fatal) as for those after it. */
   if (ctx->cs_fatal_error)
      return true;

   struct npt_cs_decoder *dec = &ctx->decoder;
   npt_cs_decoder_set_buffer_stream(dec, buffer, size);

   npt_context_decoder_enter(dec);
   while (npt_cs_decoder_has_command(dec)) {
      if (!npt_context_dispatch_one_command(ctx, &ctx->dispatch, dec,
                                            &ctx->encoder)) {
         npt_log("context %u: dispatch failed", ctx->ctx_id);
         /* A ring thread waiting for a virtqueue seqno from this path
          * waits for nothing now: wake it to see the fatal flag. */
         npt_context_on_ring_fatal(ctx);
         break;
      }
   }
   npt_context_decoder_leave(ctx, dec);

   npt_cs_decoder_reset(dec);
   return true;
}

/* The most entries a timeline holds: room for sixteen rings full of
 * submissions (NPT_RING_MAX_JOBS), each with a fence behind it. */
#define NPT_TIMELINE_MAX_ENTRIES (16u * 2u * 1024u)

/* A submission (no fence, done once the ring has run it) or a fence
 * marker (born done). */
struct npt_timeline_entry {
   struct list_head head;
   bool has_fence;
   uint64_t fence_id;
   bool done;
};

/* Caller holds timeline_mutex. */
static void
npt_context_timeline_retire_locked(struct npt_context *ctx, uint32_t ring_idx)
{
   struct list_head *list = &ctx->timelines[ring_idx];
   while (!list_is_empty(list)) {
      struct npt_timeline_entry *e =
         list_first_entry(list, struct npt_timeline_entry, head);
      if (!e->done)
         break;
      list_del(&e->head);
      ctx->timeline_entries[ring_idx]--;
      if (e->has_fence)
         ctx->retire_fence(ctx->ctx_id, ring_idx, e->fence_id);
      free(e);
   }
}

struct npt_timeline_entry *
npt_context_timeline_add(struct npt_context *ctx, uint32_t ring_idx)
{
   if (ring_idx == 0 || ring_idx >= NPT_EVENT_RING_BASE)
      return NULL;
   struct npt_timeline_entry *e = calloc(1, sizeof(*e));
   if (!e)
      return NULL;
   mtx_lock(&ctx->timeline_mutex);
   if (ctx->timeline_entries[ring_idx] >= NPT_TIMELINE_MAX_ENTRIES) {
      mtx_unlock(&ctx->timeline_mutex);
      npt_log("timeline %u: more than %u waiting", ring_idx,
              NPT_TIMELINE_MAX_ENTRIES);
      free(e);
      return NULL;
   }
   list_addtail(&e->head, &ctx->timelines[ring_idx]);
   ctx->timeline_entries[ring_idx]++;
   mtx_unlock(&ctx->timeline_mutex);
   return e;
}

void
npt_context_timeline_done(struct npt_context *ctx, uint32_t ring_idx,
                          struct npt_timeline_entry *entry)
{
   mtx_lock(&ctx->timeline_mutex);
   entry->done = true;
   npt_context_timeline_retire_locked(ctx, ring_idx);
   mtx_unlock(&ctx->timeline_mutex);
}

static bool
npt_context_timeline_fence(struct npt_context *ctx, uint32_t ring_idx,
                           uint64_t fence_id)
{
   mtx_lock(&ctx->timeline_mutex);
   struct list_head *list = &ctx->timelines[ring_idx];
   if (list_is_empty(list)) {
      mtx_unlock(&ctx->timeline_mutex);
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   /* Full: the context is fatal, and a fence right behind another merges
    * into it -- the later one completes both -- so the list stops
    * growing.  Its submissions are still given up in order. */
   struct npt_timeline_entry *tail =
      list_last_entry(list, struct npt_timeline_entry, head);
   const bool full =
      ctx->timeline_entries[ring_idx] >= NPT_TIMELINE_MAX_ENTRIES;
   if (full) {
      if (!ctx->cs_fatal_error)
         npt_log("timeline %u: more than %u waiting", ring_idx,
                 NPT_TIMELINE_MAX_ENTRIES);
      if (tail->has_fence) {
         tail->fence_id = fence_id;
         mtx_unlock(&ctx->timeline_mutex);
         npt_context_on_ring_fatal(ctx);
         return true;
      }
   }

   struct npt_timeline_entry *e = calloc(1, sizeof(*e));
   if (!e) {
      mtx_unlock(&ctx->timeline_mutex);
      if (full)
         npt_context_on_ring_fatal(ctx);
      return false;
   }
   e->has_fence = true;
   e->fence_id = fence_id;
   e->done = true;
   list_addtail(&e->head, list);
   ctx->timeline_entries[ring_idx]++;
   mtx_unlock(&ctx->timeline_mutex);
   /* Fatal as a failed command makes it: the rings say FATAL, and what
    * waits for them is let go. */
   if (full)
      npt_context_on_ring_fatal(ctx);
   return true;
}

/* Context teardown: every ring is gone and has given its submissions up;
 * what is left is fences, which are retired. */
static void
npt_context_timeline_drain(struct npt_context *ctx)
{
   mtx_lock(&ctx->timeline_mutex);
   for (uint32_t i = 1; i < NPT_EVENT_RING_BASE; i++) {
      list_for_each_entry_safe(struct npt_timeline_entry, e,
                               &ctx->timelines[i], head) {
         list_del(&e->head);
         if (e->has_fence)
            ctx->retire_fence(ctx->ctx_id, i, e->fence_id);
         /* An entry not done here is a submission whose ring died before
          * giving it up, which the rings do not do.  Leaked rather than
          * freed under a job which may still point at it. */
         if (e->done)
            free(e);
      }
   }
   mtx_unlock(&ctx->timeline_mutex);
}

bool
npt_context_submit_fence(struct npt_context *ctx,
                         uint32_t ring_idx,
                         uint64_t fence_id)
{
   /* ring_idx 0 = CPU timeline, retire immediately. */
   if (ring_idx == 0) {
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   if (ring_idx >= ARRAY_SIZE(ctx->sync_queues)) {
      npt_log("submit_fence: invalid ring_idx %u", ring_idx);
      return false;
   }

   /* Below NPT_EVENT_RING_BASE a fence is a ring submission's, or one
    * with no wait source at all, which is retired once nothing is in
    * front of it.  A fatal context decodes no more submissions, so this
    * fence may be one whose command never ran; the guest reads that from
    * the submission's ring, which is not known undecoded, so every ring
    * says FATAL before the fence can retire. */
   if (ring_idx < NPT_EVENT_RING_BASE) {
      if (ctx->cs_fatal_error)
         npt_context_set_rings_fatal(ctx);
      return npt_context_timeline_fence(ctx, ring_idx, fence_id);
   }

   /* Event rings: the wait source comes from a pending ARM_EVENT_FENCE.
    * Fence and ARM travel on independent channels, so either may arrive
    * first; pop the ARM or park the fence atomically.  Retiring on a
    * miss is not an option -- it completes the guest's fence wait before
    * the GPU work has run. */
   struct npt_event_paired paired;
   int sync_fd = npt_event_pop_arm_or_park_fence(ctx, ring_idx, fence_id,
                                                 &paired);
   if (sync_fd == NPT_EVENT_FENCE_PARKED) {
      /* A fatal context decodes no arm for it.  Looked at after parking:
       * a fatal raised meanwhile drains what it finds parked, so a fence
       * is either drained there or seen here. */
      if (ctx->cs_fatal_error) {
         npt_context_set_rings_fatal(ctx);
         npt_event_drain_parked_ring(ctx, ring_idx);
      }
      return true;
   }
   if (sync_fd < 0) {
      /* Allocation failure: retiring early is still wrong, but wedging
       * the guest is worse.  Loud. */
      npt_log("submit_fence: PARK FAILED (ring=%u id=%" PRIu64 ") -- "
              "retiring EARLY", ring_idx, fence_id);
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return true;
   }

   return npt_context_pair_event_fence(ctx, ring_idx, fence_id, &paired);
}

bool
npt_context_pair_event_fence(struct npt_context *ctx,
                             uint32_t ring_idx, uint64_t fence_id,
                             const struct npt_event_paired *paired)
{
   int sync_fd = paired->fd;
   /* No vkGetDeviceQueue2 equivalent: create the sync queue on
    * first use for a given ring_idx. */
   mtx_lock(&ctx->sync_queues_mutex);
   struct npt_queue *queue = ctx->sync_queues[ring_idx];
   if (!queue) {
      queue = npt_queue_create(ctx, ring_idx);
      if (!queue) {
         mtx_unlock(&ctx->sync_queues_mutex);
         npt_log("pair_event_fence: failed to create sync queue for "
                 "ring_idx %u", ring_idx);
         close(sync_fd);
         npt_event_release_proxy(ctx, paired->release_proxy);
         if (paired->check_fence)
            npt_d3d12_gate_release(paired->check_fence);
         ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
         return true;
      }
      ctx->sync_queues[ring_idx] = queue;
   }
   mtx_unlock(&ctx->sync_queues_mutex);

   if (!npt_queue_sync_submit(queue, ring_idx, fence_id, paired)) {
      /* The submit released the paired wait source, so nothing is left
       * that could ever retire this fence.  Retiring early is wrong;
       * leaving the guest's wait outstanding for good is worse. */
      npt_log("pair_event_fence: sync submit failed (ring=%u id=%" PRIu64
              ") -- retiring EARLY", ring_idx, fence_id);
      ctx->retire_fence(ctx->ctx_id, ring_idx, fence_id);
      return false;
   }

   return true;
}

bool
npt_context_create_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            uint64_t blob_id,
                            uint64_t blob_size,
                            UNUSED uint32_t blob_flags,
                            struct virgl_context_blob *out_blob)
{
   if (blob_id == 0) {
      /* SHM resource (ring buffer or generic shared memory). */
      int fd = -1;
      bool dmabuf_backed = false;
      if (blob_size > NPT_HOSTMEM_DMABUF_MIN_SIZE) {
         fd = npt_hostmem_alloc_dmabuf(blob_size);
         dmabuf_backed = fd >= 0;
      }
      if (dmabuf_backed)
         npt_log("create_resource: res %u (%" PRIu64 " bytes) backed by "
                 "a GPU dmabuf", res_id, blob_size);
      if (fd < 0)
         fd = os_create_anonymous_file(blob_size, "npt-shmem");
      if (fd < 0)
         return false;

      void *data = mmap(NULL, blob_size, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0);
      if (data == MAP_FAILED) {
         close(fd);
         return false;
      }

      struct npt_resource *res = calloc(1, sizeof(*res));
      if (!res) {
         munmap(data, blob_size);
         close(fd);
         return false;
      }

      res->res_id = res_id;
      res->fd_type = VIRGL_RESOURCE_FD_SHM;
      res->size = blob_size;
      res->u.data = data;
      res->dmabuf_backed = dmabuf_backed;

#ifdef __linux__
      /* Seal against shrink so the memfd can back a udmabuf for a D3D12
       * heap import.  Failure is not fatal: UDMABUF_CREATE then fails
       * cleanly and the guest degrades to the sync-map path. */
      if (!dmabuf_backed && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) < 0)
         npt_log("create_resource: F_ADD_SEALS(F_SEAL_SHRINK) on res %u "
                 "failed (errno %d); heap imports will fall back",
                 res_id, errno);
#endif

      /* Ownership of the original fd leaves via out_blob, so keep a dup
       * for a later heap import to wrap. */
      res->u.fd = dup(fd);
      if (res->u.fd < 0)
         npt_log("create_resource: dup(fd) for res %u failed (errno %d); "
                 "heap imports will fall back", res_id, errno);

      mtx_lock(&ctx->resource_mutex);
      if (_mesa_hash_table_search(ctx->resource_table, &res->res_id)) {
         mtx_unlock(&ctx->resource_mutex);
         npt_log("create_resource: duplicate res_id %u", res_id);
         munmap(data, blob_size);
         if (res->u.fd >= 0)
            close(res->u.fd);
         close(fd);
         free(res);
         return false;
      }
      _mesa_hash_table_insert(ctx->resource_table, &res->res_id, res);
      mtx_unlock(&ctx->resource_mutex);

      /* CACHED, not WC: the host maps these pages write-back, so a WC
       * guest mapping of the same physical pages would alias two
       * incoherent cacheability attributes.  Persistently-mapped heaps
       * also hand these pages straight to the app, where write-back is
       * mandatory for read performance. */
      *out_blob = (struct virgl_context_blob){
         .type = dmabuf_backed ? VIRGL_RESOURCE_FD_DMABUF : VIRGL_RESOURCE_FD_SHM,
         .u.fd = fd,
         .map_info = VIRGL_RENDERER_MAP_CACHE_CACHED,
      };

      return true;
   } else {
      /* Server-created blob (a shared texture's dmabuf export) staged
       * earlier by EXPORT_BLOB. */
      mtx_lock(&ctx->pending_blob_mutex);
      struct hash_entry *entry =
         _mesa_hash_table_search(ctx->pending_blob_table, &blob_id);
      struct npt_pending_blob *pb = entry ? entry->data : NULL;
      if (pb)
         _mesa_hash_table_remove(ctx->pending_blob_table, entry);
      mtx_unlock(&ctx->pending_blob_mutex);

      if (!pb)
         return false;

      /* Record the binding in the resource table too, so a same-
       * context SHARED_OPEN_RES on this res_id resolves without an
       * attach round-trip (attach is deduped for the creating
       * context).  The table owns its own dup. */
      if (pb->fd_type == NPT_SHARED_FD_TYPE) {
         int table_fd = dup(pb->fd);
         if (table_fd >= 0 &&
             !npt_context_import_resource(ctx, res_id, pb->fd_type,
                                          table_fd, pb->size))
            close(table_fd);
      }

      *out_blob = (struct virgl_context_blob){
         .type = pb->fd_type,
         .u.fd = pb->fd,
         .map_info = 0,
         .export_format = pb->virgl_format,
      };
      free(pb);

      return true;
   }
}

bool
npt_context_register_pending_blob(struct npt_context *ctx,
                                  uint64_t blob_id,
                                  enum virgl_resource_fd_type fd_type,
                                  int fd,
                                  uint64_t size,
                                  uint32_t virgl_format)
{
   struct npt_pending_blob *pb = calloc(1, sizeof(*pb));
   if (!pb)
      return false;

   pb->blob_id = blob_id;
   pb->fd_type = fd_type;
   pb->fd = fd;
   pb->size = size;
   pb->virgl_format = virgl_format;

   mtx_lock(&ctx->pending_blob_mutex);
   _mesa_hash_table_insert(ctx->pending_blob_table, &pb->blob_id, pb);
   mtx_unlock(&ctx->pending_blob_mutex);

   return true;
}

bool
npt_context_import_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            enum virgl_resource_fd_type fd_type,
                            int fd,
                            uint64_t size)
{
   struct npt_resource *res = calloc(1, sizeof(*res));
   if (!res)
      return false;

   res->res_id = res_id;
   res->fd_type = fd_type;
   res->size = size;

   /* Defer fd ownership until the hash-table insert succeeds: on
    * duplicate-id rejection the caller still owns the original fd. */
   switch (fd_type) {
   case VIRGL_RESOURCE_FD_SHM:
      res->u.data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (res->u.data == MAP_FAILED) {
         free(res);
         return false;
      }
      break;
   case VIRGL_RESOURCE_FD_DMABUF:
   case VIRGL_RESOURCE_FD_OPAQUE:
      break;
   default:
      free(res);
      return false;
   }

   mtx_lock(&ctx->resource_mutex);
   if (_mesa_hash_table_search(ctx->resource_table, &res->res_id)) {
      mtx_unlock(&ctx->resource_mutex);
      npt_log("import_resource: duplicate res_id %u", res_id);
      if (fd_type == VIRGL_RESOURCE_FD_SHM && res->u.data && res->u.data != MAP_FAILED)
         munmap(res->u.data, size);
      free(res);
      return false;
   }

   /* Take fd ownership.  For shm the mapping serves the data windows,
    * but the fd is kept as well: on hosts where shared textures ride
    * shm, SHARED_OPEN_RES re-exports it to the D3D library. */
   res->u.fd = fd;
   _mesa_hash_table_insert(ctx->resource_table, &res->res_id, res);
   mtx_unlock(&ctx->resource_mutex);

   return true;
}

void
npt_context_destroy_resource(struct npt_context *ctx, uint32_t res_id)
{
   /* Detach the hash entry first; the local `res` pointer survives as
    * the stream-identity cookie for the ring scan below. */
   mtx_lock(&ctx->resource_mutex);
   struct hash_entry *entry =
      _mesa_hash_table_search(ctx->resource_table, &res_id);
   struct npt_resource *res = entry ? entry->data : NULL;
   if (entry)
      _mesa_hash_table_remove(ctx->resource_table, entry);
   mtx_unlock(&ctx->resource_mutex);

   if (!res)
      return;

   /* Mark fatal if the resource is the active stream of the encoder
    * or any ring. */
   if (!npt_cs_encoder_check_stream(&ctx->encoder, res)) {
      npt_log("destroy_resource: res %u is the context's reply stream, "
              "mid-reply; the context is fatal", res_id);
      ctx->cs_fatal_error = true;
   }

   /* Detach doomed rings under ring_mutex, then stop+destroy after
    * dropping it: npt_ring_stop joins the ring thread, which can
    * re-enter via on_ring_seqno_update — holding ring_mutex across
    * the join would deadlock. */
   struct list_head doomed;
   list_inithead(&doomed);

   /* Not the job encoder's stream: a running submission's reply window is
    * pinned by the job (job->reply_res) until npt_ring_job_finish, so its
    * calls go on answering into it after this, the window then a zombie
    * which the last unpin frees.  Clearing it here would make the job's
    * next reply find no window and the context fatal, for a guest process
    * which only died while its call ran. */
   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry_safe (struct npt_ring, ring, &ctx->rings, head) {
      if (ring->resource == res) {
         /* The ring's own memory going first is how a context ends when
          * its guest process exits without destroying its device: the
          * kernel frees the process's allocations, then the context.  Not
          * a fault, so not reported as one; but the context still takes no
          * more commands, as Venus's does: its peer waits and lookups of
          * this ring end on that, and only the destroys of the rest of the
          * process's resources and of the context follow. */
         npt_log("destroy_resource: res %u is ring %" PRIu64 "'s memory, "
                 "freed before the ring was destroyed (a guest process "
                 "exiting); the ring stops and the context takes no more "
                 "commands", res_id, ring->id);
      } else if (!npt_cs_decoder_check_stream(&ring->decoder, res) ||
                 !npt_cs_encoder_check_stream(&ring->encoder, res)) {
         npt_log("destroy_resource: res %u is a stream ring %" PRIu64
                 " is using; the ring goes and the context is fatal",
                 res_id, ring->id);
      } else {
         continue;
      }
      ctx->cs_fatal_error = true;
      list_del(&ring->head);
      list_addtail(&ring->head, &doomed);
   }
   mtx_unlock(&ctx->ring_mutex);

   /* Retired as DESTROY_RING retires a ring: another ring's thread may
    * be waiting on this one (WAIT_PEER), and wakes from the stop still
    * holding it. */
   list_for_each_entry_safe (struct npt_ring, ring, &doomed, head) {
      npt_ring_stop(ring);
      npt_ring_retire(ctx, ring);
   }
   /* Fatal as a failed command makes it: the other rings say FATAL, and
    * what waits for a ring (a fence parked for its arm) is let go. */
   if (ctx->cs_fatal_error)
      npt_context_on_ring_fatal(ctx);

   /* A D3D12 heap import, or a MAP/UNMAP copy on a ring thread, still
    * uses this mapping, so munmapping it now is a use-after-free.  Park
    * the detached entry as a zombie for the last unpin to free. */
   mtx_lock(&ctx->resource_mutex);
   const uint32_t pins = res->pin_count;
   if (pins > 0)
      res->zombie = true;
   mtx_unlock(&ctx->resource_mutex);

   if (pins > 0) {
      npt_log("destroy_resource: res %u still pinned %u time(s); "
              "DEFERRING munmap until the last unpin (zombie)",
              res_id, pins);
      return;
   }

   npt_resource_free(res);
}
