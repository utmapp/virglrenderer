/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 descriptor heap address ranges; see npt_descriptor.h.
 */

#include "npt_descriptor.h"

#include <stdio.h>

#include "npt_com.h"
#include "npt_context.h"

#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_host_dispatch_types.h"

bool
npt_descriptor_heaps_init(struct npt_descriptor_heaps *heaps)
{
   memset(heaps, 0, sizeof(*heaps));
   atomic_init(&heaps->gen, 1);
   atomic_init(&heaps->refusals_logged, 0);
   if (mtx_init(&heaps->mutex, mtx_plain) != thrd_success)
      return false;
   heaps->by_identity = _mesa_pointer_hash_table_create(NULL);
   if (!heaps->by_identity) {
      mtx_destroy(&heaps->mutex);
      return false;
   }
   return true;
}

void
npt_descriptor_heaps_fini(struct npt_descriptor_heaps *heaps)
{
   _mesa_hash_table_destroy(heaps->by_identity, NULL);
   free(heaps->heaps);
   mtx_destroy(&heaps->mutex);
}

/* Caller holds the mutex.  The index of the first heap starting past
 * `ptr`: the heap `ptr` can lie in, if any, is the one before it. */
static uint32_t
npt_descriptor_heaps_upper_locked(const struct npt_descriptor_heaps *heaps,
                                  uint64_t ptr)
{
   uint32_t lo = 0, hi = heaps->count;
   while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      if (heaps->heaps[mid].start <= ptr)
         lo = mid + 1;
      else
         hi = mid;
   }
   return lo;
}

void
npt_descriptor_heap_created(struct npt_context *ctx, void *device, void *obj)
{
   void *heap = NULL;
   if (NPT_FAILED(npt_com_query_interface(obj, &NPT_IID_ID3D12DescriptorHeap,
                                          &heap)) ||
       !heap)
      return;

   D3D12_DESCRIPTOR_HEAP_DESC desc;
   memset(&desc, 0, sizeof(desc));
   NPT_COM_VTBL_FUNC(PFN_ID3D12DescriptorHeap_GetDesc, npt_com_vtable(heap),
                     NPT_VTBL_ID3D12DescriptorHeap_GetDesc)(heap, &desc);
   D3D12_CPU_DESCRIPTOR_HANDLE start = { 0 };
   NPT_COM_VTBL_FUNC(PFN_ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart,
                     npt_com_vtable(heap),
                     NPT_VTBL_ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart)(
      heap, &start);
   void *identity = npt_context_object_identity(heap);
   npt_com_release(heap);

   const uint32_t type = (uint32_t)desc.Type;
   const uint32_t increment =
      type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES
         ? NPT_COM_VTBL_FUNC(PFN_ID3D12Device_GetDescriptorHandleIncrementSize,
                             npt_com_vtable(device),
                             NPT_VTBL_ID3D12Device_GetDescriptorHandleIncrementSize)(
              device, desc.Type)
         : 0;
   const uint64_t size = (uint64_t)desc.NumDescriptors * increment;
   if (!start.ptr || !size || (uint64_t)start.ptr + size < (uint64_t)start.ptr) {
      npt_log("descriptor heap %p (type %u, %u descriptors, increment %u) "
              "has no CPU address range; handles into it are refused",
              heap, type, desc.NumDescriptors, increment);
      return;
   }

   struct npt_descriptor_heaps *heaps = &ctx->descriptor_heaps;
   const struct npt_descriptor_heap entry = {
      .start = (uint64_t)start.ptr,
      .size = size,
      .increment = increment,
      .type = type,
      .identity = identity,
   };

   mtx_lock(&heaps->mutex);
   const uint32_t at = npt_descriptor_heaps_upper_locked(heaps, entry.start);
   /* Live heaps are distinct allocations.  An overlap means the back end
    * hands out ranges this table cannot tell apart; keep the heap out of
    * it rather than let a handle pass for one of another type. */
   const bool overlaps =
      (at > 0 && heaps->heaps[at - 1].start + heaps->heaps[at - 1].size >
                    entry.start) ||
      (at < heaps->count && entry.start + entry.size > heaps->heaps[at].start);
   const char *why = NULL;
   if (_mesa_hash_table_search(heaps->by_identity, identity)) {
      /* The object is recorded already: one the back end handed out again,
       * or a record its release never dropped. */
      why = "is recorded already";
   } else if (overlaps) {
      why = "overlaps a live one";
   } else if (heaps->count == heaps->cap) {
      const uint32_t cap = heaps->cap ? heaps->cap * 2 : 16;
      struct npt_descriptor_heap *grown =
         realloc(heaps->heaps, cap * sizeof(*grown));
      if (grown) {
         heaps->heaps = grown;
         heaps->cap = cap;
      } else {
         why = "could not be recorded (out of memory)";
      }
   }
   if (!why && !_mesa_hash_table_insert(heaps->by_identity, identity, NULL))
      why = "could not be recorded (out of memory)";
   if (why) {
      mtx_unlock(&heaps->mutex);
      npt_log("descriptor heap %p (type %u, %u descriptors) %s; handles into "
              "it are refused", heap, type, desc.NumDescriptors, why);
      return;
   }
   memmove(&heaps->heaps[at + 1], &heaps->heaps[at],
           (heaps->count - at) * sizeof(heaps->heaps[0]));
   heaps->heaps[at] = entry;
   heaps->count++;
   mtx_unlock(&heaps->mutex);
}

void
npt_descriptor_heap_forget(struct npt_context *ctx, void *identity)
{
   struct npt_descriptor_heaps *heaps = &ctx->descriptor_heaps;
   if (!identity)
      return;
   mtx_lock(&heaps->mutex);
   struct hash_entry *he = heaps->count
      ? _mesa_hash_table_search(heaps->by_identity, identity)
      : NULL;
   if (!he) {
      mtx_unlock(&heaps->mutex);
      return;
   }
   _mesa_hash_table_remove(heaps->by_identity, he);
   for (uint32_t i = 0; i < heaps->count; i++) {
      if (heaps->heaps[i].identity != identity)
         continue;
      memmove(&heaps->heaps[i], &heaps->heaps[i + 1],
              (heaps->count - i - 1) * sizeof(heaps->heaps[0]));
      heaps->count--;
      break;
   }
   /* Before the object goes: every decoder's cached copy of this heap
    * reads stale from here on.  A decoder holding one keeps the heap
    * alive until the command it is in returns. */
   atomic_fetch_add_explicit(&heaps->gen, 1, memory_order_release);
   mtx_unlock(&heaps->mutex);
}

/* A reference the cache let go of, released once the current command
 * returns.  False when there is no room to note it. */
static bool
npt_descriptor_defer_unpin(struct npt_cs_decoder *dec, void *heap)
{
   if (dec->desc_heap_unpin_count == dec->desc_heap_unpin_cap) {
      const uint32_t cap =
         dec->desc_heap_unpin_cap ? dec->desc_heap_unpin_cap * 2 : 8;
      void **grown = realloc(dec->desc_heap_unpins, cap * sizeof(*grown));
      if (!grown)
         return false;
      dec->desc_heap_unpins = grown;
      dec->desc_heap_unpin_cap = cap;
   }
   dec->desc_heap_unpins[dec->desc_heap_unpin_count++] = heap;
   return true;
}

void
npt_descriptor_command_done(struct npt_context *ctx,
                            struct npt_cs_decoder *dec)
{
   for (uint32_t i = 0; i < dec->desc_heap_unpin_count; i++)
      npt_com_release(dec->desc_heap_unpins[i]);
   dec->desc_heap_unpin_count = 0;

   /* A cached heap the context has dropped since is let go of too, so a
    * released heap outlives no decoder's next command.  (A decoder with
    * no command left holds it until it goes.) */
   uint64_t gen = 0;
   for (uint32_t i = 0; i < NPT_CS_DESC_HEAP_CACHE_SIZE; i++) {
      struct npt_cs_desc_heap_entry *e = &dec->desc_heap_cache[i];
      if (!e->heap)
         continue;
      if (!gen)
         gen = atomic_load_explicit(&ctx->descriptor_heaps.gen,
                                    memory_order_acquire);
      if (e->gen == gen)
         continue;
      npt_com_release(e->heap);
      memset(e, 0, sizeof(*e));
   }
}

void
npt_descriptor_decoder_fini(struct npt_cs_decoder *dec)
{
   for (uint32_t i = 0; i < dec->desc_heap_unpin_count; i++)
      npt_com_release(dec->desc_heap_unpins[i]);
   free(dec->desc_heap_unpins);
   dec->desc_heap_unpins = NULL;
   dec->desc_heap_unpin_count = dec->desc_heap_unpin_cap = 0;
   for (uint32_t i = 0; i < NPT_CS_DESC_HEAP_CACHE_SIZE; i++) {
      struct npt_cs_desc_heap_entry *e = &dec->desc_heap_cache[i];
      if (e->heap)
         npt_com_release(e->heap);
      memset(e, 0, sizeof(*e));
   }
}

static inline bool
npt_descriptor_range_fits(uint64_t start, uint64_t size, uint32_t increment,
                          uint64_t ptr, uint64_t count)
{
   const uint64_t offset = ptr - start;
   if (offset % increment)
      return false;
   /* offset < size, so the heap has at least one descriptor left. */
   return count <= (size - offset) / increment;
}

bool
npt_cs_cpu_descriptors_valid(struct npt_dispatch_context *dispatch,
                             uint64_t ptr, uint32_t heap_type, uint64_t count)
{
   if (!count)
      return true;

   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   struct npt_cs_decoder *dec = dispatch->decoder;
   struct npt_descriptor_heaps *heaps = &ctx->descriptor_heaps;

   /* Pairs with the release bump in npt_descriptor_heap_forget: a hit can
    * never be a heap dropped before this load.  One dropped after it is
    * still alive, held by the entry until this command returns. */
   const uint64_t gen =
      atomic_load_explicit(&heaps->gen, memory_order_acquire);
   for (uint32_t i = 0; i < NPT_CS_DESC_HEAP_CACHE_SIZE; i++) {
      const struct npt_cs_desc_heap_entry *e = &dec->desc_heap_cache[i];
      if (e->gen == gen && e->type == heap_type && ptr - e->start < e->size) {
         if (likely(npt_descriptor_range_fits(e->start, e->size, e->increment,
                                              ptr, count)))
            return true;
         goto refused;
      }
   }

   mtx_lock(&heaps->mutex);
   const uint32_t at = npt_descriptor_heaps_upper_locked(heaps, ptr);
   const struct npt_descriptor_heap *h = at ? &heaps->heaps[at - 1] : NULL;
   if (!h || ptr - h->start >= h->size || h->type != heap_type) {
      mtx_unlock(&heaps->mutex);
      goto refused;
   }
   /* The slot's reference may be to a heap a check earlier in this
    * command passed on, so it goes only when the command returns. */
   struct npt_cs_desc_heap_entry *e =
      &dec->desc_heap_cache[dec->desc_heap_cache_next %
                            NPT_CS_DESC_HEAP_CACHE_SIZE];
   if (e->heap && !npt_descriptor_defer_unpin(dec, e->heap)) {
      mtx_unlock(&heaps->mutex);
      npt_log("descriptor heap cache: out of memory; refusing a handle");
      goto refused;
   }
   dec->desc_heap_cache_next++;
   /* Taken while the heap is in the table, so before the release that may
    * free it: another ring can drop the heap's last registration at any
    * point after this check, and the back end must still find the heap's
    * memory when this command's call writes or reads through the handle.
    * Stamped with the generation read before the search: a heap dropped
    * since bumped past it, and the entry reads stale. */
   npt_com_add_ref(h->identity);
   e->heap = h->identity;
   e->start = h->start;
   e->size = h->size;
   e->increment = h->increment;
   e->type = h->type;
   e->gen = gen;
   mtx_unlock(&heaps->mutex);
   if (npt_descriptor_range_fits(e->start, e->size, e->increment, ptr, count))
      return true;

refused:
   dec->desc_refused.ptr = ptr;
   dec->desc_refused.count = count;
   dec->desc_refused.type = heap_type;
   return false;
}

void
npt_cs_cpu_descriptor_refused(struct npt_dispatch_context *dispatch,
                              const char *call, bool owes_reply)
{
   struct npt_context *ctx = npt_context_from_dispatch(dispatch);
   struct npt_cs_decoder *dec = dispatch->decoder;
   char what[160];
   /* No handle recorded: the call was refused for an absent array of
    * handles it needs, or for copy ranges of unequal totals. */
   if (dec->desc_refused.count)
      snprintf(what, sizeof(what),
               "%" PRIu64 " descriptor(s) from CPU handle 0x%016" PRIx64
               " are not in one live descriptor heap of type %u",
               dec->desc_refused.count, dec->desc_refused.ptr,
               dec->desc_refused.type);
   else
      snprintf(what, sizeof(what),
               "its CPU descriptor handles are absent or its copy ranges "
               "differ in size");
   /* Logged once per heap type, and once for everything else. */
   const uint32_t type = dec->desc_refused.count &&
                               dec->desc_refused.type <
                                  D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES
                            ? dec->desc_refused.type
                            : (uint32_t)D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
   memset(&dec->desc_refused, 0, sizeof(dec->desc_refused));

   if (owes_reply) {
      npt_log("%s: %s, and the call owes a reply", call, what);
      return;
   }
   const unsigned bit = 1u << type;
   if (atomic_fetch_or_explicit(&ctx->descriptor_heaps.refusals_logged, bit,
                                memory_order_relaxed) &
       bit)
      return;
   npt_log("dropping %s: %s; further such drops are not logged", call, what);
}
