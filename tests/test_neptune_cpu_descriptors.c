/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A D3D12 CPU descriptor handle is an address in the host process the
 * back end writes or reads descriptors through, so the host passes one on
 * only when it lies inside a live descriptor heap of the type the call
 * names, at a descriptor boundary, with every descriptor the call reaches
 * from it.  Any other is refused like an unknown object id: the call is
 * dropped, or the stream fails when it owes a reply.  The back end here
 * is a stand-in device, descriptor heap and command list; the heap's
 * descriptors are a static array, and each stand-in call records whether
 * a handle it was given fell outside the heaps, or inside one whose last
 * reference is gone.
 */

#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "neptune/npt_context.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"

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

enum {
   INCREMENT = 32,
   RTV_COUNT = 8,
   CBV_COUNT = 4,
   /* More render target heaps than a decoder caches. */
   EXTRA_HEAPS = 6,
};

/* A COM object whose vtable is ours; a heap also has its description,
 * and is freed when its count of references reaches 0. */
struct fake {
   void **vtbl;
   D3D12_DESCRIPTOR_HEAP_DESC desc;
   uint8_t *mem;
   int releases;
   int refs;
};

static uint8_t rtv_mem[RTV_COUNT * INCREMENT];
static uint8_t cbv_mem[CBV_COUNT * INCREMENT];
static uint8_t extra_mem[EXTRA_HEAPS][RTV_COUNT * INCREMENT];

static void *device_vtbl[64], *heap_vtbl[16], *list_vtbl[128];
static struct fake device = { device_vtbl };
static struct fake rtv_heap = { heap_vtbl, .mem = rtv_mem };
static struct fake cbv_heap = { heap_vtbl, .mem = cbv_mem };
/* Render target heaps made with NodeMask 1 + their index. */
static struct fake extra_heap[EXTRA_HEAPS];
static struct fake list = { list_vtbl };

/* The heap whose descriptors [ptr, ptr + count) are, if any. */
static struct fake *
heap_of(SIZE_T ptr, uint64_t count)
{
   const uintptr_t p = (uintptr_t)ptr;
   const uint64_t bytes = count * INCREMENT;
   struct fake *all[2 + EXTRA_HEAPS] = { &rtv_heap, &cbv_heap };
   for (unsigned i = 0; i < EXTRA_HEAPS; i++)
      all[2 + i] = &extra_heap[i];
   for (unsigned i = 0; i < 2 + EXTRA_HEAPS; i++) {
      const uintptr_t m = (uintptr_t)all[i]->mem;
      const size_t size =
         all[i] == &cbv_heap ? sizeof(cbv_mem) : sizeof(rtv_mem);
      if (p >= m && p - m < size && bytes <= size - (p - m))
         return all[i];
   }
   return NULL;
}

/* What reached the back end. */
static int backend_calls;
/* A handle the back end was given outside every heap. */
static int stray_handles;
/* Descriptors the back end wrote into a heap already freed. */
static int freed_writes;
/* Run inside the stand-in CreateRenderTargetView, before it writes: what
 * another ring does meanwhile. */
static void (*during_create_rtv)(void);
/* The same, inside the stand-in CopyDescriptors. */
static void (*during_copy)(void);

enum {
   DEVICE_ID = 0x100,
   LIST_ID = 0x101,
   RTV_HEAP_ID = 0x102,
   CBV_HEAP_ID = 0x103,
};

static bool
in_heap(SIZE_T ptr, uint64_t count)
{
   return heap_of(ptr, count) != NULL;
}

/* A back end writes the descriptors -- here only where it may. */
static void
touch(D3D12_CPU_DESCRIPTOR_HANDLE h, uint64_t count)
{
   backend_calls++;
   const struct fake *heap = heap_of(h.ptr, count);
   if (!heap) {
      stray_handles++;
      return;
   }
   if (heap->refs <= 0)
      freed_writes++;
   memset((void *)(uintptr_t)h.ptr, 0xab, count * INCREMENT);
}

static ULONG NPT_STDMETHODCALLTYPE
fake_add_ref(void *self)
{
   return (ULONG)++((struct fake *)self)->refs;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   struct fake *f = self;
   f->releases++;
   return (ULONG)--f->refs;
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   fake_add_ref(self);
   *out = self;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_create_descriptor_heap(void *self, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                            const IID *riid, void **out)
{
   (void)self, (void)riid;
   struct fake *heap =
      desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? &rtv_heap : &cbv_heap;
   if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && desc->NodeMask &&
       desc->NodeMask <= EXTRA_HEAPS) {
      heap = &extra_heap[desc->NodeMask - 1];
      heap->vtbl = heap_vtbl;
      heap->mem = extra_mem[desc->NodeMask - 1];
   }
   heap->desc = *desc;
   heap->refs = 1;
   *out = heap;
   return NPT_S_OK;
}

static UINT NPT_STDMETHODCALLTYPE
fake_increment(void *self, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   (void)self, (void)type;
   return INCREMENT;
}

static D3D12_DESCRIPTOR_HEAP_DESC *NPT_STDMETHODCALLTYPE
fake_heap_desc(void *self, D3D12_DESCRIPTOR_HEAP_DESC *ret)
{
   *ret = ((struct fake *)self)->desc;
   return ret;
}

static D3D12_CPU_DESCRIPTOR_HANDLE *NPT_STDMETHODCALLTYPE
fake_heap_start(void *self, D3D12_CPU_DESCRIPTOR_HANDLE *ret)
{
   ret->ptr = (SIZE_T)(uintptr_t)((struct fake *)self)->mem;
   return ret;
}

static void NPT_STDMETHODCALLTYPE
fake_create_rtv(void *self, void *resource, const void *desc,
                D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
   (void)self, (void)resource, (void)desc;
   if (during_create_rtv)
      during_create_rtv();
   touch(dest, 1);
}

static void NPT_STDMETHODCALLTYPE
fake_copy_simple(void *self, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                 D3D12_CPU_DESCRIPTOR_HANDLE src,
                 D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   (void)self, (void)type;
   touch(src, n);
   backend_calls--;
   touch(dst, n);
}

static void NPT_STDMETHODCALLTYPE
fake_copy(void *self, UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst,
          const UINT *dst_sizes, UINT nsrc,
          const D3D12_CPU_DESCRIPTOR_HANDLE *src, const UINT *src_sizes,
          D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   (void)self, (void)type;
   if (during_copy)
      during_copy();
   for (UINT i = 0; i < ndst; i++) {
      touch(dst[i], dst_sizes ? dst_sizes[i] : 1);
      backend_calls--;
   }
   for (UINT i = 0; i < nsrc; i++) {
      touch(src[i], src_sizes ? src_sizes[i] : 1);
      backend_calls--;
   }
   backend_calls++;
}

static void NPT_STDMETHODCALLTYPE
fake_om_set_render_targets(void *self, UINT n,
                           const D3D12_CPU_DESCRIPTOR_HANDLE *rts,
                           BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *ds)
{
   (void)self;
   backend_calls++;
   /* The back end reads the render targets' descriptors. */
   for (UINT i = 0; i < (single ? (n ? 1u : 0u) : n); i++) {
      if (!rts || !in_heap(rts[i].ptr, single ? n : 1))
         stray_handles++;
   }
   if (ds && !in_heap(ds->ptr, 1))
      stray_handles++;
}

static void NPT_STDMETHODCALLTYPE
fake_clear_rtv(void *self, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
               const FLOAT *color, UINT nrects, const D3D12_RECT *rects)
{
   (void)self, (void)color, (void)nrects, (void)rects;
   backend_calls++;
   if (!in_heap(rtv.ptr, 1))
      stray_handles++;
}

static void NPT_STDMETHODCALLTYPE
fake_begin_render_pass(void *self, UINT n,
                       const D3D12_RENDER_PASS_RENDER_TARGET_DESC *rts,
                       const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *ds,
                       D3D12_RENDER_PASS_FLAGS flags)
{
   (void)self, (void)ds, (void)flags;
   backend_calls++;
   for (UINT i = 0; i < n; i++) {
      if (!rts || !in_heap(rts[i].cpuDescriptor.ptr, 1))
         stray_handles++;
   }
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

/* A command body, written as the guest encoder lays it out. */
struct body {
   uint8_t bytes[512];
   size_t size;
};

static void
put(struct body *b, const void *v, size_t n)
{
   memcpy(b->bytes + b->size, v, n);
   b->size += n;
}

static void
put32(struct body *b, uint32_t v)
{
   put(b, &v, 4);
}

static void
put64(struct body *b, uint64_t v)
{
   put(b, &v, 8);
}

static bool
submit(struct npt_context *ctx, uint32_t iface, uint32_t method,
       uint64_t self, uint32_t flags, const struct body *b)
{
   uint8_t buf[sizeof(struct npt_command_header) + sizeof(b->bytes)];
   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type = NPT_CMD_TYPE(255, iface, method);
   h.cmd_flags = flags;
   h.object_id = self;
   h.cmd_size = (uint32_t)(sizeof(h) + b->size);
   memcpy(buf, &h, sizeof(h));
   memcpy(buf + sizeof(h), b->bytes, b->size);
   return npt_context_submit_cmd(ctx, buf, h.cmd_size);
}

static bool
create_heap_node(struct npt_context *ctx, D3D12_DESCRIPTOR_HEAP_TYPE type,
                 uint32_t count, uint64_t id, const GUID *riid,
                 uint32_t node_mask)
{
   struct body b = { .size = 0 };
   put64(&b, 1); /* pDescriptorHeapDesc present */
   put32(&b, (uint32_t)type);
   put32(&b, count);
   put32(&b, 0); /* Flags */
   put32(&b, node_mask);
   put64(&b, 1); /* riid present */
   put(&b, riid, 16);
   put64(&b, id);
   return submit(ctx, NPT_IFACE_ID_ID3D12Device,
                 NPT_METHOD_ID3D12Device_CreateDescriptorHeap, DEVICE_ID, 0,
                 &b);
}

static bool
create_heap_as(struct npt_context *ctx, D3D12_DESCRIPTOR_HEAP_TYPE type,
               uint32_t count, uint64_t id, const GUID *riid)
{
   return create_heap_node(ctx, type, count, id, riid, 0);
}

static bool
create_heap(struct npt_context *ctx, D3D12_DESCRIPTOR_HEAP_TYPE type,
            uint32_t count, uint64_t id)
{
   return create_heap_as(ctx, type, count, id, &NPT_IID_ID3D12DescriptorHeap);
}

static struct npt_context *
make_context(void)
{
   device_vtbl[0] = heap_vtbl[0] = list_vtbl[0] = (void *)fake_query_interface;
   device_vtbl[1] = heap_vtbl[1] = list_vtbl[1] = (void *)fake_add_ref;
   device_vtbl[2] = heap_vtbl[2] = list_vtbl[2] = (void *)fake_release;
   device_vtbl[NPT_VTBL_ID3D12Device_CreateDescriptorHeap] =
      (void *)fake_create_descriptor_heap;
   device_vtbl[NPT_VTBL_ID3D12Device_GetDescriptorHandleIncrementSize] =
      (void *)fake_increment;
   device_vtbl[NPT_VTBL_ID3D12Device_CreateRenderTargetView] =
      (void *)fake_create_rtv;
   device_vtbl[NPT_VTBL_ID3D12Device_CopyDescriptorsSimple] =
      (void *)fake_copy_simple;
   device_vtbl[NPT_VTBL_ID3D12Device_CopyDescriptors] = (void *)fake_copy;
   heap_vtbl[NPT_VTBL_ID3D12DescriptorHeap_GetDesc] = (void *)fake_heap_desc;
   heap_vtbl[NPT_VTBL_ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart] =
      (void *)fake_heap_start;
   list_vtbl[NPT_VTBL_ID3D12GraphicsCommandList_OMSetRenderTargets] =
      (void *)fake_om_set_render_targets;
   list_vtbl[NPT_VTBL_ID3D12GraphicsCommandList_ClearRenderTargetView] =
      (void *)fake_clear_rtv;
   list_vtbl[NPT_VTBL_ID3D12GraphicsCommandList4_BeginRenderPass] =
      (void *)fake_begin_render_pass;
   backend_calls = stray_handles = freed_writes = 0;
   during_create_rtv = during_copy = NULL;

   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!ctx)
      return NULL;
   npt_context_register_object(ctx, DEVICE_ID, &device,
                               NPT_OBJECT_TYPE_ID3D12DEVICE);
   npt_context_register_object(ctx, LIST_ID, &list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST4);
   if (!create_heap(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT,
                    RTV_HEAP_ID) ||
       !create_heap(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, CBV_COUNT,
                    CBV_HEAP_ID) ||
       ctx->cs_fatal_error) {
      npt_context_destroy(ctx);
      return NULL;
   }
   return ctx;
}

static uint64_t
rtv(uint64_t index)
{
   return (uint64_t)(uintptr_t)rtv_mem + index * INCREMENT;
}

static uint64_t
cbv(uint64_t index)
{
   return (uint64_t)(uintptr_t)cbv_mem + index * INCREMENT;
}

static bool
create_rtv(struct npt_context *ctx, uint64_t dest, uint32_t flags)
{
   struct body b = { .size = 0 };
   put64(&b, 0); /* pResource: none */
   put64(&b, 0); /* pDesc: absent */
   put64(&b, dest);
   return submit(ctx, NPT_IFACE_ID_ID3D12Device,
                 NPT_METHOD_ID3D12Device_CreateRenderTargetView, DEVICE_ID,
                 flags, &b);
}

/* CreateRenderTargetView reaches the back end with a handle inside the
 * render target heap; a handle of 0, one between descriptors, one past
 * the heap's end or one in a heap of another type is dropped, and the
 * context goes on. */
static int
test_create_view_needs_a_live_heap_of_its_type(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_rtv(ctx, rtv(0), 0));
   EXPECT(create_rtv(ctx, rtv(RTV_COUNT - 1), 0));
   EXPECT(backend_calls == 2);

   EXPECT(create_rtv(ctx, 0, 0));
   EXPECT(create_rtv(ctx, rtv(1) + 8, 0));
   EXPECT(create_rtv(ctx, rtv(RTV_COUNT), 0));
   EXPECT(create_rtv(ctx, rtv(0) - INCREMENT, 0));
   EXPECT(create_rtv(ctx, cbv(0), 0));
   EXPECT(create_rtv(ctx, 0xdead0000ull, 0));
   EXPECT(backend_calls == 2 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);

   EXPECT(create_rtv(ctx, rtv(3), 0));
   EXPECT(backend_calls == 3 && stray_handles == 0);
   npt_context_destroy(ctx);
   return 0;
}

static int
test_refused_handle_owing_a_reply_is_fatal(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_rtv(ctx, 0, NPT_CMD_FLAG_REPLY));
   EXPECT(backend_calls == 0);
   EXPECT(ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static bool
copy_simple(struct npt_context *ctx, uint32_t n, uint64_t dst, uint64_t src)
{
   struct body b = { .size = 0 };
   put32(&b, n);
   put64(&b, dst);
   put64(&b, src);
   put32(&b, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   return submit(ctx, NPT_IFACE_ID_ID3D12Device,
                 NPT_METHOD_ID3D12Device_CopyDescriptorsSimple, DEVICE_ID, 0,
                 &b);
}

/* Every descriptor a range reaches lies in the heap. */
static int
test_copy_simple_range_stays_in_its_heap(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(copy_simple(ctx, 4, rtv(0), rtv(4)));
   EXPECT(backend_calls == 1);
   EXPECT(copy_simple(ctx, 5, rtv(0), rtv(4)));
   EXPECT(copy_simple(ctx, 2, rtv(7), rtv(0)));
   EXPECT(copy_simple(ctx, 0x40000000u, rtv(0), rtv(0)));
   EXPECT(backend_calls == 1 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static bool
copy(struct npt_context *ctx, uint32_t ndst, const uint64_t *dst,
     const uint32_t *dst_sizes, uint32_t nsrc, const uint64_t *src,
     const uint32_t *src_sizes)
{
   struct body b = { .size = 0 };
   put32(&b, ndst);
   put64(&b, ndst);
   for (uint32_t i = 0; i < ndst; i++)
      put64(&b, dst[i]);
   put64(&b, dst_sizes ? ndst : 0);
   for (uint32_t i = 0; dst_sizes && i < ndst; i++)
      put32(&b, dst_sizes[i]);
   put32(&b, nsrc);
   put64(&b, nsrc);
   for (uint32_t i = 0; i < nsrc; i++)
      put64(&b, src[i]);
   put64(&b, src_sizes ? nsrc : 0);
   for (uint32_t i = 0; src_sizes && i < nsrc; i++)
      put32(&b, src_sizes[i]);
   put32(&b, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   return submit(ctx, NPT_IFACE_ID_ID3D12Device,
                 NPT_METHOD_ID3D12Device_CopyDescriptors, DEVICE_ID, 0, &b);
}

/* Each range, sized or of one descriptor, stays in its heap, and both
 * sides copy as many descriptors. */
static int
test_copy_ranges_stay_in_their_heaps(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint64_t dst[2] = { rtv(0), rtv(6) };
   const uint32_t dst_sizes[2] = { 3, 2 };
   const uint64_t src[1] = { rtv(3) };
   const uint32_t src_sizes[1] = { 5 };
   EXPECT(copy(ctx, 2, dst, dst_sizes, 1, src, src_sizes));
   EXPECT(backend_calls == 1);
   /* Ranges of one descriptor each. */
   const uint64_t one[2] = { rtv(1), rtv(2) };
   EXPECT(copy(ctx, 2, one, NULL, 2, dst, NULL));
   EXPECT(backend_calls == 2);

   const uint32_t too_long[2] = { 3, 3 };
   const uint32_t six[1] = { 6 };
   EXPECT(copy(ctx, 2, dst, too_long, 1, src, six));
   const uint32_t short_src[1] = { 4 };
   EXPECT(copy(ctx, 2, dst, dst_sizes, 1, src, short_src));
   const uint64_t stray[1] = { 0 };
   EXPECT(copy(ctx, 1, one, NULL, 1, stray, NULL));
   EXPECT(backend_calls == 2 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static bool
om_set(struct npt_context *ctx, uint32_t n, const uint64_t *rts,
       uint32_t nrts, BOOL single, const uint64_t *ds)
{
   struct body b = { .size = 0 };
   put32(&b, n);
   put64(&b, rts ? (nrts ? nrts : NPT_COUNTED_POINTER_PRESENT_ZERO) : 0);
   for (uint32_t i = 0; rts && i < nrts; i++)
      put64(&b, rts[i]);
   put32(&b, (uint32_t)single);
   put64(&b, ds ? 1 : 0);
   if (ds)
      put64(&b, *ds);
   return submit(ctx, NPT_IFACE_ID_ID3D12GraphicsCommandList,
                 NPT_METHOD_ID3D12GraphicsCommandList_OMSetRenderTargets,
                 LIST_ID, 0, &b);
}

/* Render targets, one range when RTsSingleHandleToDescriptorRange, and
 * the depth stencil handle must all lie in heaps of their types; an
 * absent render target array with a nonzero count is refused too. */
static int
test_om_set_render_targets(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint64_t two[2] = { rtv(0), rtv(5) };
   EXPECT(om_set(ctx, 2, two, 2, FALSE, NULL));
   const uint64_t range = rtv(5);
   EXPECT(om_set(ctx, 3, &range, 1, TRUE, NULL));
   EXPECT(om_set(ctx, 0, NULL, 0, FALSE, NULL));
   EXPECT(backend_calls == 3);

   EXPECT(om_set(ctx, 4, &range, 1, TRUE, NULL));
   const uint64_t bad[2] = { rtv(0), 0 };
   EXPECT(om_set(ctx, 2, bad, 2, FALSE, NULL));
   EXPECT(om_set(ctx, 2, NULL, 0, FALSE, NULL));
   /* No depth stencil heap exists: any depth stencil handle is refused,
    * a render target one too. */
   EXPECT(om_set(ctx, 0, NULL, 0, FALSE, &range));
   EXPECT(backend_calls == 3 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static bool
begin_render_pass(struct npt_context *ctx, uint64_t rt)
{
   struct body b = { .size = 0 };
   put32(&b, 1);
   put64(&b, 1);
   put64(&b, rt); /* cpuDescriptor */
   put32(&b, D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE);
   put32(&b, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE);
   put64(&b, 0); /* pDepthStencil: absent */
   put32(&b, 0); /* Flags */
   return submit(ctx, NPT_IFACE_ID_ID3D12GraphicsCommandList4,
                 NPT_METHOD_ID3D12GraphicsCommandList4_BeginRenderPass,
                 LIST_ID, 0, &b);
}

/* A handle inside a structure, the render pass's render target, is
 * checked as a parameter is. */
static int
test_render_pass_descriptor_is_checked(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(begin_render_pass(ctx, rtv(2)));
   EXPECT(backend_calls == 1);
   EXPECT(begin_render_pass(ctx, cbv(2)));
   EXPECT(begin_render_pass(ctx, 0));
   EXPECT(backend_calls == 1 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static bool
clear_rtv(struct npt_context *ctx, uint64_t h)
{
   struct body b = { .size = 0 };
   const float color[4] = { 0 };
   put64(&b, h);
   put64(&b, 4);
   put(&b, color, sizeof(color));
   put32(&b, 0); /* NumRects */
   put64(&b, 0); /* pRects: absent */
   return submit(ctx, NPT_IFACE_ID_ID3D12GraphicsCommandList,
                 NPT_METHOD_ID3D12GraphicsCommandList_ClearRenderTargetView,
                 LIST_ID, 0, &b);
}

/* Once the guest releases a heap, its handles are refused, though the
 * decoder had them cached; the heap goes after it stops taking them. */
static int
test_released_heap_takes_no_handles(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(clear_rtv(ctx, rtv(1)));
   EXPECT(create_rtv(ctx, rtv(2), 0));
   EXPECT(backend_calls == 2);

   const int releases = rtv_heap.releases;
   npt_context_release_object(ctx, RTV_HEAP_ID);
   EXPECT(rtv_heap.releases == releases + 1);
   EXPECT(clear_rtv(ctx, rtv(1)));
   EXPECT(create_rtv(ctx, rtv(2), 0));
   EXPECT(backend_calls == 2 && stray_handles == 0);
   EXPECT(!ctx->cs_fatal_error);

   /* A heap made again at the same address takes them again. */
   EXPECT(create_heap(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT,
                      RTV_HEAP_ID + 0x10));
   EXPECT(create_rtv(ctx, rtv(2), 0));
   EXPECT(backend_calls == 3 && stray_handles == 0);
   npt_context_destroy(ctx);
   return 0;
}

/* A heap made under an id the guest still holds for another object is
 * released as the context goes fatal; its range goes with it, so no handle
 * a ring was already decoding reaches the freed descriptors. */
static int
test_heap_under_a_held_id_leaves_no_range(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint32_t heaps = ctx->descriptor_heaps.count;
   EXPECT(create_heap_node(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT,
                           DEVICE_ID, &NPT_IID_ID3D12DescriptorHeap, 2));
   EXPECT(ctx->cs_fatal_error);
   EXPECT(extra_heap[1].refs == 0);
   EXPECT(ctx->descriptor_heaps.count == heaps);
   npt_context_destroy(ctx);
   return 0;
}

/* A heap made as an interface it derives from, or as one the IID table
 * does not know, is a heap all the same: its handles go with its last
 * registration. */
static int
test_heap_made_as_a_base_interface_is_forgotten(void)
{
   static const GUID unknown_iid = { 0x01234567, 0x89ab, 0xcdef,
                                     { 1, 2, 3, 4, 5, 6, 7, 8 } };
   const GUID *riids[] = { &NPT_IID_ID3D12Pageable, &NPT_IID_ID3D12Object,
                           &NPT_IID_IUnknown, &unknown_iid };
   for (unsigned i = 0; i < sizeof(riids) / sizeof(riids[0]); i++) {
      struct npt_context *ctx = make_context();
      EXPECT(ctx);
      npt_context_release_object(ctx, RTV_HEAP_ID);
      EXPECT(create_heap_as(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT,
                            RTV_HEAP_ID + 0x10, riids[i]));
      EXPECT(create_rtv(ctx, rtv(2), 0));
      EXPECT(backend_calls == 1);
      npt_context_release_object(ctx, RTV_HEAP_ID + 0x10);
      EXPECT(create_rtv(ctx, rtv(2), 0));
      EXPECT(backend_calls == 1 && stray_handles == 0 && freed_writes == 0);
      /* The decoder's cached copy went with that command. */
      EXPECT(rtv_heap.refs == 0);
      EXPECT(!ctx->cs_fatal_error);
      npt_context_destroy(ctx);
   }
   return 0;
}

static struct npt_context *other_ring_ctx;

/* Another ring decodes the guest's final release of the render target
 * heap. */
static void
release_rtv_heap(void)
{
   during_create_rtv = NULL;
   npt_context_release_object(other_ring_ctx, RTV_HEAP_ID);
}

/* Another ring can release a heap's last registration after a handle into
 * it was checked and before the call reaches the back end: the heap lives
 * until that call returns, and goes then.  Through the check's lookup of
 * the heap, and through the decoder's cached copy of it. */
static int
test_heap_released_during_a_call_outlives_it(void)
{
   for (int cached = 0; cached < 2; cached++) {
      struct npt_context *ctx = make_context();
      EXPECT(ctx);
      EXPECT(rtv_heap.refs == 1);
      if (cached) {
         EXPECT(create_rtv(ctx, rtv(0), 0));
         EXPECT(backend_calls == 1);
      }
      const int calls = backend_calls;
      other_ring_ctx = ctx;
      during_create_rtv = release_rtv_heap;
      EXPECT(create_rtv(ctx, rtv(1), 0));
      EXPECT(!during_create_rtv);
      EXPECT(backend_calls == calls + 1 && stray_handles == 0);
      EXPECT(freed_writes == 0);
      /* Gone once the call is, and its handles with it. */
      EXPECT(rtv_heap.refs == 0);
      EXPECT(create_rtv(ctx, rtv(1), 0));
      EXPECT(backend_calls == calls + 1 && freed_writes == 0);
      EXPECT(!ctx->cs_fatal_error);
      npt_context_destroy(ctx);
   }
   return 0;
}

/* The decoder keeps no released heap alive past its next command, and
 * what it cached goes with the context. */
static int
test_decoder_keeps_no_heap_alive(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_rtv(ctx, rtv(0), 0));
   EXPECT(clear_rtv(ctx, rtv(1)));
   EXPECT(backend_calls == 2);
   npt_context_release_object(ctx, CBV_HEAP_ID);
   EXPECT(cbv_heap.refs == 0);
   /* The render target heap is cached.  The release moved the generation,
    * so the next command takes it afresh and lets go of the stale copy. */
   EXPECT(rtv_heap.refs == 2);
   EXPECT(create_rtv(ctx, rtv(2), 0));
   EXPECT(rtv_heap.refs == 2);
   npt_context_destroy(ctx);
   /* The guest never released it: only the context's own reference is
    * left. */
   EXPECT(rtv_heap.refs == 1);
   return 0;
}

enum { EXTRA_HEAP_ID = 0x200 };

static uint64_t
extra_rtv(unsigned heap, uint64_t index)
{
   return (uint64_t)(uintptr_t)extra_mem[heap] + index * INCREMENT;
}

static bool
create_extra_heaps(struct npt_context *ctx)
{
   for (unsigned i = 0; i < EXTRA_HEAPS; i++) {
      if (!create_heap_node(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT,
                            EXTRA_HEAP_ID + i, &NPT_IID_ID3D12DescriptorHeap,
                            1 + i) ||
          extra_heap[i].refs != 1)
         return false;
   }
   return true;
}

/* CreateDescriptorHeap with its out pointer passed as NULL (id 0) makes
 * no heap, and no range takes handles: a heap made and released as the
 * call returns would leave its range to descriptors already freed. */
static int
test_heap_for_a_null_out_pointer_takes_no_handles(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint32_t heaps = ctx->descriptor_heaps.count;
   EXPECT(create_heap_node(ctx, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RTV_COUNT, 0,
                           &NPT_IID_ID3D12DescriptorHeap, 1));
   EXPECT(extra_heap[0].refs == 0);
   EXPECT(ctx->descriptor_heaps.count == heaps);
   EXPECT(!ctx->cs_fatal_error);
   EXPECT(create_rtv(ctx, extra_rtv(0, 0), 0));
   EXPECT(backend_calls == 0 && freed_writes == 0);
   npt_context_destroy(ctx);
   return 0;
}

/* Handles into more heaps than the decoder caches: each heap pushed out
 * of the cache is let go of once the command that pushed it out returns,
 * and the context's teardown lets go of the rest. */
static int
test_heaps_pushed_out_of_the_cache_are_let_go(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_extra_heaps(ctx));
   for (unsigned i = 0; i < EXTRA_HEAPS; i++) {
      EXPECT(create_rtv(ctx, extra_rtv(i, 1), 0));
      for (unsigned j = 0; j <= i; j++) {
         const bool cached = i - j < NPT_CS_DESC_HEAP_CACHE_SIZE;
         EXPECT(extra_heap[j].refs == (cached ? 2 : 1));
      }
   }
   EXPECT(backend_calls == EXTRA_HEAPS && stray_handles == 0);
   npt_context_destroy(ctx);
   for (unsigned i = 0; i < EXTRA_HEAPS; i++)
      EXPECT(extra_heap[i].refs == 1);
   return 0;
}

static struct npt_context *copy_ctx;

static void
release_first_extra_heap(void)
{
   during_copy = NULL;
   npt_context_release_object(copy_ctx, EXTRA_HEAP_ID);
}

/* One call whose handles span more heaps than the decoder caches pushes
 * out heaps it has checked handles in; the first is released by another
 * ring during the call, and lives until the call returns. */
static int
test_heap_pushed_out_mid_command_outlives_the_call(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_extra_heaps(ctx));
   uint64_t dst[EXTRA_HEAPS];
   for (unsigned i = 0; i < EXTRA_HEAPS; i++)
      dst[i] = extra_rtv(i, 0);
   const uint64_t src[1] = { rtv(0) };
   const uint32_t src_sizes[1] = { EXTRA_HEAPS };
   copy_ctx = ctx;
   during_copy = release_first_extra_heap;
   EXPECT(copy(ctx, EXTRA_HEAPS, dst, NULL, 1, src, src_sizes));
   EXPECT(!during_copy);
   EXPECT(backend_calls == 1 && stray_handles == 0 && freed_writes == 0);
   EXPECT(extra_heap[0].refs == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   for (unsigned i = 1; i < EXTRA_HEAPS; i++)
      EXPECT(extra_heap[i].refs == 1);
   return 0;
}

/* The guest's release of a heap the decoder has cached reaches the
 * decoder as a command of its own (COM_RELEASE), and the decoder lets go
 * of the heap with it. */
static int
test_com_release_lets_go_of_a_cached_heap(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   EXPECT(create_rtv(ctx, rtv(0), 0));
   EXPECT(rtv_heap.refs == 2);
   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                       NPT_TRANSPORT_COM_RELEASE);
   h.object_id = RTV_HEAP_ID;
   h.cmd_size = sizeof(h);
   EXPECT(npt_context_submit_cmd(ctx, &h, sizeof(h)));
   EXPECT(rtv_heap.refs == 0);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

int
main(void)
{
   fprintf(stderr, "test_neptune_cpu_descriptors:\n");
   RUN(test_create_view_needs_a_live_heap_of_its_type);
   RUN(test_refused_handle_owing_a_reply_is_fatal);
   RUN(test_copy_simple_range_stays_in_its_heap);
   RUN(test_copy_ranges_stay_in_their_heaps);
   RUN(test_om_set_render_targets);
   RUN(test_render_pass_descriptor_is_checked);
   RUN(test_released_heap_takes_no_handles);
   RUN(test_heap_released_during_a_call_outlives_it);
   RUN(test_decoder_keeps_no_heap_alive);
   RUN(test_heap_made_as_a_base_interface_is_forgotten);
   RUN(test_heap_under_a_held_id_leaves_no_range);
   RUN(test_heap_for_a_null_out_pointer_takes_no_handles);
   RUN(test_heaps_pushed_out_of_the_cache_are_let_go);
   RUN(test_heap_pushed_out_mid_command_outlives_the_call);
   RUN(test_com_release_lets_go_of_a_cached_heap);
   fprintf(stderr, "%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
