/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 descriptor heap address ranges.
 *
 * A D3D12 CPU descriptor handle is an address in this process: the guest
 * learns a heap's from GetCPUDescriptorHandleForHeapStart, steps it by
 * GetDescriptorHandleIncrementSize, and hands it back in Create*View,
 * CopyDescriptors, Clear*View, OMSetRenderTargets and BeginRenderPass,
 * where the back end writes or reads descriptors through it.  The context
 * keeps the range of every descriptor heap it creates, and the generated
 * decoders refuse a call whose handle (with every descriptor the call
 * reaches from it) lies outside the live heaps of its type
 * (npt_cs_cpu_descriptors_valid in npt_cs.h).
 *
 * The ranges sit in an array sorted by start, under a mutex taken only to
 * add or drop a heap and on a decoder's cache miss.  Each decoder keeps
 * the few heaps it hit last (npt_cs_desc_heap_entry), valid while the
 * context's generation has not moved; dropping a heap moves it, adding
 * one does not.  A check that hits touches no lock and no line another
 * thread writes, except the generation, written once per heap release.
 *
 * A check passes some time before the call it guards reaches the back
 * end, and another ring can release the heap's last registration in
 * between.  So each cached heap holds a reference, taken under the mutex
 * while the heap is still in the table: a heap a check passed on lives at
 * least until the command it is in returns.  The decoder lets go of the
 * references it no longer needs -- evicted ones, and cached heaps the
 * context has dropped -- when a command returns
 * (npt_descriptor_command_done), and of all of them when it goes.
 */

#ifndef NPT_DESCRIPTOR_H
#define NPT_DESCRIPTOR_H

#include "npt_common.h"

struct npt_context;
struct npt_cs_decoder;

struct npt_descriptor_heap {
   uint64_t start;      /* GetCPUDescriptorHandleForHeapStart */
   uint64_t size;       /* NumDescriptors * increment, in bytes */
   uint32_t increment;  /* GetDescriptorHandleIncrementSize(type) */
   uint32_t type;       /* D3D12_DESCRIPTOR_HEAP_TYPE */
   void *identity;      /* the heap object's IUnknown */
};

struct npt_descriptor_heaps {
   mtx_t mutex;
   /* Live heaps, sorted by start; they never overlap.  Under mutex. */
   struct npt_descriptor_heap *heaps;
   uint32_t count;
   uint32_t cap;
   /* Live heaps by identity, to drop one with its object.  Under mutex. */
   struct hash_table *by_identity;
   /* Bumped (release) when a heap leaves; a decoder's cached heap is
    * valid only while it still equals the value it was cached under
    * (acquire).  Starts at 1, so a zeroed cache entry never matches. */
   _Atomic uint64_t gen;
   /* Heap types (bit 1 << type, bit 4 for any other) whose dropped calls
    * have been logged. */
   atomic_uint refusals_logged;
};

bool
npt_descriptor_heaps_init(struct npt_descriptor_heaps *heaps);

void
npt_descriptor_heaps_fini(struct npt_descriptor_heaps *heaps);

/* The back end created `heap` (any interface of it) on `device` (an
 * ID3D12Device): record its address range.  A heap whose range the back
 * end does not describe -- no CPU handle, no increment, a type it does
 * not know -- is not recorded, and handles into it are refused. */
void
npt_descriptor_heap_created(struct npt_context *ctx, void *device,
                            void *heap);

/* The context dropped its last registration of the object `identity`:
 * forget the heap it is, if it is one.  Called before the context
 * releases the object, under object_mutex, for every object registered
 * as a type a descriptor heap can be registered as. */
void
npt_descriptor_heap_forget(struct npt_context *ctx, void *identity);

/* The command `dec` was decoding returned: release the heap references
 * its checks no longer need (see above).  On the decoder's thread. */
void
npt_descriptor_command_done(struct npt_context *ctx,
                            struct npt_cs_decoder *dec);

/* The decoder goes: release every heap reference it holds. */
void
npt_descriptor_decoder_fini(struct npt_cs_decoder *dec);

#endif /* NPT_DESCRIPTOR_H */
