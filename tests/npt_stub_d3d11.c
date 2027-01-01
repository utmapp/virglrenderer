/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A D3D11 back end that stands in for dxvk, for the capset tests: it makes
 * a device at feature level 11_0 which answers no feature query, so the
 * caps probe publishes the level and the workaround flags only.
 */

#include "directx-native/dxn_embedder.h"
#include "directx-native/dxn_version.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"

#define STUB_EXPORT __attribute__((visibility("default")))

uint32_t dxvk_native_abi_version(void);

static ULONG NPT_STDMETHODCALLTYPE
stub_add_ref(void *self)
{
   (void)self;
   return 1;
}

static ULONG NPT_STDMETHODCALLTYPE
stub_release(void *self)
{
   (void)self;
   return 0;
}

static HRESULT NPT_STDMETHODCALLTYPE
stub_check_feature_support(void *self, D3D11_FEATURE feature, void *data,
                           UINT size)
{
   (void)self;
   (void)feature;
   (void)data;
   (void)size;
   return (HRESULT)0x80004005u; /* E_FAIL */
}

static void *stub_vtbl[64];
static struct {
   void **vtbl;
} stub_device = { stub_vtbl };

STUB_EXPORT uint32_t
dxvk_native_abi_version(void)
{
   return DXN_ABI_VERSION;
}

STUB_EXPORT HRESULT NPT_STDMETHODCALLTYPE
D3D11CreateDevice(IDXGIAdapter *pAdapter, D3D_DRIVER_TYPE DriverType,
                  HMODULE Software, UINT Flags,
                  const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
                  UINT SDKVersion, ID3D11Device **ppDevice,
                  D3D_FEATURE_LEVEL *pFeatureLevel,
                  ID3D11DeviceContext **ppImmediateContext)
{
   (void)pAdapter;
   (void)DriverType;
   (void)Software;
   (void)Flags;
   (void)pFeatureLevels;
   (void)FeatureLevels;
   (void)SDKVersion;

   stub_vtbl[NPT_IUNKNOWN_VTBL_ADDREF] = (void *)stub_add_ref;
   stub_vtbl[NPT_IUNKNOWN_VTBL_RELEASE] = (void *)stub_release;
   stub_vtbl[NPT_VTBL_ID3D11Device_CheckFeatureSupport] =
      (void *)stub_check_feature_support;

   if (ppDevice)
      *ppDevice = (ID3D11Device *)&stub_device;
   if (pFeatureLevel)
      *pFeatureLevel = D3D_FEATURE_LEVEL_11_0;
   if (ppImmediateContext)
      *ppImmediateContext = NULL;
   return 0;
}
