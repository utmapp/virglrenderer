/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NEPTUNE_HW_H
#define NEPTUNE_HW_H

#include <stdint.h>

struct virgl_renderer_capset_neptune {
   uint32_t wire_format_version;
   /* VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_* bits.  Guests predating the
    * field ignore it; hosts predating it zero the whole struct, so a
    * clear bit always means "not supported". */
   uint32_t caps_flags;
   /* VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_*: the D3D implementation
    * behind each API.  0 means unknown. */
   uint32_t backend_d3d11;
   uint32_t backend_d3d12;
   /* The bytes of the list of D3D capabilities which follows this
    * structure in the capset: npt_capset_d3d_entry, in the transport header
    * of the Neptune protocol.  The capset is always the size of the
    * structure and the room kept for the list.  0: no list. */
   uint32_t d3d_caps_size;
   uint32_t pad[10]; /* reserved for future use */
};

/* Which implementation serves an API.  A guest keys what it does for one
 * back end's sake on these, and treats unknown as any of them. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_UNKNOWN      0u
#define VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_D3DMETAL     1u
#define VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_DXMT         2u
#define VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_DXVK         3u
#define VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_VKD3D_PROTON 4u

/* The host has a D3D12 backend, so D3D12CreateDevice can succeed.  A
 * clear bit means the guest must fail device creation locally rather
 * than discover it through a failed wire call. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12 (1u << 0)

/* Adapter-scope capabilities that differ by host backend; the guest
 * D3D11 UMD folds them into its own cap answers.  TBDR is Metal on Apple
 * silicon either way, but D3DMetal presents itself as immediate-mode. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_TBDR                        (1u << 1)
/* Bit 2 is reserved. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_EXTENDED_RESOURCE_SHARING   (1u << 3)
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_MAP_DEFAULT_BUFFERS         (1u << 4)
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_SHADER_CACHE                (1u << 5)

/* The D3D12 backend consumes DXIL containers directly (SM 6.x).  Set for
 * D3DMetal (Metal Shader Converter's native input is DXIL) and
 * vkd3d-proton (dxil-spirv); clear for DXMT, whose shader front end parses
 * DXBC only.  A guest offers D3D12 only to a host with it. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL                        (1u << 6)

/* The D3D11 backend can take a guest shared-memory blob as the storage
 * of a DYNAMIC buffer (RESOURCE_BIND_D3D11_BUFFER_SHMEM), so a guest Map
 * writes the bytes the GPU reads with no host copy. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_EXTERNAL_BUFFERS      (1u << 7)

/* The D3D11 backend rasterizes at a rasterizer state's ForcedSampleCount
 * with single-sample targets (target-independent rasterization), so the
 * guest passes the count through and may offer feature level 11.1 without
 * the NPT_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR patch.  A guest which sees
 * neither that workaround bit nor this one offers 11.0. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_TIR                   (1u << 8)
/* A gate wait (npt_cmd_gate_wait) takes an ID3D11Fence as well as an
 * ID3D12Fence. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_GATE_D3D11                  (1u << 9)
/* The host takes a ring submission (NPT_TRANSPORT_RING_SUBMIT) and retires
 * the fences of the timelines below the event rings in the order they
 * came. */
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_RING_SUBMIT                 (1u << 10)

#endif /* NEPTUNE_HW_H */
