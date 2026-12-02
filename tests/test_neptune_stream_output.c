/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A stream-output declaration with a gap (an entry without SemanticName)
 * is refused before a back end sees it, on every path a guest can send
 * one; a declaration without a gap reaches the back end.  The back end
 * here is a stand-in which counts its calls.
 */

#include "config.h"

#include <stdalign.h>
#include <stdio.h>
#include <string.h>

#include "neptune/npt_overrides.h"
#include "neptune/neptune-protocol/npt_protocol_host_id3d11device.h"
#include "neptune/neptune-protocol/npt_protocol_host_id3d12device.h"
#include "neptune/neptune-protocol/npt_protocol_host_id3d12pipelinelibrary.h"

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

static int backend_calls;

static HRESULT NPT_STDMETHODCALLTYPE
backend_gs(void *self, const void *bc, SIZE_T len,
           const D3D11_SO_DECLARATION_ENTRY *decl, UINT n, const UINT *strides,
           UINT nstrides, UINT rasterized, ID3D11ClassLinkage *linkage,
           ID3D11GeometryShader **out)
{
   (void)self, (void)bc, (void)len, (void)decl, (void)n, (void)strides;
   (void)nstrides, (void)rasterized, (void)linkage, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_graphics(void *self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                 const IID *riid, void **out)
{
   (void)self, (void)desc, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_stream(void *self, const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
               const IID *riid, void **out)
{
   (void)self, (void)desc, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_load_graphics(void *self, const WCHAR *name,
                      const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
                      const IID *riid, void **out)
{
   (void)self, (void)name, (void)desc, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_load_stream(void *self, const WCHAR *name,
                    const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                    const IID *riid, void **out)
{
   (void)self, (void)name, (void)desc, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_state_object(void *self, const D3D12_STATE_OBJECT_DESC *desc,
                     const IID *riid, void **out)
{
   (void)self, (void)desc, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
backend_add_to_state_object(void *self, const D3D12_STATE_OBJECT_DESC *desc,
                            ID3D12StateObject *grow_from, const IID *riid,
                            void **out)
{
   (void)self, (void)desc, (void)grow_from, (void)riid, (void)out;
   backend_calls++;
   return NPT_S_OK;
}

/* Two entries; the second is a gap when `gap`. */
static void
d3d11_decl(D3D11_SO_DECLARATION_ENTRY decl[2], bool gap)
{
   memset(decl, 0, 2 * sizeof(*decl));
   decl[0].SemanticName = (const CHAR *)"SV_Position";
   decl[0].ComponentCount = 4;
   decl[1].SemanticName = gap ? NULL : (const CHAR *)"TEXCOORD";
   decl[1].ComponentCount = 2;
}

static void
d3d12_decl(D3D12_SO_DECLARATION_ENTRY decl[2], bool gap)
{
   memset(decl, 0, 2 * sizeof(*decl));
   decl[0].SemanticName = (const CHAR *)"SV_Position";
   decl[0].ComponentCount = 4;
   decl[1].SemanticName = gap ? NULL : (const CHAR *)"TEXCOORD";
   decl[1].ComponentCount = 2;
}

static int
test_d3d11_geometry_shader(void)
{
   for (int gap = 0; gap < 2; gap++) {
      D3D11_SO_DECLARATION_ENTRY decl[2];
      d3d11_decl(decl, gap);
      ID3D11GeometryShader *gs = (ID3D11GeometryShader *)(uintptr_t)1;
      struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput
         args = { .pSODeclaration = decl, .NumEntries = 2,
                  .ppGeometryShader = &gs };
      backend_calls = 0;
      const HRESULT hr =
         npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
            NULL, &args, backend_gs);
      if (gap) {
         EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !gs);
      } else {
         EXPECT(hr == NPT_S_OK && backend_calls == 1);
      }
   }
   /* Entries counted but none sent. */
   struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput args = {
      .NumEntries = 1,
   };
   backend_calls = 0;
   EXPECT(npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
             NULL, &args, backend_gs) == NPT_E_INVALIDARG);
   EXPECT(backend_calls == 0);
   return 0;
}

static int
test_d3d12_graphics_pipeline(void)
{
   for (int gap = 0; gap < 2; gap++) {
      D3D12_SO_DECLARATION_ENTRY decl[2];
      d3d12_decl(decl, gap);
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
      memset(&desc, 0, sizeof(desc));
      desc.StreamOutput.pSODeclaration = decl;
      desc.StreamOutput.NumEntries = 2;
      void *pso = (void *)(uintptr_t)1;

      /* No guest id: the Create runs inline rather than as a job. */
      struct npt_command_ID3D12Device_CreateGraphicsPipelineState args = {
         .pDesc = &desc, .ppPipelineState = &pso,
      };
      backend_calls = 0;
      HRESULT hr = npt_override_ID3D12Device_CreateGraphicsPipelineState(
         NULL, &args, backend_graphics);
      if (gap)
         EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !pso);
      else
         EXPECT(hr == NPT_S_OK && backend_calls == 1);

      pso = (void *)(uintptr_t)1;
      struct npt_command_ID3D12PipelineLibrary_LoadGraphicsPipeline load = {
         .pDesc = &desc, .ppPipelineState = &pso,
      };
      backend_calls = 0;
      hr = npt_id3d12pipelinelibrary_overrides.LoadGraphicsPipeline(
         NULL, &load, backend_load_graphics);
      if (gap)
         EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !pso);
      else
         EXPECT(hr == NPT_S_OK && backend_calls == 1);
   }
   return 0;
}

static int
test_d3d12_pipeline_stream(void)
{
   for (int gap = 0; gap < 2; gap++) {
      D3D12_SO_DECLARATION_ENTRY decl[2];
      d3d12_decl(decl, gap);
      struct {
         alignas(void *) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
         D3D12_STREAM_OUTPUT_DESC so;
      } stream;
      memset(&stream, 0, sizeof(stream));
      stream.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT;
      stream.so.pSODeclaration = decl;
      stream.so.NumEntries = 2;
      const D3D12_PIPELINE_STATE_STREAM_DESC desc = {
         .SizeInBytes = sizeof(stream),
         .pPipelineStateSubobjectStream = &stream,
      };
      void *pso = (void *)(uintptr_t)1;

      struct npt_command_ID3D12Device2_CreatePipelineState args = {
         .pDesc = &desc, .ppPipelineState = &pso,
      };
      backend_calls = 0;
      HRESULT hr = npt_id3d12device2_overrides.CreatePipelineState(
         NULL, &args, backend_stream);
      if (gap)
         EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !pso);
      else
         EXPECT(hr == NPT_S_OK && backend_calls == 1);

      pso = (void *)(uintptr_t)1;
      struct npt_command_ID3D12PipelineLibrary1_LoadPipeline load = {
         .pDesc = &desc, .ppPipelineState = &pso,
      };
      backend_calls = 0;
      hr = npt_id3d12pipelinelibrary1_overrides.LoadPipeline(
         NULL, &load, backend_load_stream);
      if (gap)
         EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !pso);
      else
         EXPECT(hr == NPT_S_OK && backend_calls == 1);
   }
   return 0;
}

/* A state object carries stream output as a subobject of its own, or as
 * the subobject an association names: a gap in either is refused, on
 * CreateStateObject and on AddToStateObject. */
static int
test_d3d12_state_object(void)
{
   for (int gap = 0; gap < 2; gap++) {
      for (int nested = 0; nested < 2; nested++) {
         D3D12_SO_DECLARATION_ENTRY decl[2];
         d3d12_decl(decl, gap);
         D3D12_STREAM_OUTPUT_DESC so;
         memset(&so, 0, sizeof(so));
         so.pSODeclaration = decl;
         so.NumEntries = 2;
         D3D12_STATE_SUBOBJECT so_sub;
         memset(&so_sub, 0, sizeof(so_sub));
         so_sub.Type = D3D12_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT;
         so_sub.pStreamOutput = &so;
         D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc;
         memset(&assoc, 0, sizeof(assoc));
         assoc.pSubobjectToAssociate = &so_sub;
         D3D12_STATE_SUBOBJECT assoc_sub;
         memset(&assoc_sub, 0, sizeof(assoc_sub));
         assoc_sub.Type =
            D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION;
         assoc_sub.pSubobjectToExportsAssociation = &assoc;
         const D3D12_STATE_OBJECT_DESC desc = {
            .Type = D3D12_STATE_OBJECT_TYPE_EXECUTABLE,
            .NumSubobjects = 1,
            .pSubobjects = nested ? &assoc_sub : &so_sub,
         };

         void *obj = (void *)(uintptr_t)1;
         struct npt_command_ID3D12Device5_CreateStateObject create = {
            .pDesc = &desc, .ppStateObject = &obj,
         };
         backend_calls = 0;
         HRESULT hr = npt_id3d12device5_overrides.CreateStateObject(
            NULL, &create, backend_state_object);
         if (gap)
            EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !obj);
         else
            EXPECT(hr == NPT_S_OK && backend_calls == 1);

         obj = (void *)(uintptr_t)1;
         struct npt_command_ID3D12Device7_AddToStateObject add = {
            .pAddition = &desc, .ppNewStateObject = &obj,
         };
         backend_calls = 0;
         hr = npt_id3d12device7_overrides.AddToStateObject(
            NULL, &add, backend_add_to_state_object);
         if (gap)
            EXPECT(hr == NPT_E_INVALIDARG && backend_calls == 0 && !obj);
         else
            EXPECT(hr == NPT_S_OK && backend_calls == 1);
      }
   }
   return 0;
}

/* Declarations a back end would index its tables out of range with, or
 * walk counts it was not given: each is refused, on the D3D11 and the
 * D3D12 path. */
static int
test_out_of_range(void)
{
   static const UINT strides[4] = { 16, 16, 16, 16 };
   static const struct {
      const char *what;
      UINT stream, slot, start, count;
      const UINT *strides;
      UINT num_strides, rasterized;
   } cases[] = {
      { "a stream past the last", 4, 0, 0, 4, strides, 1, 0 },
      { "an output slot past the last", 0, 4, 0, 4, strides, 1, 0 },
      { "components past a register", 0, 0, 2, 3, strides, 1, 0 },
      { "strides counted but none sent", 0, 0, 0, 4, NULL, 1, 0 },
      { "more strides than slots", 0, 0, 0, 4, strides, 5, 0 },
      { "a rasterized stream past the last", 0, 0, 0, 4, strides, 1, 4 },
   };
   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      D3D11_SO_DECLARATION_ENTRY decl11 = {
         .Stream = cases[i].stream, .SemanticName = (const CHAR *)"POS",
         .StartComponent = (BYTE)cases[i].start,
         .ComponentCount = (BYTE)cases[i].count,
         .OutputSlot = (BYTE)cases[i].slot,
      };
      ID3D11GeometryShader *gs = (ID3D11GeometryShader *)(uintptr_t)1;
      struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput
         args = { .pSODeclaration = &decl11, .NumEntries = 1,
                  .pBufferStrides = cases[i].strides,
                  .NumStrides = cases[i].num_strides,
                  .RasterizedStream = cases[i].rasterized,
                  .ppGeometryShader = &gs };
      backend_calls = 0;
      if (npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
             NULL, &args, backend_gs) != NPT_E_INVALIDARG ||
          backend_calls) {
         fprintf(stderr, "    D3D11: %s was taken\n", cases[i].what);
         return 1;
      }

      D3D12_SO_DECLARATION_ENTRY decl12 = {
         .Stream = cases[i].stream, .SemanticName = (const CHAR *)"POS",
         .StartComponent = (BYTE)cases[i].start,
         .ComponentCount = (BYTE)cases[i].count,
         .OutputSlot = (BYTE)cases[i].slot,
      };
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
      memset(&desc, 0, sizeof(desc));
      desc.StreamOutput.pSODeclaration = &decl12;
      desc.StreamOutput.NumEntries = 1;
      desc.StreamOutput.pBufferStrides = cases[i].strides;
      desc.StreamOutput.NumStrides = cases[i].num_strides;
      desc.StreamOutput.RasterizedStream = cases[i].rasterized;
      void *pso = (void *)(uintptr_t)1;
      struct npt_command_ID3D12Device_CreateGraphicsPipelineState args12 = {
         .pDesc = &desc, .ppPipelineState = &pso,
      };
      backend_calls = 0;
      if (npt_override_ID3D12Device_CreateGraphicsPipelineState(
             NULL, &args12, backend_graphics) != NPT_E_INVALIDARG ||
          backend_calls) {
         fprintf(stderr, "    D3D12: %s was taken\n", cases[i].what);
         return 1;
      }
   }

   /* In range at every bound: taken. */
   D3D11_SO_DECLARATION_ENTRY ok = {
      .Stream = 3, .SemanticName = (const CHAR *)"POS",
      .StartComponent = 1, .ComponentCount = 3, .OutputSlot = 3,
   };
   ID3D11GeometryShader *gs = (ID3D11GeometryShader *)(uintptr_t)1;
   struct npt_command_ID3D11Device_CreateGeometryShaderWithStreamOutput args = {
      .pSODeclaration = &ok, .NumEntries = 1, .pBufferStrides = strides,
      .NumStrides = 4, .RasterizedStream = D3D11_SO_NO_RASTERIZED_STREAM,
      .ppGeometryShader = &gs,
   };
   backend_calls = 0;
   EXPECT(npt_override_ID3D11Device_CreateGeometryShaderWithStreamOutput(
             NULL, &args, backend_gs) == NPT_S_OK);
   EXPECT(backend_calls == 1);
   return 0;
}

int
main(void)
{
   RUN(test_d3d11_geometry_shader);
   RUN(test_d3d12_graphics_pipeline);
   RUN(test_d3d12_pipeline_stream);
   RUN(test_out_of_range);
   RUN(test_d3d12_state_object);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
