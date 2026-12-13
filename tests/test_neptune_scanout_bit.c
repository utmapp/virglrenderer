/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * dxvk's scanout MiscFlags bit (DXVK_D3D11_RESOURCE_MISC_LINEAR_EXPORT)
 * reaches dxvk alone, through either texture create of ID3D11Device: a
 * back end other than dxvk is handed the description without it.  The
 * back end here is a stand-in whose originals record the flags they got,
 * called through the context's dispatch as the decoder calls them.
 */

#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "neptune/npt_context.h"
#include "neptune/npt_library.h"
#include "neptune/npt_profile.h"
#include "neptune/npt_renderer.h"
#include "neptune/neptune-protocol/npt_protocol_host_id3d11device.h"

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

#define LINEAR_EXPORT 0x40000000u
#define OTHER_MISC    D3D11_RESOURCE_MISC_SHARED

static UINT seen_misc;
static int creates;

static HRESULT NPT_STDMETHODCALLTYPE
create_texture2d(void *self, const D3D11_TEXTURE2D_DESC *desc,
                 const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
   (void)self, (void)init, (void)out;
   creates++;
   seen_misc = desc->MiscFlags;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
create_texture2d1(void *self, const D3D11_TEXTURE2D_DESC1 *desc,
                  const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D1 **out)
{
   (void)self, (void)init, (void)out;
   creates++;
   seen_misc = desc->MiscFlags;
   return NPT_S_OK;
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

/* A renderer without a back end library, then said to be `backend`. */
static struct npt_context *
make_context(enum npt_backend_kind backend)
{
   setenv("NPT_D3D11_LIBRARY_PATH", "/nonexistent/libd3d11.dylib", 1);
   setenv("NPT_D3D12_LIBRARY_PATH", "/nonexistent/libd3d12.dylib", 1);
   setenv("NPT_DXGI_LIBRARY_PATH", "/nonexistent/libdxgi.dylib", 1);
   if (!npt_renderer_init(0, NULL))
      return NULL;
   struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib)
      return NULL;
   lib->backend = backend;
   creates = 0;
   seen_misc = 0;
   return npt_context_create(1, retire_fence, 4, "test");
}

static void
drop_context(struct npt_context *ctx)
{
   npt_context_destroy(ctx);
   npt_renderer_fini();
}

/* CreateTexture2D and CreateTexture2D1 with the bit and another flag, as
 * the decoder makes them: through the context's override where it has
 * one, else straight to the back end.  The flags each original saw. */
static bool
create_both(struct npt_context *ctx, UINT *misc2d, UINT *misc2d1)
{
   struct npt_dispatch_context *d = &ctx->dispatch;

   D3D11_TEXTURE2D_DESC desc;
   memset(&desc, 0, sizeof(desc));
   desc.Width = desc.Height = 16;
   desc.MipLevels = desc.ArraySize = 1;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
   desc.SampleDesc.Count = 1;
   desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   desc.MiscFlags = LINEAR_EXPORT | OTHER_MISC;
   struct npt_command_ID3D11Device_CreateTexture2D a;
   memset(&a, 0, sizeof(a));
   a.pDesc = &desc;
   if (d->id3d11device_dispatch_overrides &&
       d->id3d11device_dispatch_overrides->CreateTexture2D)
      d->id3d11device_dispatch_overrides->CreateTexture2D(d, &a,
                                                          create_texture2d);
   else
      a.ret = create_texture2d(NULL, a.pDesc, NULL, NULL);
   *misc2d = seen_misc;

   D3D11_TEXTURE2D_DESC1 desc1;
   memset(&desc1, 0, sizeof(desc1));
   memcpy(&desc1, &desc, sizeof(desc));
   desc1.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;
   struct npt_command_ID3D11Device3_CreateTexture2D1 b;
   memset(&b, 0, sizeof(b));
   b.pDesc1 = &desc1;
   if (d->id3d11device3_dispatch_overrides &&
       d->id3d11device3_dispatch_overrides->CreateTexture2D1)
      d->id3d11device3_dispatch_overrides->CreateTexture2D1(d, &b,
                                                            create_texture2d1);
   else
      b.ret = create_texture2d1(NULL, b.pDesc1, NULL, NULL);
   *misc2d1 = seen_misc;
   return creates == 2 && a.ret == NPT_S_OK && b.ret == NPT_S_OK;
}

/* D3DMetal and DXMT get neither create with the bit; the other flags
 * stay. */
static int
test_metal_back_ends_lose_the_bit(void)
{
   const enum npt_backend_kind kinds[] = { NPT_BACKEND_D3DMETAL,
                                           NPT_BACKEND_DXMT };
   for (unsigned i = 0; i < 2; i++) {
      struct npt_context *ctx = make_context(kinds[i]);
      EXPECT(ctx);
      UINT m2d = 0, m2d1 = 0;
      const bool ok = create_both(ctx, &m2d, &m2d1);
      drop_context(ctx);
      EXPECT(ok);
      EXPECT(m2d == OTHER_MISC);
      EXPECT(m2d1 == OTHER_MISC);
   }
   return 0;
}

/* dxvk gets both with the bit. */
static int
test_dxvk_keeps_the_bit(void)
{
   struct npt_context *ctx = make_context(NPT_BACKEND_DXVK);
   EXPECT(ctx);
   UINT m2d = 0, m2d1 = 0;
   const bool ok = create_both(ctx, &m2d, &m2d1);
   drop_context(ctx);
   EXPECT(ok);
   EXPECT(m2d == (LINEAR_EXPORT | OTHER_MISC));
   EXPECT(m2d1 == (LINEAR_EXPORT | OTHER_MISC));
   return 0;
}

int
main(void)
{
   npt_profile_init();

   RUN(test_metal_back_ends_lose_the_bit);
   RUN(test_dxvk_keeps_the_bit);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
