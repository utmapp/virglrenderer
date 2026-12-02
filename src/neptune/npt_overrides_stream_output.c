/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Stream-output declarations with a gap, or out of the API's range.
 *
 * D3D lets an entry of a stream-output declaration have no SemanticName:
 * a gap of ComponentCount components in the output buffer.  D3DMetal
 * dereferences the name and the render worker dies, taking every guest
 * process on the context with it.  A guest's driver refuses such a
 * declaration itself, but the guest is not trusted to, so the host refuses
 * it too, with E_INVALIDARG, before any back end sees it -- and with it a
 * declaration whose streams, slots, components or counts are outside what
 * the API allows, which a back end indexes its own tables by: for D3D11's
 * CreateGeometryShaderWithStreamOutput and for every D3D12 pipeline
 * description that carries a stream-output description (graphics pipeline
 * descriptions, pipeline state streams, their pipeline-library loads, and
 * state objects).
 */

#include "npt_common.h"
#include "npt_cs.h"
#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_host_id3d11device.h"
#include "neptune-protocol/npt_protocol_host_id3d12device.h"
#include "neptune-protocol/npt_protocol_host_id3d12pipelinelibrary.h"

/* An entry a back end can take: a semantic name (a gap is refused, see
 * above), a stream and an output slot that exist, and components within
 * one register.  D3D11 and D3D12 entries have the same fields. */
#define NPT_SO_ENTRY_IS_VALID(e)                                             \
   ((e).SemanticName && (e).Stream < D3D11_SO_STREAM_COUNT &&               \
    (e).OutputSlot < D3D11_SO_BUFFER_SLOT_COUNT &&                          \
    (unsigned)(e).StartComponent + (e).ComponentCount <= 4u)

/* The rest of a declaration: no more entries than the streams hold, the
 * entries and strides it counts present (a back end walks them by their
 * counts), no more strides than buffer slots, and a rasterized stream
 * that exists when there is stream output at all. */
static bool
npt_so_counts_are_valid(UINT num_entries, bool has_entries,
                        const UINT *strides, UINT num_strides,
                        UINT rasterized)
{
   if (num_entries > D3D11_SO_STREAM_COUNT * D3D11_SO_OUTPUT_COMPONENT_COUNT ||
       (num_entries && !has_entries))
      return false;
   if (num_strides > D3D11_SO_BUFFER_SLOT_COUNT || (num_strides && !strides))
      return false;
   return !num_entries || rasterized == D3D11_SO_NO_RASTERIZED_STREAM ||
          rasterized < D3D11_SO_STREAM_COUNT;
}

bool
npt_so_decl_d3d11_is_valid(const D3D11_SO_DECLARATION_ENTRY *entries,
                           UINT count, const UINT *strides, UINT num_strides,
                           UINT rasterized)
{
   if (!npt_so_counts_are_valid(count, entries, strides, num_strides,
                                rasterized))
      return false;
   for (UINT i = 0; i < count; i++) {
      if (!NPT_SO_ENTRY_IS_VALID(entries[i]))
         return false;
   }
   return true;
}

bool
npt_so_decl_d3d12_is_valid(const D3D12_STREAM_OUTPUT_DESC *so)
{
   if (!npt_so_counts_are_valid(so->NumEntries, so->pSODeclaration,
                                so->pBufferStrides, so->NumStrides,
                                so->RasterizedStream))
      return false;
   for (UINT i = 0; i < so->NumEntries; i++) {
      if (!NPT_SO_ENTRY_IS_VALID(so->pSODeclaration[i]))
         return false;
   }
   return true;
}

bool
npt_so_decl_stream_is_valid(const D3D12_PIPELINE_STATE_STREAM_DESC *sd)
{
   const uint8_t *base = sd->pPipelineStateSubobjectStream;
   size_t off = 0;
   struct npt_pss_record rec;
   int r;
   while ((r = npt_pss_next(sd, &off, &rec)) > 0) {
      if (rec.type != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT)
         continue;
      D3D12_STREAM_OUTPUT_DESC so;
      memcpy(&so, base + rec.payload_off, sizeof(so));
      if (!npt_so_decl_d3d12_is_valid(&so))
         return false;
   }
   /* A malformed stream is the back end's to refuse; it holds no gap. */
   return true;
}

/* A state object's subobject, and the ones it names (an association's
 * subobject, a generic program's subobjects): those are decoded as copies
 * of their own, which a back end may read in place of the array's.  The
 * nesting the API has is one level; past a few the description is
 * refused rather than walked. */
static bool
npt_so_subobject_is_valid(const D3D12_STATE_SUBOBJECT *sub, unsigned depth)
{
   if (depth > 4)
      return false;
   switch (sub->Type) {
   case D3D12_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
      return !sub->pStreamOutput ||
             npt_so_decl_d3d12_is_valid(sub->pStreamOutput);
   case D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION: {
      const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION *assoc =
         sub->pSubobjectToExportsAssociation;
      return !assoc || !assoc->pSubobjectToAssociate ||
             npt_so_subobject_is_valid(assoc->pSubobjectToAssociate,
                                       depth + 1);
   }
   case D3D12_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM: {
      const D3D12_GENERIC_PROGRAM_DESC *prog = sub->pGenericProgram;
      if (!prog || !prog->ppSubobjects)
         return true;
      for (UINT i = 0; i < prog->NumSubobjects; i++) {
         if (prog->ppSubobjects[i] &&
             !npt_so_subobject_is_valid(prog->ppSubobjects[i], depth + 1))
            return false;
      }
      return true;
   }
   default:
      return true;
   }
}

bool
npt_so_decl_state_object_is_valid(const D3D12_STATE_OBJECT_DESC *desc)
{
   if (!desc || !desc->pSubobjects)
      return true;
   for (UINT i = 0; i < desc->NumSubobjects; i++) {
      if (!npt_so_subobject_is_valid(&desc->pSubobjects[i], 0))
         return false;
   }
   return true;
}

HRESULT
npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput *args,
   PFN_ID3D11Device_CreateGeometryShaderWithStreamOutput original)
{
   if (!npt_so_decl_d3d11_is_valid(args->pSODeclaration, args->NumEntries,
                                   args->pBufferStrides, args->NumStrides,
                                   args->RasterizedStream)) {
      npt_log("CreateGeometryShaderWithStreamOutput: an invalid stream-output "
              "declaration is refused");
      if (args->ppGeometryShader)
         *args->ppGeometryShader = NULL;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = original(args->_self, args->pShaderBytecode,
                        args->BytecodeLength, args->pSODeclaration,
                        args->NumEntries, args->pBufferStrides,
                        args->NumStrides, args->RasterizedStream,
                        args->pClassLinkage, args->ppGeometryShader);
   return args->ret;
}

static HRESULT
npt_override_ID3D12PipelineLibrary_LoadGraphicsPipeline(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12PipelineLibrary_LoadGraphicsPipeline *args,
   PFN_ID3D12PipelineLibrary_LoadGraphicsPipeline original)
{
   if (args->pDesc && !npt_so_decl_d3d12_is_valid(&args->pDesc->StreamOutput)) {
      npt_log("LoadGraphicsPipeline: an invalid stream-output declaration "
              "is refused");
      if (args->ppPipelineState)
         *args->ppPipelineState = NULL;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = original(args->_self, args->pName, args->pDesc, args->riid,
                        args->ppPipelineState);
   return args->ret;
}

static HRESULT
npt_override_ID3D12PipelineLibrary1_LoadPipeline(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12PipelineLibrary1_LoadPipeline *args,
   PFN_ID3D12PipelineLibrary1_LoadPipeline original)
{
   if (args->pDesc && !npt_so_decl_stream_is_valid(args->pDesc)) {
      npt_log("LoadPipeline: an invalid stream-output declaration is "
              "refused");
      if (args->ppPipelineState)
         *args->ppPipelineState = NULL;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = original(args->_self, args->pName, args->pDesc, args->riid,
                        args->ppPipelineState);
   return args->ret;
}

struct npt_dispatch_id3d12pipelinelibrary_overrides
   npt_id3d12pipelinelibrary_overrides = {
   .LoadGraphicsPipeline = npt_override_ID3D12PipelineLibrary_LoadGraphicsPipeline,
};

struct npt_dispatch_id3d12pipelinelibrary1_overrides
   npt_id3d12pipelinelibrary1_overrides = {
   .LoadPipeline = npt_override_ID3D12PipelineLibrary1_LoadPipeline,
};

static HRESULT
npt_override_ID3D12Device5_CreateStateObject(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device5_CreateStateObject *args,
   PFN_ID3D12Device5_CreateStateObject original)
{
   if (!npt_so_decl_state_object_is_valid(args->pDesc)) {
      npt_log("CreateStateObject: an invalid stream-output declaration is "
              "refused");
      if (args->ppStateObject)
         *args->ppStateObject = NULL;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = original(args->_self, args->pDesc, args->riid,
                        args->ppStateObject);
   return args->ret;
}

static HRESULT
npt_override_ID3D12Device7_AddToStateObject(
   UNUSED struct npt_dispatch_context *ctx,
   struct npt_command_ID3D12Device7_AddToStateObject *args,
   PFN_ID3D12Device7_AddToStateObject original)
{
   if (!npt_so_decl_state_object_is_valid(args->pAddition)) {
      npt_log("AddToStateObject: an invalid stream-output declaration is "
              "refused");
      if (args->ppNewStateObject)
         *args->ppNewStateObject = NULL;
      args->ret = NPT_E_INVALIDARG;
      return args->ret;
   }
   args->ret = original(args->_self, args->pAddition,
                        args->pStateObjectToGrowFrom, args->riid,
                        args->ppNewStateObject);
   return args->ret;
}

struct npt_dispatch_id3d12device5_overrides npt_id3d12device5_overrides = {
   .CreateStateObject = npt_override_ID3D12Device5_CreateStateObject,
};

struct npt_dispatch_id3d12device7_overrides npt_id3d12device7_overrides = {
   .AddToStateObject = npt_override_ID3D12Device7_AddToStateObject,
};
