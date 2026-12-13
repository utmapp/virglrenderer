/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_OVERRIDES_H
#define NPT_OVERRIDES_H

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"

/* Non-const because struct npt_dispatch_context expects non-const
 * pointers.  Initialised once at startup, read-only thereafter. */
extern struct npt_dispatch_toplevel_overrides npt_toplevel_overrides;

/* Shared-HANDLE rejection.  Each table sets only the shared-HANDLE
 * methods; default dispatch handles the rest. */
extern struct npt_dispatch_idxgiresource_overrides npt_idxgiresource_overrides;
extern struct npt_dispatch_idxgiresource1_overrides npt_idxgiresource1_overrides;
extern struct npt_dispatch_id3d11device_overrides npt_id3d11device_overrides;
extern struct npt_dispatch_id3d11device1_overrides npt_id3d11device1_overrides;
extern struct npt_dispatch_id3d11device5_overrides npt_id3d11device5_overrides;
extern struct npt_dispatch_id3d11fence_overrides npt_id3d11fence_overrides;
extern struct npt_dispatch_id3d11neptuneextcontext_overrides
   npt_id3d11neptuneextcontext_overrides;

/* ID3D12Device: the shared-HANDLE rejections, the FEATURE_LEVELS blob
 * repack and the descriptor heap ranges (npt_overrides_d3d12_device.c). */
extern struct npt_dispatch_id3d12device_overrides npt_id3d12device_overrides;

/* Pipeline-state Creates run off the ring thread
 * (npt_overrides_d3d12_pipeline.c). */
extern struct npt_dispatch_id3d12device2_overrides npt_id3d12device2_overrides;
HRESULT
npt_override_ID3D12Device_CreateGraphicsPipelineState(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device_CreateGraphicsPipelineState *args,
   PFN_ID3D12Device_CreateGraphicsPipelineState original);
HRESULT
npt_override_ID3D12Device_CreateComputePipelineState(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device_CreateComputePipelineState *args,
   PFN_ID3D12Device_CreateComputePipelineState original);

/* Stream-output declarations with a gap (no SemanticName), or outside
 * the API's range, are refused before a back end sees them
 * (npt_overrides_stream_output.c). */
bool
npt_so_decl_d3d11_is_valid(const D3D11_SO_DECLARATION_ENTRY *entries,
                           UINT count, const UINT *strides, UINT num_strides,
                           UINT rasterized);
bool
npt_so_decl_d3d12_is_valid(const D3D12_STREAM_OUTPUT_DESC *so);
bool
npt_so_decl_stream_is_valid(const D3D12_PIPELINE_STATE_STREAM_DESC *sd);
bool
npt_so_decl_state_object_is_valid(const D3D12_STATE_OBJECT_DESC *desc);
extern struct npt_dispatch_id3d12device5_overrides npt_id3d12device5_overrides;
extern struct npt_dispatch_id3d12device7_overrides npt_id3d12device7_overrides;
HRESULT
npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput *args,
   PFN_ID3D11Device_CreateGeometryShaderWithStreamOutput original);
/* dxvk's scanout bit goes to dxvk alone (npt_overrides_d3d11_texture.c):
 * CreateTexture2D here, CreateTexture2D1 in the ID3D11Device3 table. */
extern struct npt_dispatch_id3d11device3_overrides npt_id3d11device3_overrides;
HRESULT
npt_override_ID3D11Device_CreateTexture2D(
   struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_CreateTexture2D *args,
   PFN_ID3D11Device_CreateTexture2D original);
extern struct npt_dispatch_id3d12pipelinelibrary_overrides
   npt_id3d12pipelinelibrary_overrides;
extern struct npt_dispatch_id3d12pipelinelibrary1_overrides
   npt_id3d12pipelinelibrary1_overrides;

/* Hooks Begin/End on the immediate context to maintain the per-query
 * pending list. */
extern struct npt_dispatch_id3d11devicecontext_overrides
   npt_query_dc_overrides;

/* Fence-Signal hook lives on DC4 because D3D11 has no
 * ID3D11Fence::Signal. */
extern struct npt_dispatch_id3d11devicecontext4_overrides
   npt_fence_dc4_overrides;

/* D3D12 fence-feedback Signal hooks (npt_overrides_d3d12_fence.c). */
extern struct npt_dispatch_id3d12commandqueue_overrides
   npt_id3d12commandqueue_overrides;
extern struct npt_dispatch_id3d12fence_overrides
   npt_id3d12fence_overrides;

#endif /* NPT_OVERRIDES_H */
