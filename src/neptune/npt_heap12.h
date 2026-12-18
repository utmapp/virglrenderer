/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 persistently-mapped heap support.
 */

#ifndef NPT_HEAP12_H
#define NPT_HEAP12_H

#include "npt_common.h"

struct npt_context;
struct npt_cs_decoder;
struct npt_cs_encoder;
struct npt_command_header;

/* Handler for NPT_TRANSPORT_RESOURCE_CREATE_HEAP_FROM_SHMEM. */
void
npt_dispatch_create_heap_from_shmem(struct npt_context *ctx,
                                    struct npt_cs_decoder *dec,
                                    struct npt_cs_encoder *enc,
                                    const struct npt_command_header *header);

/* COM_RELEASE hook, in two steps.  The import guest_id names, if it is a
 * shmem-imported heap, leaves the import table at once (the guest may
 * reuse the id), NULL for any other id; npt_heap12_drop_released then
 * drops the backing resource's pin and completes a deferred zombie
 * munmap, AFTER the host library released the heap object. */
void *
npt_heap12_take_released(struct npt_context *ctx, uint64_t guest_id);
void
npt_heap12_drop_released(struct npt_context *ctx, void *import);

/* Context teardown: free zombie resources kept alive only by the
 * import table.  Call BEFORE resource_table destruction. */
void
npt_heap12_context_fini(struct npt_context *ctx);

#endif /* NPT_HEAP12_H */
