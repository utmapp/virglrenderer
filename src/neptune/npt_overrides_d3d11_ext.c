/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D11NeptuneExtContext: what a guest gets when it queries a D3D11
 * immediate context for the blit a backend has of its own
 * (npt_context_query_interface).  The object behind the interface is the
 * context; its one method is the backend's embedder export, so the
 * generated call through the object's vtable never runs: that slot holds
 * an unrelated method of ID3D11DeviceContext.
 */

#include "npt_context.h"
#include "npt_library.h"
#include "npt_overrides.h"
#include "npt_renderer.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d11neptuneextcontext.h"

static void
ext_Blt(struct npt_dispatch_context *ctx,
        struct npt_command_ID3D11NeptuneExtContext_Blt *args,
        UNUSED PFN_ID3D11NeptuneExtContext_Blt original)
{
   const struct npt_d3d_library *lib = npt_renderer_get_library();
   /* A resource id the host does not know leaves its pointer NULL; the
    * blit is dropped, as a draw naming it would be. */
   if (!lib || !lib->pfn_d3d11_context_blt || !args->_self ||
       !args->pDstResource || !args->pSrcResource)
      return;

   dxn_rect dst, src;
   if (args->pDstRect)
      dst = (dxn_rect){ args->pDstRect->left, args->pDstRect->top,
                        args->pDstRect->right, args->pDstRect->bottom };
   if (args->pSrcRect)
      src = (dxn_rect){ args->pSrcRect->left, args->pSrcRect->top,
                        args->pSrcRect->right, args->pSrcRect->bottom };
   const int32_t hr = lib->pfn_d3d11_context_blt(
      args->_self, args->pDstResource, args->DstSubresource,
      args->pDstRect ? &dst : NULL, args->pSrcResource, args->SrcSubresource,
      args->pSrcRect ? &src : NULL, args->Filter, (uint32_t)args->Rotation);
   /* Blt is void: a refusal reaches nobody but this log, once per
    * context, since a guest which presents through a refused blit sends
    * the same one every frame. */
   if (hr < 0 &&
       !atomic_exchange(&npt_context_from_dispatch(ctx)->ext_blt_refusal_logged,
                        true))
      npt_log("context blt refused: hr=0x%08x (filter %u, rotation %u); "
              "further refusals on this context are not logged",
              (unsigned)hr, args->Filter, (unsigned)args->Rotation);
}

struct npt_dispatch_id3d11neptuneextcontext_overrides
   npt_id3d11neptuneextcontext_overrides = {
   .Blt = ext_Blt,
};
