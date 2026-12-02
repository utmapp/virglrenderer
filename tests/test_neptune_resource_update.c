/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * RESOURCE_UPDATE carries its source as a payload of `byte_size` bytes,
 * and the back end reads the region the update names, by the pitches it
 * names, from there.  An update whose region and pitches reach past the
 * payload is dropped; one which fits reaches the back end.  The back ends
 * here are stand-in D3D11 and D3D12 resources and a D3D11 context which
 * count their calls.
 */

#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "neptune/npt_context.h"
#include "neptune/npt_profile.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"
#include "neptune/neptune-protocol/npt_protocol_host_dispatch_types.h"

static int tests_run, tests_failed;

#define EXPECT(cond)                                                         \
   do {                                                                      \
      if (!(cond)) {                                                         \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", __FILE__,         \
                 __LINE__, #cond);                                           \
         return 1;                                                           \
      }                                                                      \
   } while (0)

#define RUN(fn)                                                              \
   do {                                                                      \
      tests_run++;                                                           \
      fprintf(stderr, "  %-50s ", #fn);                                      \
      if (fn()) {                                                            \
         tests_failed++;                                                     \
         fprintf(stderr, "FAIL\n");                                          \
      } else {                                                               \
         fprintf(stderr, "PASS\n");                                          \
      }                                                                      \
   } while (0)

/* A COM object whose vtable is ours. */
struct fake {
   void **vtbl;
};

static int update_calls, write_calls;

static HRESULT NPT_STDMETHODCALLTYPE
fake_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   *out = self;
   return NPT_S_OK;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_add_ref(void *self)
{
   (void)self;
   return 1;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   (void)self;
   return 1;
}

/* A 64x64 R8G8B8A8 D3D11 texture with one mip. */
static void NPT_STDMETHODCALLTYPE
tex11_get_type(void *self, D3D11_RESOURCE_DIMENSION *dim)
{
   (void)self;
   *dim = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
}

static void NPT_STDMETHODCALLTYPE
tex11_get_desc(void *self, D3D11_TEXTURE2D_DESC *desc)
{
   (void)self;
   memset(desc, 0, sizeof(*desc));
   desc->Width = 64;
   desc->Height = 64;
   desc->MipLevels = 1;
   desc->ArraySize = 1;
   desc->Format = DXGI_FORMAT_R8G8B8A8_UNORM;
}

static void NPT_STDMETHODCALLTYPE
ctx11_update_subresource(void *self, void *dst, UINT sub, const D3D11_BOX *box,
                         const void *src, UINT row_pitch, UINT depth_pitch)
{
   (void)self, (void)dst, (void)sub, (void)box, (void)src;
   (void)row_pitch, (void)depth_pitch;
   update_calls++;
}

/* A 16x16 BC1 D3D12 texture with one mip. */
static D3D12_RESOURCE_DESC *NPT_STDMETHODCALLTYPE
tex12_get_desc(void *self, D3D12_RESOURCE_DESC *desc)
{
   (void)self;
   memset(desc, 0, sizeof(*desc));
   desc->Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc->Width = 16;
   desc->Height = 16;
   desc->DepthOrArraySize = 1;
   desc->MipLevels = 1;
   desc->Format = DXGI_FORMAT_BC1_UNORM;
   return desc;
}

static HRESULT NPT_STDMETHODCALLTYPE
tex12_map(void *self, UINT sub, const void *range, void **data)
{
   (void)self, (void)sub, (void)range, (void)data;
   return NPT_S_OK;
}

static void NPT_STDMETHODCALLTYPE
tex12_unmap(void *self, UINT sub, const void *range)
{
   (void)self, (void)sub, (void)range;
}

static HRESULT NPT_STDMETHODCALLTYPE
tex12_write_to_subresource(void *self, UINT sub, const D3D12_BOX *box,
                           const void *src, UINT row_pitch, UINT depth_pitch)
{
   (void)self, (void)sub, (void)box, (void)src;
   (void)row_pitch, (void)depth_pitch;
   write_calls++;
   return NPT_S_OK;
}

/* A 64x64 NV12 D3D11 texture with one mip. */
static void NPT_STDMETHODCALLTYPE
nv12_get_desc(void *self, D3D11_TEXTURE2D_DESC *desc)
{
   tex11_get_desc(self, desc);
   desc->Format = DXGI_FORMAT_NV12;
}

/* A 256-byte D3D12 buffer. */
static D3D12_RESOURCE_DESC *NPT_STDMETHODCALLTYPE
buf12_get_desc(void *self, D3D12_RESOURCE_DESC *desc)
{
   (void)self;
   memset(desc, 0, sizeof(*desc));
   desc->Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
   desc->Width = 256;
   desc->Height = 1;
   desc->DepthOrArraySize = 1;
   desc->MipLevels = 1;
   desc->Format = DXGI_FORMAT_UNKNOWN;
   return desc;
}

static void *tex11_vtbl[64], *ctx11_vtbl[128], *tex12_vtbl[64];
static void *nv12_vtbl[64], *buf12_vtbl[64];
static struct fake tex11 = { tex11_vtbl }, ctx11 = { ctx11_vtbl },
                   tex12 = { tex12_vtbl }, nv12 = { nv12_vtbl },
                   buf12 = { buf12_vtbl };

enum {
   TEX11_ID = 0x100,
   CTX11_ID = 0x101,
   TEX12_ID = 0x102,
   NV12_ID = 0x103,
   BUF12_ID = 0x104,
};

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

static void
fill_iunknown(void **vtbl)
{
   vtbl[0] = (void *)fake_query_interface;
   vtbl[1] = (void *)fake_add_ref;
   vtbl[2] = (void *)fake_release;
}

static struct npt_context *
make_context(void)
{
   fill_iunknown(tex11_vtbl);
   fill_iunknown(ctx11_vtbl);
   fill_iunknown(tex12_vtbl);
   tex11_vtbl[NPT_VTBL_ID3D11Resource_GetType] = (void *)tex11_get_type;
   tex11_vtbl[NPT_VTBL_ID3D11Texture2D_GetDesc] = (void *)tex11_get_desc;
   ctx11_vtbl[NPT_VTBL_ID3D11DeviceContext_UpdateSubresource] =
      (void *)ctx11_update_subresource;
   tex12_vtbl[NPT_VTBL_ID3D12Resource_GetDesc] = (void *)tex12_get_desc;
   tex12_vtbl[NPT_VTBL_ID3D12Resource_Map] = (void *)tex12_map;
   tex12_vtbl[NPT_VTBL_ID3D12Resource_Unmap] = (void *)tex12_unmap;
   tex12_vtbl[NPT_VTBL_ID3D12Resource_WriteToSubresource] =
      (void *)tex12_write_to_subresource;
   fill_iunknown(nv12_vtbl);
   nv12_vtbl[NPT_VTBL_ID3D11Resource_GetType] = (void *)tex11_get_type;
   nv12_vtbl[NPT_VTBL_ID3D11Texture2D_GetDesc] = (void *)nv12_get_desc;
   fill_iunknown(buf12_vtbl);
   memcpy(buf12_vtbl + 3, tex12_vtbl + 3, sizeof(buf12_vtbl) - 3 * sizeof(void *));
   buf12_vtbl[NPT_VTBL_ID3D12Resource_GetDesc] = (void *)buf12_get_desc;
   update_calls = write_calls = 0;

   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!ctx)
      return NULL;
   npt_context_register_object(ctx, TEX11_ID, &tex11,
                               NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, CTX11_ID, &ctx11,
                               NPT_OBJECT_TYPE_ID3D11DEVICECONTEXT);
   npt_context_register_object(ctx, TEX12_ID, &tex12,
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   npt_context_register_object(ctx, NV12_ID, &nv12,
                               NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, BUF12_ID, &buf12,
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   return ctx;
}

/* A RESOURCE_UPDATE of `resource` with a payload of `byte_size` bytes. */
static bool
update(struct npt_context *ctx, uint64_t resource, uint64_t context,
       const D3D11_BOX *box, uint32_t row_pitch, uint32_t depth_pitch,
       uint32_t byte_size)
{
   const uint32_t payload = (byte_size + 7u) & ~7u;
   const size_t size = sizeof(struct npt_cmd_resource_update) + payload;
   uint8_t *buf = calloc(1, size);
   if (!buf)
      return false;
   struct npt_cmd_resource_update cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RESOURCE, NPT_TRANSPORT_RESOURCE_UPDATE);
   cmd.header.cmd_size = (uint32_t)size;
   cmd.header.object_id = resource;
   cmd.context_id = context;
   cmd.row_pitch = row_pitch;
   cmd.depth_pitch = depth_pitch;
   cmd.byte_size = byte_size;
   if (box) {
      cmd.has_box = 1;
      cmd.box_left = box->left;
      cmd.box_top = box->top;
      cmd.box_front = box->front;
      cmd.box_right = box->right;
      cmd.box_bottom = box->bottom;
      cmd.box_back = box->back;
   }
   memcpy(buf, &cmd, sizeof(cmd));
   const bool ok = npt_context_submit_cmd(ctx, buf, size);
   free(buf);
   return ok;
}

/* The whole 64x64 subresource at a 256-byte pitch reads 64 rows: 16384
 * bytes.  Its last row needs only its own 256 bytes. */
static int
test_d3d11_whole_subresource(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, NULL, 256, 0, 256 * 64));
   EXPECT(update_calls == 1);
   /* A pitch past the row's own bytes: the last row ends early. */
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, NULL, 512, 0, 512 * 63 + 256));
   EXPECT(update_calls == 2);
   /* A payload of one row for the whole subresource. */
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, NULL, 256, 0, 256));
   EXPECT(update_calls == 2);
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, NULL, 512, 0, 512 * 63 + 255));
   EXPECT(update_calls == 2);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* A box is sized by its own extent; an empty one does nothing. */
static int
test_d3d11_box(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const D3D11_BOX box = { 8, 8, 0, 16, 12, 1 };
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, &box, 1024, 0, 1024 * 3 + 32));
   EXPECT(update_calls == 1);
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, &box, 1024, 0, 1024 * 3 + 31));
   EXPECT(update_calls == 1);
   const D3D11_BOX empty = { 8, 8, 0, 8, 12, 1 };
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, &empty, 1024, 0, 8));
   EXPECT(update_calls == 1);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* BC1 is laid out in 4x4 blocks of 8 bytes: the 16x16 subresource is four
 * rows of 32 bytes. */
static int
test_d3d12_block_compressed(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(update(ctx, TEX12_ID, 0, NULL, 32, 0, 128));
   EXPECT(write_calls == 1);
   EXPECT(update(ctx, TEX12_ID, 0, NULL, 64, 0, 64 * 3 + 32));
   EXPECT(write_calls == 2);
   EXPECT(update(ctx, TEX12_ID, 0, NULL, 64, 0, 64 * 3 + 31));
   EXPECT(write_calls == 2);
   /* A pitch the size of a whole slice, a payload of one row. */
   EXPECT(update(ctx, TEX12_ID, 0, NULL, 1u << 20, 0, 32));
   EXPECT(write_calls == 2);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* A box reaching past the subresource is dropped whatever the payload:
 * the back end would write it into the resource as given (before: it
 * reached the back end). */
static int
test_box_past_the_subresource(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const D3D11_BOX wide = { 0, 0, 0, 65, 64, 1 };
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, &wide, 1024, 0, 1024 * 64));
   const D3D11_BOX tall = { 0, 0, 0, 64, 4096, 1 };
   EXPECT(update(ctx, TEX11_ID, CTX11_ID, &tall, 256, 0, 256 * 4096));
   EXPECT(update_calls == 0);
   const D3D11_BOX bc = { 0, 0, 0, 32, 16, 1 };
   EXPECT(update(ctx, TEX12_ID, 0, &bc, 64, 0, 64 * 4));
   EXPECT(write_calls == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* A buffer's box is one row and one slice: one naming more is dropped
 * (before: sized as one row, passed on with its rows). */
static int
test_buffer_box_of_one_row(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const D3D11_BOX row = { 0, 0, 0, 256, 1, 1 };
   EXPECT(update(ctx, BUF12_ID, 0, &row, 256, 0, 256));
   EXPECT(write_calls == 1);
   const D3D11_BOX rows = { 0, 0, 0, 256, 4096, 1 };
   EXPECT(update(ctx, BUF12_ID, 0, &rows, 4096, 0, 256));
   const D3D11_BOX slices = { 0, 0, 0, 256, 1, 64 };
   EXPECT(update(ctx, BUF12_ID, 0, &slices, 256, 256, 256));
   EXPECT(write_calls == 1);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* A box of a planar D3D11 texture reads its chroma rows after its luma
 * rows, as the whole subresource does: a payload of the luma rows alone
 * is dropped (before: passed on). */
static int
test_planar_box_counts_its_chroma(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const D3D11_BOX box = { 0, 2, 0, 64, 64, 1 };
   EXPECT(update(ctx, NV12_ID, CTX11_ID, &box, 64, 0, 64 * 62));
   EXPECT(update_calls == 0);
   EXPECT(update(ctx, NV12_ID, CTX11_ID, &box, 64, 0, 64 * (62 + 31)));
   EXPECT(update_calls == 1);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

int
main(void)
{
   npt_profile_init();

   RUN(test_d3d11_whole_subresource);
   RUN(test_d3d11_box);
   RUN(test_d3d12_block_compressed);
   RUN(test_box_past_the_subresource);
   RUN(test_buffer_box_of_one_row);
   RUN(test_planar_box_counts_its_chroma);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
