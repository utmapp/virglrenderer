/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A D3D12 CPU descriptor handle is an address in the render worker. The guest
 * computes handles relative to a heap base. Validate each range against a
 * live heap of the requested type and retain that heap until dispatch
 * returns. A generation counter invalidates cached ranges on removal.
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
   /* Disjoint live ranges sorted by start address under the mutex. */
   struct npt_descriptor_heap *heaps;
   uint32_t count;
   uint32_t cap;
   /* Index heaps by COM identity for removal under the same mutex. */
   struct hash_table *by_identity;
   /* Increment on removal. A decoder may reuse cached entries only while this
    * generation matches. */
   _Atomic uint64_t gen;
   /* One log suppression bit per heap type, with bit 4 for unknown types. */
   atomic_uint refusals_logged;
};

bool
npt_descriptor_heaps_init(struct npt_descriptor_heaps *heaps);

void
npt_descriptor_heaps_fini(struct npt_descriptor_heaps *heaps);

/* Register the CPU address range for a newly created ID3D12DescriptorHeap.
 * Skip heaps with a missing base, invalid increment or unknown type. Their
 * handles cannot pass validation. */
void
npt_descriptor_heap_created(struct npt_context *ctx, void *device,
                            void *heap);

/* Remove this heap when the context drops its final registration. */
void
npt_descriptor_heap_forget(struct npt_context *ctx, void *identity);

/* Release heap references evicted during the completed command. */
void
npt_descriptor_command_done(struct npt_context *ctx,
                            struct npt_cs_decoder *dec);

/* The decoder goes: release every heap reference it holds. */
void
npt_descriptor_decoder_fini(struct npt_cs_decoder *dec);

#endif /* NPT_DESCRIPTOR_H */
