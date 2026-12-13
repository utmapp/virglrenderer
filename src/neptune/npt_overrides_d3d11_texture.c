/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A texture the guest scans out.  The guest marks one with dxvk's vendor
 * MiscFlags bit (DXVK_D3D11_RESOURCE_MISC_LINEAR_EXPORT, the guest's
 * NPT_D3D11_MISC_LINEAR_EXPORT) whatever the host: that the texture is
 * scanned out is the guest's to say.  What to do about it is the back
 * end's.  dxvk exports such a texture linear, for a consumer without
 * modifiers; another back end has no such bit, exports its own way, and
 * could give the bit a meaning of its own, so it does not see it.
 */

#include "npt_overrides.h"

#include "npt_library.h"
#include "npt_renderer.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_host_id3d11device.h"

#define NPT_D3D11_MISC_LINEAR_EXPORT 0x40000000u

/* Whether a back end other than dxvk would be handed the bit. */
static bool
npt_texture_strips_scanout_bit(uint32_t misc_flags)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   return (misc_flags & NPT_D3D11_MISC_LINEAR_EXPORT) &&
          (!lib || lib->backend != NPT_BACKEND_DXVK);
}

HRESULT
npt_override_ID3D11Device_CreateTexture2D(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_CreateTexture2D *args,
   PFN_ID3D11Device_CreateTexture2D original)
{
   const D3D11_TEXTURE2D_DESC *desc = args->pDesc;
   D3D11_TEXTURE2D_DESC own;
   if (desc && npt_texture_strips_scanout_bit(desc->MiscFlags)) {
      own = *desc;
      own.MiscFlags &= ~NPT_D3D11_MISC_LINEAR_EXPORT;
      desc = &own;
   }
   args->ret = original(args->_self, desc, args->pInitialData,
                        args->ppTexture2D);
   return args->ret;
}

/* The same description with D3D11_TEXTURE_LAYOUT: the guest marks its
 * primaries through CreateTexture2D, but an application's flags reach
 * the back end through either. */
static HRESULT
npt_override_ID3D11Device3_CreateTexture2D1(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device3_CreateTexture2D1 *args,
   PFN_ID3D11Device3_CreateTexture2D1 original)
{
   const D3D11_TEXTURE2D_DESC1 *desc = args->pDesc1;
   D3D11_TEXTURE2D_DESC1 own;
   if (desc && npt_texture_strips_scanout_bit(desc->MiscFlags)) {
      own = *desc;
      own.MiscFlags &= ~NPT_D3D11_MISC_LINEAR_EXPORT;
      desc = &own;
   }
   args->ret = original(args->_self, desc, args->pInitialData,
                        args->ppTexture2D);
   return args->ret;
}

struct npt_dispatch_id3d11device3_overrides npt_id3d11device3_overrides = {
   .CreateTexture2D1 = npt_override_ID3D11Device3_CreateTexture2D1,
};
