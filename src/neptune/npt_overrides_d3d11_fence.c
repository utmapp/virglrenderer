/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 fence dispatch overrides.  The DC4::Signal hook is the
 * lifecycle entry point for fence feedback; substrate poller and
 * resolve logic live in npt_feedback.c.
 */

#include "npt_context.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_host_id3d11devicecontext.h"

/* ---- GATE_WAIT bridge, the ID3D11Fence half ------------------------------ */

bool
npt_d3d11_gate_seoc(void *fence, uint64_t value, void *signal_handle)
{
   PFN_ID3D11Fence_SetEventOnCompletion seoc = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Fence_SetEventOnCompletion, npt_com_vtable(fence),
      NPT_VTBL_ID3D11Fence_SetEventOnCompletion);
   return NPT_SUCCEEDED(seoc(fence, value, (HANDLE)signal_handle));
}

bool
npt_d3d11_gate_reached(void *fence, uint64_t value)
{
   PFN_ID3D11Fence_GetCompletedValue get = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Fence_GetCompletedValue, npt_com_vtable(fence),
      NPT_VTBL_ID3D11Fence_GetCompletedValue);
   return get(fence) >= value;
}

bool
npt_d3d11_gate_device_removed(void *fence)
{
   PFN_ID3D11DeviceChild_GetDevice get_device = NPT_COM_VTBL_FUNC(
      PFN_ID3D11DeviceChild_GetDevice, npt_com_vtable(fence),
      NPT_VTBL_ID3D11DeviceChild_GetDevice);
   ID3D11Device *dev = NULL;
   get_device(fence, &dev);
   /* Without the device there is nothing to wait for. */
   if (!dev)
      return true;
   PFN_ID3D11Device_GetDeviceRemovedReason reason = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Device_GetDeviceRemovedReason, npt_com_vtable(dev),
      NPT_VTBL_ID3D11Device_GetDeviceRemovedReason);
   const HRESULT hr = reason(dev);
   npt_com_release(dev);
   return hr != NPT_S_OK;
}

/* Invoke the host's real Signal first so the queued advance is
 * visible to subsequent host D3D11 calls, then queue the per-fence
 * registry entry for the next between-commands poll.  args->pFence
 * is already resolved to the host pointer by the dispatcher. */
static HRESULT
npt_override_DC4_Signal(struct npt_dispatch_context *dctx,
                        struct npt_command_ID3D11DeviceContext4_Signal *args,
                        PFN_ID3D11DeviceContext4_Signal original)
{
   args->ret = original(args->_self, args->pFence, args->Value);

   if (NPT_SUCCEEDED(args->ret) && args->pFence) {
      npt_feedback_fence_mark_signal(npt_context_from_dispatch(dctx),
                                     args->pFence, args->Value);
   }

   return args->ret;
}

struct npt_dispatch_id3d11devicecontext4_overrides
npt_fence_dc4_overrides = {
   .Signal = npt_override_DC4_Signal,
};
