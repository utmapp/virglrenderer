/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The D3D capabilities a host publishes with its capset.
 *
 * A guest driver answers its runtime's capability queries before the
 * runtime lets it have a device.  The answers are the back end's, so they
 * are taken here, once, from devices made for the purpose, and handed to
 * the guest with the capset: the API's own structure for each query, as
 * the back end filled it.
 */

#include "npt_caps.h"

#include <string.h>

#include "npt_com.h"
#include "npt_common.h"
#include "npt_library.h"

#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_transport.h"

struct caps_list {
   uint8_t *out;
   size_t max;
   size_t size;
};

static void
caps_put(struct caps_list *l, uint16_t api, uint16_t feature,
         const void *data, uint32_t size)
{
   const size_t padded = ((size_t)size + 3u) & ~(size_t)3u;
   const struct npt_capset_d3d_entry e = {
      .api = api,
      .feature = feature,
      .size = size,
   };
   if (l->max - l->size < sizeof(e) + padded) {
      npt_log("caps: no room for api %u feature %u (%u bytes)", api, feature,
              size);
      return;
   }
   memcpy(l->out + l->size, &e, sizeof(e));
   memcpy(l->out + l->size + sizeof(e), data, size);
   memset(l->out + l->size + sizeof(e) + size, 0, padded - size);
   l->size += sizeof(e) + padded;
}

static void
caps_put_u32(struct caps_list *l, uint16_t api, uint16_t feature,
             uint32_t value)
{
   caps_put(l, api, feature, &value, sizeof(value));
}

static void
caps_d3d11(const struct npt_d3d_library *lib, struct caps_list *l)
{
   if (!lib->pfn_D3D11CreateDevice)
      return;

   static const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
   };
   ID3D11Device *dev = NULL;
   ID3D11DeviceContext *ctx = NULL;
   D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
   const HRESULT hr = lib->pfn_D3D11CreateDevice(
      NULL, D3D_DRIVER_TYPE_HARDWARE, 0, 0, levels,
      sizeof(levels) / sizeof(levels[0]), D3D11_SDK_VERSION, &dev, &level,
      &ctx);
   if (ctx)
      npt_com_release(ctx);
   if (NPT_FAILED(hr) || !dev) {
      npt_log("caps: no D3D11 device (0x%08x)", (unsigned)hr);
      if (dev)
         npt_com_release(dev);
      return;
   }

   const uint16_t api = NPT_CAPSET_D3D_API_D3D11;
   caps_put_u32(l, api, NPT_CAPSET_D3D_FEATURE_LEVEL, (uint32_t)level);
   caps_put_u32(l, api, NPT_CAPSET_D3D_WORKAROUND_FLAGS,
                lib->workaround_flags);

   PFN_ID3D11Device_CheckFeatureSupport check = NPT_COM_VTBL_FUNC(
      PFN_ID3D11Device_CheckFeatureSupport, npt_com_vtable(dev),
      NPT_VTBL_ID3D11Device_CheckFeatureSupport);
   unsigned have = 0;
#define QUERY(feature, type)                                                 \
   do {                                                                      \
      type data;                                                             \
      memset(&data, 0, sizeof(data));                                        \
      if (NPT_SUCCEEDED(check(dev, feature, &data, sizeof(data)))) {         \
         caps_put(l, api, (uint16_t)(feature), &data, sizeof(data));         \
         have++;                                                             \
      }                                                                      \
   } while (0)
   QUERY(D3D11_FEATURE_THREADING, D3D11_FEATURE_DATA_THREADING);
   QUERY(D3D11_FEATURE_DOUBLES, D3D11_FEATURE_DATA_DOUBLES);
   QUERY(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS,
         D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS);
   QUERY(D3D11_FEATURE_D3D11_OPTIONS, D3D11_FEATURE_DATA_D3D11_OPTIONS);
   QUERY(D3D11_FEATURE_ARCHITECTURE_INFO,
         D3D11_FEATURE_DATA_ARCHITECTURE_INFO);
   QUERY(D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT,
         D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT);
   QUERY(D3D11_FEATURE_D3D11_OPTIONS1, D3D11_FEATURE_DATA_D3D11_OPTIONS1);
   QUERY(D3D11_FEATURE_D3D11_OPTIONS2, D3D11_FEATURE_DATA_D3D11_OPTIONS2);
   QUERY(D3D11_FEATURE_D3D11_OPTIONS3, D3D11_FEATURE_DATA_D3D11_OPTIONS3);
   QUERY(D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT,
         D3D11_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT);
   QUERY(D3D11_FEATURE_SHADER_CACHE, D3D11_FEATURE_DATA_SHADER_CACHE);
#undef QUERY
   npt_log("caps: D3D11 level 0x%x, %u features", (unsigned)level, have);
   npt_com_release(dev);
}

/* Whether the back end creates a row-major texture on a CPU-visible
 * heap: only its own answer counts, and it is asked by making one. */
static bool
caps_d3d12_row_major(void *dev)
{
   D3D12_HEAP_PROPERTIES props;
   memset(&props, 0, sizeof(props));
   props.Type = D3D12_HEAP_TYPE_CUSTOM;
   props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
   props.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;

   D3D12_RESOURCE_DESC desc;
   memset(&desc, 0, sizeof(desc));
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = 1;
   desc.Height = 1;
   desc.DepthOrArraySize = 1;
   desc.MipLevels = 1;
   desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.SampleDesc.Count = 1;
   desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

   PFN_ID3D12Device_CreateCommittedResource create = NPT_COM_VTBL_FUNC(
      PFN_ID3D12Device_CreateCommittedResource, npt_com_vtable(dev),
      NPT_VTBL_ID3D12Device_CreateCommittedResource);
   void *res = NULL;
   const HRESULT hr =
      create(dev, &props, D3D12_HEAP_FLAG_NONE, &desc,
             D3D12_RESOURCE_STATE_COMMON, NULL, &NPT_IID_ID3D12Resource, &res);
   if (res)
      npt_com_release(res);
   return NPT_SUCCEEDED(hr) && res;
}

static void
caps_d3d12(const struct npt_d3d_library *lib, struct caps_list *l)
{
   /* A back end the capset offers no D3D12 for (DXMT) has nothing to
    * answer for it, and a device would only cost the probe its time. */
   uint32_t want11, want12;
   npt_capset_backends(&want11, &want12);
   if (!lib->pfn_D3D12CreateDevice ||
       want12 == (uint32_t)NPT_BACKEND_UNKNOWN)
      return;

   void *dev = NULL;
   const HRESULT hr = lib->pfn_D3D12CreateDevice(
      NULL, D3D_FEATURE_LEVEL_11_0, &NPT_IID_ID3D12Device, &dev);
   if (NPT_FAILED(hr) || !dev) {
      npt_log("caps: no D3D12 device (0x%08x)", (unsigned)hr);
      return;
   }

   const uint16_t api = NPT_CAPSET_D3D_API_D3D12;
   PFN_ID3D12Device_CheckFeatureSupport check = NPT_COM_VTBL_FUNC(
      PFN_ID3D12Device_CheckFeatureSupport, npt_com_vtable(dev),
      NPT_VTBL_ID3D12Device_CheckFeatureSupport);
   unsigned have = 0;
#define QUERY(feature, type)                                                 \
   do {                                                                      \
      type data;                                                             \
      memset(&data, 0, sizeof(data));                                        \
      if (NPT_SUCCEEDED(check(dev, feature, &data, sizeof(data)))) {         \
         caps_put(l, api, (uint16_t)(feature), &data, sizeof(data));         \
         have++;                                                             \
      }                                                                      \
   } while (0)
   QUERY(D3D12_FEATURE_D3D12_OPTIONS, D3D12_FEATURE_DATA_D3D12_OPTIONS);
   QUERY(D3D12_FEATURE_ARCHITECTURE1, D3D12_FEATURE_DATA_ARCHITECTURE1);
   QUERY(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT,
         D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS1, D3D12_FEATURE_DATA_D3D12_OPTIONS1);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS2, D3D12_FEATURE_DATA_D3D12_OPTIONS2);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS3, D3D12_FEATURE_DATA_D3D12_OPTIONS3);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS4, D3D12_FEATURE_DATA_D3D12_OPTIONS4);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS5, D3D12_FEATURE_DATA_D3D12_OPTIONS5);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS6, D3D12_FEATURE_DATA_D3D12_OPTIONS6);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS7, D3D12_FEATURE_DATA_D3D12_OPTIONS7);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS9, D3D12_FEATURE_DATA_D3D12_OPTIONS9);
   QUERY(D3D12_FEATURE_D3D12_OPTIONS11, D3D12_FEATURE_DATA_D3D12_OPTIONS11);
#undef QUERY

   /* The global realtime priority is answered per queue type. */
   {
      static const D3D12_COMMAND_LIST_TYPE types[] = {
         D3D12_COMMAND_LIST_TYPE_DIRECT,
         D3D12_COMMAND_LIST_TYPE_COMPUTE,
         D3D12_COMMAND_LIST_TYPE_COPY,
      };
      uint32_t mask = 0;
      bool answered = false;
      for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
         D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY q;
         memset(&q, 0, sizeof(q));
         q.CommandListType = types[i];
         q.Priority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
         if (NPT_SUCCEEDED(check(dev, D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &q,
                                 sizeof(q)))) {
            answered = true;
            if (q.PriorityForTypeIsSupported)
               mask |= 1u << (unsigned)types[i];
         }
      }
      if (answered)
         caps_put_u32(l, api, NPT_CAPSET_D3D_REALTIME_QUEUE_TYPES, mask);
   }

   /* "Ask high, get told what you may have": a model the back end does not
    * know is an error, so the newest it answers for is asked downwards. */
   {
      static const unsigned asks[] = { 0x69, 0x68, 0x67, 0x66, 0x65, 0x64,
                                       0x63, 0x62, 0x61, 0x60, 0x51 };
      for (unsigned i = 0; i < sizeof(asks) / sizeof(asks[0]); i++) {
         D3D12_FEATURE_DATA_SHADER_MODEL sm;
         memset(&sm, 0, sizeof(sm));
         sm.HighestShaderModel = (D3D_SHADER_MODEL)asks[i];
         if (NPT_SUCCEEDED(check(dev, D3D12_FEATURE_SHADER_MODEL, &sm,
                                 sizeof(sm)))) {
            caps_put_u32(l, api, NPT_CAPSET_D3D_HIGHEST_SHADER_MODEL,
                         (uint32_t)sm.HighestShaderModel);
            break;
         }
      }
   }

   caps_put_u32(l, api, NPT_CAPSET_D3D_ROW_MAJOR_ON_CPU_HEAP,
                caps_d3d12_row_major(dev) ? 1u : 0u);
   caps_put_u32(l, api, NPT_CAPSET_D3D_WORKAROUND_FLAGS,
                lib->workaround_flags);

   npt_log("caps: D3D12, %u features", have);
   npt_com_release(dev);
}

size_t
npt_caps_probe(const struct npt_d3d_library *lib, void *out, size_t max)
{
   struct caps_list l = { .out = out, .max = max, .size = 0 };
   caps_d3d11(lib, &l);
   caps_d3d12(lib, &l);
   return l.size;
}
