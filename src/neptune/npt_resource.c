/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 resource manipulation for the RESOURCE_{UPDATE, MAP, UNMAP}
 * transport commands.  Resolves host resources via the object table,
 * walks the COM vtable for D3D11 Map/Unmap/Update, and (for MAP)
 * stashes sync-map state per (resource, subresource) so the matching
 * UNMAP can write back.
 */

#include "npt_resource.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "npt_com.h"
#include "npt_context.h"
#include "npt_hostmem.h"
#include "npt_library.h"
#include "neptune-protocol/npt_protocol_transport.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d12resource.h"

void
npt_resource_update(struct npt_context *ctx, uint64_t context_id,
                    uint64_t resource_id, uint32_t subresource,
                    uint32_t row_pitch, uint32_t depth_pitch,
                    UNUSED uint32_t byte_size,
                    bool has_box,
                    uint32_t box_left, uint32_t box_top, uint32_t box_front,
                    uint32_t box_right, uint32_t box_bottom, uint32_t box_back,
                    const void *payload)
{
   /* A D3D12 resource is not an ID3D11DeviceChild: slot 3 of its vtable is
    * GetPrivateData, so the D3D11 path below would call the wrong method
    * entirely and the update would be lost with no error anywhere. Route it
    * through the D3D12 API, which takes the same (subresource, box, pitches)
    * shape. WriteToSubresource requires the resource to be mapped, and the
    * guest's no-pointer Map is local bookkeeping that never reaches the host,
    * so the bracket has to be applied here.  Each path takes the object
    * only as a resource of its own API (npt_context_lookup_object_as_any,
    * one lookup for both): the slots called are that interface's, and any
    * other object -- one known only as IUnknown included -- has other
    * methods there. */
   static const npt_object_type resource_types[] = {
      NPT_OBJECT_TYPE_ID3D12RESOURCE,
      NPT_OBJECT_TYPE_ID3D11RESOURCE,
   };
   unsigned which = 0;
   void *found = npt_context_lookup_object_as_any(
      ctx, resource_id, resource_types, ARRAY_SIZE(resource_types), &which);
   void *resource12 = found && which == 0 ? found : NULL;
   if (resource12) {
      void *resource = resource12;
      PFN_ID3D12Resource_WriteToSubresource wts12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_WriteToSubresource,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_WriteToSubresource);
      if (!wts12) {
         npt_log("resource_update: no D3D12 WriteToSubresource");
         return;
      }
      D3D12_BOX box12;
      const D3D12_BOX *box12_arg = NULL;
      if (has_box) {
         box12.left   = box_left;
         box12.top    = box_top;
         box12.front  = box_front;
         box12.right  = box_right;
         box12.bottom = box_bottom;
         box12.back   = box_back;
         box12_arg = &box12;
      }
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap, npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      const bool mapped = map12 && !NPT_FAILED(map12(resource, subresource,
                                                     NULL, NULL));
      HRESULT hr = wts12(resource, subresource, box12_arg, payload,
                         row_pitch, depth_pitch);
      if (mapped && unmap12)
         unmap12(resource, subresource, NULL);
      if (NPT_FAILED(hr))
         npt_log("resource_update: D3D12 WriteToSubresource sub %u failed "
                 "0x%08x (mapped=%d pitch=%u/%u)", subresource,
                 (unsigned)hr, (int)mapped, row_pitch, depth_pitch);
      return;
   }

   /* Recover the device and immediate context from the resource.
    * Both calls add refs that we release after UpdateSubresource. */
   void *resource = found;
   if (!resource) {
      npt_log("resource_update: 0x%" PRIx64 " is no D3D11 or D3D12 resource",
              resource_id);
      return;
   }

   D3D11_BOX box;
   const D3D11_BOX *box_arg = NULL;
   if (has_box) {
      box.left   = box_left;
      box.top    = box_top;
      box.front  = box_front;
      box.right  = box_right;
      box.bottom = box_bottom;
      box.back   = box_back;
      box_arg = &box;
   }

   if (context_id) {
      void *deferred = npt_context_lookup_object_as(
         ctx, context_id, NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      if (!deferred) {
         npt_log("resource_update: no context 0x%" PRIx64, context_id);
         return;
      }
      PFN_ID3D11DeviceContext_UpdateSubresource update =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_UpdateSubresource,
                           npt_com_vtable(deferred),
                           NPT_VTBL_ID3D11DeviceContext_UpdateSubresource);
      update(deferred, resource, subresource, box_arg, payload, row_pitch,
             depth_pitch);
      return;
   }

   ID3D11Device *device = NULL;
   PFN_ID3D11DeviceChild_GetDevice get_dev =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceChild_GetDevice,
                        npt_com_vtable(resource),
                        NPT_VTBL_ID3D11DeviceChild_GetDevice);
   get_dev(resource, &device);
   if (!device) {
      npt_log("resource_update: GetDevice returned NULL");
      return;
   }

   ID3D11DeviceContext *imm_ctx = NULL;
   PFN_ID3D11Device_GetImmediateContext get_ctx =
      NPT_COM_VTBL_FUNC(PFN_ID3D11Device_GetImmediateContext,
                        npt_com_vtable(device),
                        NPT_VTBL_ID3D11Device_GetImmediateContext);
   get_ctx(device, &imm_ctx);
   if (!imm_ctx) {
      npt_log("resource_update: GetImmediateContext returned NULL");
      npt_com_release(device);
      return;
   }

   PFN_ID3D11DeviceContext_UpdateSubresource update =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_UpdateSubresource,
                        npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_UpdateSubresource);
   update(imm_ctx, resource, subresource, box_arg, payload,
          row_pitch, depth_pitch);

   npt_com_release(imm_ctx);
   npt_com_release(device);
}

/* MAP and UNMAP name their API family with context_id: zero means a
 * D3D12 resource the guest maps directly, non-zero the ID3D11DeviceContext
 * to map it through.  Each family keeps an unrelated method at the slots
 * the other's path calls (ID3D12Resource::Map is slot 8, SetEvictionPriority
 * on an ID3D11Resource), so the resource is taken only as one of the family
 * the field names (npt_context_lookup_object_as): an object of the other
 * family, or one known only as IUnknown, would have the wrong method
 * called and report nothing.  NULL, logged, when it is not one. */
static void *
npt_resource_lookup_family(struct npt_context *ctx, uint64_t resource_id,
                           uint64_t context_id, const char *what)
{
   const npt_object_type want = context_id ? NPT_OBJECT_TYPE_ID3D11RESOURCE
                                           : NPT_OBJECT_TYPE_ID3D12RESOURCE;
   void *resource = npt_context_lookup_object_as(ctx, resource_id, want);
   if (!resource)
      npt_log("%s: resource 0x%" PRIx64 " is not a D3D%s resource "
              "(context_id 0x%" PRIx64 ")", what, resource_id,
              context_id ? "11" : "12", context_id);
   return resource;
}

/* Returns 0 on invalid flags (causes D3D11 Map to fail). */
static D3D11_MAP
npt_access_flags_to_d3d11_map(uint32_t access_flags)
{
   const bool read = access_flags & NPT_MAP_ACCESS_READ;
   const bool write = access_flags & NPT_MAP_ACCESS_WRITE;

   if (read && write)
      return D3D11_MAP_READ_WRITE;
   if (read)
      return D3D11_MAP_READ;
   if (access_flags & NPT_MAP_ACCESS_DISCARD)
      return D3D11_MAP_WRITE_DISCARD;
   if (access_flags & NPT_MAP_ACCESS_NO_OVERWRITE)
      return D3D11_MAP_WRITE_NO_OVERWRITE;
   if (write)
      return D3D11_MAP_WRITE;

   return (D3D11_MAP)0;
}

/* ---- per-context sync-map bookkeeping --------------------------------- */

static struct npt_sync_map_entry *
npt_sync_map_find(struct npt_context *ctx, uint64_t resource_id,
                  uint32_t subresource)
{
   for (uint32_t i = 0; i < ctx->sync_maps.count; ++i) {
      struct npt_sync_map_entry *e = &ctx->sync_maps.entries[i];
      if (e->resource_id == resource_id && e->subresource == subresource)
         return e;
   }
   return NULL;
}

static struct npt_sync_map_entry *
npt_sync_map_add(struct npt_context *ctx)
{
   if (ctx->sync_maps.count == ctx->sync_maps.cap) {
      uint32_t cap = ctx->sync_maps.cap ? ctx->sync_maps.cap * 2 : 8;
      struct npt_sync_map_entry *e =
         realloc(ctx->sync_maps.entries, cap * sizeof(*e));
      if (!e)
         return NULL;
      ctx->sync_maps.entries = e;
      ctx->sync_maps.cap = cap;
   }
   return &ctx->sync_maps.entries[ctx->sync_maps.count++];
}

static void
npt_sync_map_remove(struct npt_context *ctx, struct npt_sync_map_entry *e)
{
   uint32_t idx = (uint32_t)(e - ctx->sync_maps.entries);
   ctx->sync_maps.entries[idx] =
      ctx->sync_maps.entries[--ctx->sync_maps.count];
}

static HRESULT
npt_resource_map_pinned(struct npt_context *ctx,
                        uint64_t context_id, uint64_t resource_id,
                        uint32_t subresource, uint32_t access_flags,
                        uint32_t api_map_flags,
                        struct npt_resource *shmem_res,
                        uint64_t read_range_begin,
                        uint64_t read_range_end,
                        uint64_t byte_size,
                        uint32_t mip_rows, uint32_t mip_depth,
                        uint32_t shmem_offset,
                        uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                        uint32_t *out_mapped_size,
                        uint32_t *out_external_cookie)
{
   *out_row_pitch = 0;
   *out_depth_pitch = 0;
   *out_mapped_size = 0;
   *out_external_cookie = NPT_EXTERNAL_COOKIE_NONE;

   void *resource = npt_context_lookup_object(ctx, NULL, resource_id,
                                              NPT_OBJECT_TYPE_IUNKNOWN);
   if (!resource) {
      npt_log("map_resource: NULL resource");
      return NPT_E_FAIL;
   }
   resource = npt_resource_lookup_family(ctx, resource_id, context_id,
                                         "map_resource");
   if (!resource)
      return NPT_E_INVALIDARG;

   if ((uint64_t)shmem_offset >= shmem_res->size) {
      npt_log("map_resource: shmem_offset %u exceeds shmem size %zu",
              shmem_offset, shmem_res->size);
      return NPT_E_FAIL;
   }

   D3D11_MAPPED_SUBRESOURCE mapped;
   memset(&mapped, 0, sizeof(mapped));
   HRESULT hr;
   uint32_t external_cookie = NPT_EXTERNAL_COOKIE_NONE;

   if (!context_id) {
      /* RowPitch/DepthPitch stay 0: this path serves buffers, and the
       * guest computes texture layouts via GetCopyableFootprints. */
      D3D12_RANGE read_range;
      const D3D12_RANGE *rr = NULL;
      if (read_range_begin != NPT_MAP_RANGE_NULL) {
         read_range.Begin = (SIZE_T)read_range_begin;
         read_range.End = (SIZE_T)read_range_end;
         rr = &read_range;
      }

      void *pData = NULL;
      PFN_ID3D12Resource_Map map12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Map,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Map);
      if (!map12) {
         npt_log("map_resource: no D3D12 Map");
         return NPT_E_FAIL;
      }
      hr = map12(resource, subresource, rr, &pData);
      if (NPT_FAILED(hr))
         return hr;
      if (!pData) {
         npt_log("map_resource: D3D12 Map returned NULL data");
         return NPT_E_FAIL;
      }
      mapped.pData = pData;
   } else {
      void *imm_ctx = npt_context_lookup_object_as(ctx, context_id,
                                                   NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      if (!imm_ctx) {
         npt_log("map_resource: NULL immediate context");
         return NPT_E_FAIL;
      }

      D3D11_MAP d3d11_map_type = npt_access_flags_to_d3d11_map(access_flags);

      /* May block on GPU sync; the guest's spin on the ring head
       * propagates the stall. */
      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);
      hr = map_fn(imm_ctx, resource, subresource,
                  d3d11_map_type, api_map_flags, &mapped);

      /* A DO_NOT_WAIT Map that finds the resource busy must still make
       * progress: neither backend commits the pending work behind it, so
       * an app that polls (Media Foundation's surface lock does) would see
       * WAS_STILL_DRAWING forever.  Flush, as a native driver does. */
      if (NPT_FAILED(hr) && (api_map_flags & D3D11_MAP_FLAG_DO_NOT_WAIT)) {
         PFN_ID3D11DeviceContext_Flush flush_fn =
            NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Flush,
                              npt_com_vtable(imm_ctx),
                              NPT_VTBL_ID3D11DeviceContext_Flush);
         flush_fn(imm_ctx);
      }
      if (NPT_FAILED(hr))
         return hr;

      /* A buffer bound to guest shmems may have mapped one of them: the
       * guest then writes it in place, and nothing is copied here or at
       * UNMAP. */
      const struct npt_d3d_library *lib = npt_renderer_get_library();
      uint32_t cookie;
      if (lib && lib->pfn_d3d11_buffer_external_cookie &&
          lib->pfn_d3d11_buffer_external_cookie(resource, mapped.pData,
                                                &cookie) == 0)
         external_cookie = cookie;
   }

   /* Memcpy bound for READ (and matching WRITE on the Unmap path):
    *   1. textures: the D3D pitches over the guest's row/slice extent,
    *      every slice but the last at the full DepthPitch (a DepthPitch
    *      below one slice is treated as unpadded);
    *   2. buffers: byte_size;
    *   3. shmem size as fallback.
    * Clamped to byte_size -- the guest's slot -- and to the shmem, so
    * neither D3D's mapped region nor a neighbouring slot of the shared
    * map pool is overrun. */
   uint64_t bound;
   if (mip_rows && mip_depth) {
      const uint64_t slice = (uint64_t)mapped.RowPitch * mip_rows;
      const uint64_t strides =
         (mip_depth > 1u && mapped.DepthPitch >= slice)
            ? (uint64_t)mapped.DepthPitch * (mip_depth - 1u)
            : slice * (mip_depth - 1u);
      bound = strides + slice;
   } else {
      bound = byte_size ? byte_size : shmem_res->size - shmem_offset;
   }
   if (byte_size && bound > byte_size)
      bound = byte_size;
   if (bound > shmem_res->size - shmem_offset)
      bound = shmem_res->size - shmem_offset;
   const bool external = external_cookie != NPT_EXTERNAL_COOKIE_NONE;
   const uint32_t mapped_size = external ? 0 : (uint32_t)bound;

   if ((access_flags & NPT_MAP_ACCESS_READ) && !external)
      memcpy((uint8_t *)shmem_res->u.data + shmem_offset, mapped.pData,
             mapped_size);

   struct npt_sync_map_entry *entry =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (entry) {
      /* Double-map of the same subresource: D3D11 disallows it, so
       * this indicates guest state drift; replace the stale entry. */
      npt_log("map_resource: resource 0x%" PRIx64 " sub %u already "
              "mapped, replacing stale entry", resource_id, subresource);
   } else {
      entry = npt_sync_map_add(ctx);
      if (!entry) {
         npt_log("map_resource: sync map table OOM");
         return NPT_E_OUTOFMEMORY;
      }
   }
   *entry = (struct npt_sync_map_entry){
      .resource_id  = resource_id,
      .subresource  = subresource,
      .access_flags = access_flags,
      .mapped_data  = mapped.pData,
      .mapped_size  = mapped_size,
      .persistent   = !!(access_flags & NPT_MAP_ACCESS_PERSISTENT),
      .external     = external,
   };

   *out_row_pitch = mapped.RowPitch;
   *out_depth_pitch = mapped.DepthPitch;
   *out_mapped_size = mapped_size;
   *out_external_cookie = external_cookie;
   return hr;
}

static HRESULT
npt_resource_unmap_pinned(struct npt_context *ctx,
                          uint64_t context_id, uint64_t resource_id,
                          uint32_t subresource,
                          struct npt_resource *shmem_res,
                          uint32_t shmem_offset, uint64_t byte_size,
                          uint32_t access_flags,
                          uint64_t written_range_begin,
                          uint64_t written_range_end)
{
   void *resource = npt_context_lookup_object(ctx, NULL, resource_id,
                                              NPT_OBJECT_TYPE_IUNKNOWN);
   if (!resource) {
      npt_log("unmap_resource: NULL resource");
      return NPT_E_FAIL;
   }
   resource = npt_resource_lookup_family(ctx, resource_id, context_id,
                                         "unmap_resource");
   if (!resource)
      return NPT_E_INVALIDARG;

   /* Bounds check the slot window. */
   if ((uint64_t)shmem_offset + byte_size > shmem_res->size) {
      npt_log("unmap_resource: slot window [%u, %u+%" PRIu64 ") "
              "exceeds shmem size %zu",
              shmem_offset, shmem_offset, byte_size,
              shmem_res->size);
      return NPT_E_FAIL;
   }
   const uint8_t *slot_src =
      (const uint8_t *)shmem_res->u.data + shmem_offset;

   if (access_flags) {
      /* Rename-ring path: no prior MAP_RESOURCE; replay the full
       * Map + memcpy + Unmap cycle here. */
      if (!context_id) {
         npt_log("unmap_resource: access_flags path requires context_id");
         return NPT_E_FAIL;
      }

      void *imm_ctx = npt_context_lookup_object_as(ctx, context_id,
                                                    NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
      if (!imm_ctx) {
         npt_log("unmap_resource: NULL immediate context");
         return NPT_E_FAIL;
      }

      D3D11_MAP d3d11_map_type =
         npt_access_flags_to_d3d11_map(access_flags);

      PFN_ID3D11DeviceContext_Map map_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Map,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Map);
      PFN_ID3D11DeviceContext_Unmap unmap_fn =
         NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                           npt_com_vtable(imm_ctx),
                           NPT_VTBL_ID3D11DeviceContext_Unmap);

      D3D11_MAPPED_SUBRESOURCE mapped;
      memset(&mapped, 0, sizeof(mapped));
      HRESULT hr = map_fn(imm_ctx, resource, subresource,
                          d3d11_map_type, 0, &mapped);
      if (NPT_FAILED(hr)) {
         npt_log("unmap_resource: rename-ring Map failed 0x%08x", hr);
         return NPT_E_FAIL;
      }

      if ((access_flags & NPT_MAP_ACCESS_WRITE) && mapped.pData) {
         uint64_t bound = byte_size;
         if ((uint64_t)shmem_offset + bound > shmem_res->size)
            bound = shmem_res->size - shmem_offset;
         memcpy(mapped.pData, slot_src, (size_t)bound);
      }

      unmap_fn(imm_ctx, resource, subresource);
      return NPT_S_OK;
   }

   /* Paired with a prior MAP_RESOURCE. */
   struct npt_sync_map_entry *entry =
      npt_sync_map_find(ctx, resource_id, subresource);
   if (!entry) {
      npt_log("unmap_resource: resource 0x%" PRIx64 " sub %u not mapped",
              resource_id, subresource);
      return NPT_E_FAIL;
   }

   if (entry->persistent) {
      npt_log("unmap_resource: resource 0x%" PRIx64 " is persistent, "
              "ignoring unmap", resource_id);
      return NPT_E_FAIL;
   }

   if ((entry->access_flags & NPT_MAP_ACCESS_WRITE) && !entry->external) {
      /* MIN(guest byte_size, recorded mapped_size) so we don't
       * overrun the D3D region with stale/padded SHM bytes.  0 means
       * "use the full mapped_size". */
      uint64_t bound = byte_size ? byte_size : entry->mapped_size;
      if (bound > entry->mapped_size)
         bound = entry->mapped_size;
      memcpy(entry->mapped_data, slot_src, (size_t)bound);
   }

   if (!context_id) {
      D3D12_RANGE written_range;
      const D3D12_RANGE *wr = NULL;
      if (written_range_begin != NPT_MAP_RANGE_NULL) {
         written_range.Begin = (SIZE_T)written_range_begin;
         written_range.End = (SIZE_T)written_range_end;
         wr = &written_range;
      }
      PFN_ID3D12Resource_Unmap unmap12 =
         NPT_COM_VTBL_FUNC(PFN_ID3D12Resource_Unmap,
                           npt_com_vtable(resource),
                           NPT_VTBL_ID3D12Resource_Unmap);
      if (!unmap12) {
         npt_log("unmap_resource: no D3D12 Unmap");
         return NPT_E_FAIL;
      }
      unmap12(resource, subresource, wr);

      npt_sync_map_remove(ctx, entry);
      return NPT_S_OK;
   }

   void *imm_ctx = npt_context_lookup_object_as(ctx, context_id,
                                                 NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   if (!imm_ctx) {
      npt_log("unmap_resource: NULL immediate context");
      return NPT_E_FAIL;
   }

   PFN_ID3D11DeviceContext_Unmap unmap_fn =
      NPT_COM_VTBL_FUNC(PFN_ID3D11DeviceContext_Unmap,
                        npt_com_vtable(imm_ctx),
                        NPT_VTBL_ID3D11DeviceContext_Unmap);
   unmap_fn(imm_ctx, resource, subresource);

   npt_sync_map_remove(ctx, entry);
   return NPT_S_OK;
}

/* MAP/UNMAP copy through the guest's shmem for the whole call, outside
 * resource_mutex, so the shmem resource is pinned around it. */
HRESULT
npt_resource_map(struct npt_context *ctx,
                 uint64_t context_id, uint64_t resource_id,
                 uint32_t subresource, uint32_t access_flags,
                 uint32_t api_map_flags, uint32_t shmem_res_id,
                 uint64_t read_range_begin,
                 uint64_t read_range_end,
                 uint64_t byte_size,
                 uint32_t mip_rows, uint32_t mip_depth,
                 uint32_t shmem_offset,
                 uint32_t *out_row_pitch, uint32_t *out_depth_pitch,
                 uint32_t *out_mapped_size, uint32_t *out_external_cookie)
{
   *out_row_pitch = 0;
   *out_depth_pitch = 0;
   *out_mapped_size = 0;
   *out_external_cookie = NPT_EXTERNAL_COOKIE_NONE;

   struct npt_resource *shmem_res =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem_res) {
      npt_log("map_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }
   const HRESULT hr = npt_resource_map_pinned(
      ctx, context_id, resource_id, subresource, access_flags,
      api_map_flags, shmem_res, read_range_begin, read_range_end,
      byte_size, mip_rows, mip_depth, shmem_offset,
      out_row_pitch, out_depth_pitch, out_mapped_size,
      out_external_cookie);
   npt_context_unpin_resource(ctx, shmem_res);
   return hr;
}

HRESULT
npt_resource_bind_d3d11_buffer_shmem(struct npt_context *ctx,
                                     uint64_t buffer_id,
                                     uint32_t shmem_res_id,
                                     uint64_t byte_size,
                                     uint32_t cookie, uint32_t reserved)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib || !lib->pfn_d3d11_buffer_bind_external_fd)
      return NPT_E_NOTIMPL;
   if (!byte_size || cookie == NPT_EXTERNAL_COOKIE_NONE || reserved)
      return NPT_E_INVALIDARG;

   void *buffer = npt_context_lookup_object(ctx, NULL, buffer_id,
                                            NPT_OBJECT_TYPE_ID3D11BUFFER);
   if (!buffer) {
      npt_log("bind_d3d11_buffer_shmem: NULL buffer");
      return NPT_E_INVALIDARG;
   }

   /* The backend dups the fd and maps it itself, so the pin only has to
    * cover the call. */
   struct npt_resource *shmem =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem) {
      npt_log("bind_d3d11_buffer_shmem: invalid SHM resource %u",
              shmem_res_id);
      return NPT_E_INVALIDARG;
   }
   HRESULT hr;
   if (shmem->u.fd < 0 || byte_size > shmem->size) {
      npt_log("bind_d3d11_buffer_shmem: res %u (fd %d, %zu bytes) cannot "
              "back %" PRIu64 " bytes", shmem_res_id, shmem->u.fd,
              shmem->size, byte_size);
      hr = NPT_E_INVALIDARG;
   } else {
#ifdef __linux__
      /* dxvk imports a dmabuf: the blob's own, or a udmabuf of its
       * memfd. */
      const int fd = npt_hostmem_blob_dmabuf(shmem, 0, shmem->size,
                                             "bind_d3d11_buffer_shmem");
#else
      const int fd = shmem->u.fd;
#endif
      if (fd < 0) {
         hr = NPT_E_FAIL;
      } else {
         hr = (HRESULT)lib->pfn_d3d11_buffer_bind_external_fd(
            buffer, fd, shmem->size, cookie);
#ifdef __linux__
         close(fd);
#endif
      }
   }
   npt_context_unpin_resource(ctx, shmem);
   return hr;
}

HRESULT
npt_resource_unmap(struct npt_context *ctx,
                   uint64_t context_id, uint64_t resource_id,
                   uint32_t subresource, uint32_t shmem_res_id,
                   uint32_t shmem_offset, uint64_t byte_size,
                   uint32_t access_flags,
                   uint64_t written_range_begin,
                   uint64_t written_range_end)
{
   struct npt_resource *shmem_res =
      npt_context_pin_shm_resource(ctx, shmem_res_id);
   if (!shmem_res) {
      npt_log("unmap_resource: invalid SHM resource %u", shmem_res_id);
      return NPT_E_FAIL;
   }
   const HRESULT hr = npt_resource_unmap_pinned(
      ctx, context_id, resource_id, subresource, shmem_res, shmem_offset,
      byte_size, access_flags, written_range_begin, written_range_end);
   npt_context_unpin_resource(ctx, shmem_res);
   return hr;
}
