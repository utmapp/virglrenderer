/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A Create whose out pointer the guest passed as NULL (object id 0) gives
 * the back end a slot all the same: a back end may store through an out
 * pointer whatever the API allows, as DXMT's CreateBlendState does.  What
 * it stores there is released, nothing is registered, and a call whose
 * out pointers are all optional and all NULL -- one that only validates
 * its arguments -- is answered S_FALSE where the back end said S_OK.  A
 * call whose required out pointer is NULL is answered with the API's error
 * without the back end.  The device-creation functions, which take NULL
 * in every back end, are given it.  The back end here is a stand-in D3D11
 * device and D3D12 device storing through their out pointers unchecked,
 * and stand-in D3D12CreateDevice and CreateDXGIFactory1.
 */

#include "config.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "neptune/npt_context.h"
#include "neptune/npt_library.h"
#include "neptune/npt_renderer.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"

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

/* A COM object whose vtable is ours, with a count of references. */
struct fake {
   void **vtbl;
   int refs;
};

static void *device_vtbl[64], *device12_vtbl[64], *object_vtbl[8];
static struct fake device = { device_vtbl, 1 };
static struct fake device12 = { device12_vtbl, 1 };
/* What every stand-in Create hands out, with a reference for the caller. */
static struct fake object = { object_vtbl, 0 };
static int creates;
/* What every stand-in Create answers. */
static HRESULT create_result;

static ULONG NPT_STDMETHODCALLTYPE
fake_add_ref(void *self)
{
   return (ULONG)++((struct fake *)self)->refs;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   return (ULONG)--((struct fake *)self)->refs;
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   fake_add_ref(self);
   *out = self;
   return NPT_S_OK;
}

/* A Create storing through its out pointer unchecked. */
static HRESULT
hand_out(void **out)
{
   creates++;
   if (NPT_FAILED(create_result)) {
      *out = NULL;
      return create_result;
   }
   fake_add_ref(&object);
   *out = &object;
   return create_result;
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_create_blend_state(void *self, const D3D11_BLEND_DESC *desc, void **out)
{
   (void)self, (void)desc;
   return hand_out(out);
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_create_query_heap(void *self, const D3D12_QUERY_HEAP_DESC *desc,
                       const IID *riid, void **out)
{
   (void)self, (void)desc, (void)riid;
   return hand_out(out);
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_create_fence(void *self, UINT64 value, D3D12_FENCE_FLAGS flags,
                  const IID *riid, void **out)
{
   (void)self, (void)value, (void)flags, (void)riid;
   return hand_out(out);
}

/* Out pointers a stand-in device-creation function was given as NULL. */
static int null_outs;

static HRESULT NPT_STDMETHODCALLTYPE
fake_d3d12_create_device(IUnknown *adapter, D3D_FEATURE_LEVEL level,
                         const IID *riid, void **out)
{
   (void)adapter, (void)level, (void)riid;
   if (!out) {
      creates++;
      null_outs++;
      return create_result;
   }
   return hand_out(out);
}

static HRESULT NPT_STDMETHODCALLTYPE
fake_create_dxgi_factory1(const IID *riid, void **out)
{
   (void)riid;
   return hand_out(out);
}

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

enum {
   DEVICE_ID = 0x100,
   DEVICE12_ID = 0x101,
   OBJECT_ID = 0x200,
   RES_ID = 1,
   RES_SIZE = 4096,
   REPLY_OFF = 1024,
   REPLY_SIZE = 64,
};

struct rig {
   struct npt_context *ctx;
   uint8_t *mem;
};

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

/* The context with the stand-ins registered and its replies at REPLY_OFF
 * in a shared-memory resource. */
static bool
rig_init(struct rig *r)
{
   memset(r, 0, sizeof(*r));
   for (unsigned i = 0; i < 3; i++) {
      void *fn = i == 0   ? (void *)fake_query_interface
                 : i == 1 ? (void *)fake_add_ref
                          : (void *)fake_release;
      device_vtbl[i] = device12_vtbl[i] = object_vtbl[i] = fn;
   }
   device_vtbl[NPT_VTBL_ID3D11Device_CreateBlendState] =
      (void *)fake_create_blend_state;
   device12_vtbl[NPT_VTBL_ID3D12Device_CreateQueryHeap] =
      (void *)fake_create_query_heap;
   device12_vtbl[NPT_VTBL_ID3D12Device_CreateFence] =
      (void *)fake_create_fence;
   object.refs = 0;
   creates = null_outs = 0;
   create_result = NPT_S_OK;

   setenv("NPT_D3D11_LIBRARY_PATH", "/nonexistent/libd3d11.dylib", 1);
   setenv("NPT_D3D12_LIBRARY_PATH", "/nonexistent/libd3d12.dylib", 1);
   setenv("NPT_DXGI_LIBRARY_PATH", "/nonexistent/libdxgi.dylib", 1);
   if (!npt_renderer_init(0, NULL))
      return false;
   struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib)
      return false;
   lib->pfn_D3D12CreateDevice = fake_d3d12_create_device;
   lib->pfn_CreateDXGIFactory1 = fake_create_dxgi_factory1;

   char name[64];
   snprintf(name, sizeof(name), "/npt-null-out-%d", (int)getpid());
   shm_unlink(name);
   const int fd = shm_open(name, O_CREAT | O_RDWR, 0600);
   if (fd < 0)
      return false;
   shm_unlink(name);
   if (ftruncate(fd, RES_SIZE) < 0) {
      close(fd);
      return false;
   }
   r->mem = mmap(NULL, RES_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (r->mem == MAP_FAILED) {
      r->mem = NULL;
      close(fd);
      return false;
   }

   r->ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!r->ctx ||
       !npt_context_import_resource(r->ctx, RES_ID, VIRGL_RESOURCE_FD_SHM, fd,
                                    RES_SIZE))
      return false;
   npt_context_register_object(r->ctx, DEVICE_ID, &device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   npt_context_register_object(r->ctx, DEVICE12_ID, &device12,
                               NPT_OBJECT_TYPE_ID3D12DEVICE);
   return true;
}

static void
rig_fini(struct rig *r)
{
   if (r->ctx)
      npt_context_destroy(r->ctx);
   if (r->mem)
      munmap(r->mem, RES_SIZE);
   npt_renderer_fini();
}

/* The context's next reply goes to REPLY_OFF of the resource. */
static bool
set_reply_stream(struct rig *r)
{
   struct npt_cmd_set_reply_stream cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_CORE, NPT_TRANSPORT_CORE_SET_REPLY_STREAM);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.res_id = RES_ID;
   cmd.offset = REPLY_OFF;
   cmd.size = REPLY_SIZE;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

/* Submit a call owing a reply and return the reply's HRESULT, or a value
 * no stand-in answers when no reply came. */
static HRESULT
call(struct rig *r, uint32_t cmd_type, uint64_t self, const struct body *b)
{
   if (!set_reply_stream(r))
      return (HRESULT)0x7fffffff;
   uint8_t buf[sizeof(struct npt_command_header) + sizeof(b->bytes)];
   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type = cmd_type;
   h.cmd_flags = NPT_CMD_FLAG_REPLY;
   h.object_id = self;
   h.cmd_size = (uint32_t)(sizeof(h) + b->size);
   memcpy(buf, &h, sizeof(h));
   memcpy(buf + sizeof(h), b->bytes, b->size);
   memset(r->mem + REPLY_OFF, 0, REPLY_SIZE);
   if (!npt_context_submit_cmd(r->ctx, buf, h.cmd_size))
      return (HRESULT)0x7fffffff;
   struct npt_reply_header reply;
   memcpy(&reply, r->mem + REPLY_OFF, sizeof(reply));
   if (reply.cmd_type != cmd_type)
      return (HRESULT)0x7fffffff;
   return (HRESULT)reply.cmd_return;
}

/* ID3D11Device::CreateBlendState, the out pointer sent as `id`. */
static HRESULT
create_blend_state(struct rig *r, uint64_t id)
{
   struct body b = { .size = 0 };
   put64(&b, 1); /* pBlendStateDesc present */
   put32(&b, 0); /* AlphaToCoverageEnable */
   put32(&b, 0); /* IndependentBlendEnable */
   put64(&b, 8); /* RenderTarget[8] */
   for (unsigned i = 0; i < 8; i++) {
      put32(&b, 0);                       /* BlendEnable */
      put32(&b, D3D11_BLEND_ONE);         /* SrcBlend */
      put32(&b, D3D11_BLEND_ZERO);        /* DestBlend */
      put32(&b, D3D11_BLEND_OP_ADD);      /* BlendOp */
      put32(&b, D3D11_BLEND_ONE);         /* SrcBlendAlpha */
      put32(&b, D3D11_BLEND_ZERO);        /* DestBlendAlpha */
      put32(&b, D3D11_BLEND_OP_ADD);      /* BlendOpAlpha */
      put32(&b, D3D11_COLOR_WRITE_ENABLE_ALL); /* RenderTargetWriteMask */
   }
   put64(&b, id);
   return call(r,
               NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D11Device,
                            NPT_METHOD_ID3D11Device_CreateBlendState),
               DEVICE_ID, &b);
}

/* ID3D12Device::CreateQueryHeap (optional out pointer). */
static HRESULT
create_query_heap(struct rig *r, uint64_t id)
{
   struct body b = { .size = 0 };
   put64(&b, 1); /* pDesc present */
   put32(&b, D3D12_QUERY_HEAP_TYPE_OCCLUSION);
   put32(&b, 16); /* Count */
   put32(&b, 0);  /* NodeMask */
   put64(&b, 1);  /* riid present */
   put(&b, &NPT_IID_ID3D12QueryHeap, 16);
   put64(&b, id);
   return call(r,
               NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12Device,
                            NPT_METHOD_ID3D12Device_CreateQueryHeap),
               DEVICE12_ID, &b);
}

/* ID3D12Device::CreateFence (required out pointer). */
static HRESULT
create_fence(struct rig *r, uint64_t id)
{
   struct body b = { .size = 0 };
   put64(&b, 0); /* InitialValue */
   put32(&b, D3D12_FENCE_FLAG_NONE);
   put64(&b, 1); /* riid present */
   put(&b, &NPT_IID_ID3D12Fence, 16);
   put64(&b, id);
   return call(r,
               NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12Device,
                            NPT_METHOD_ID3D12Device_CreateFence),
               DEVICE12_ID, &b);
}

/* D3D12CreateDevice on the default adapter. */
static HRESULT
d3d12_create_device(struct rig *r, uint64_t id)
{
   struct body b = { .size = 0 };
   put64(&b, 0); /* pAdapter: the default */
   put32(&b, D3D_FEATURE_LEVEL_11_0);
   put64(&b, 1); /* riid present */
   put(&b, &NPT_IID_ID3D12Device, 16);
   put64(&b, id);
   return call(r, NPT_CMD_TYPE_TOPLEVEL(3, 0), 0, &b);
}

/* CreateDXGIFactory1 (required out pointer). */
static HRESULT
create_dxgi_factory1(struct rig *r, uint64_t id)
{
   struct body b = { .size = 0 };
   put64(&b, 1); /* riid present */
   put(&b, &NPT_IID_IDXGIFactory1, 16);
   put64(&b, id);
   return call(r, NPT_CMD_TYPE_TOPLEVEL(1, 1), 0, &b);
}

static bool
registered(struct rig *r, uint64_t id)
{
   return npt_context_lookup_object(r->ctx, NULL, id,
                                    NPT_OBJECT_TYPE_IUNKNOWN) ==
          &object;
}

/* The case DXMT crashed on: a validation-only CreateBlendState. */
static int
test_d3d11_create_with_null_out_validates(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(create_blend_state(&r, 0) == NPT_S_FALSE);
   EXPECT(creates == 1 && object.refs == 0);
   EXPECT(!r.ctx->cs_fatal_error);

   /* The context goes on, and a wanted object is the guest's. */
   EXPECT(create_blend_state(&r, OBJECT_ID) == NPT_S_OK);
   EXPECT(creates == 2 && object.refs == 1);
   EXPECT(registered(&r, OBJECT_ID));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A failure is the back end's, not turned into S_FALSE. */
static int
test_failed_create_with_null_out_keeps_its_error(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   create_result = NPT_E_INVALIDARG;
   EXPECT(create_blend_state(&r, 0) == NPT_E_INVALIDARG);
   EXPECT(creates == 1 && object.refs == 0);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A riid + void ** Create (D3D12) the same. */
static int
test_d3d12_create_with_null_out_validates(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(create_query_heap(&r, 0) == NPT_S_FALSE);
   EXPECT(creates == 1 && object.refs == 0);
   EXPECT(create_query_heap(&r, OBJECT_ID) == NPT_S_OK);
   EXPECT(object.refs == 1 && registered(&r, OBJECT_ID));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A required out pointer sent as NULL: the call has no use, and is
 * answered with COM's error (DXGI's for a DXGI function) without the back
 * end. */
static int
test_required_out_sent_null_is_refused(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(create_fence(&r, 0) == (HRESULT)0x80004003 /* E_POINTER */);
   EXPECT(create_dxgi_factory1(&r, 0) ==
          (HRESULT)0x887A0001 /* DXGI_ERROR_INVALID_CALL */);
   EXPECT(creates == 0 && object.refs == 0);
   EXPECT(!r.ctx->cs_fatal_error);

   EXPECT(create_fence(&r, OBJECT_ID) == NPT_S_OK);
   EXPECT(creates == 1 && object.refs == 1 && registered(&r, OBJECT_ID));
   rig_fini(&r);
   return 0;
}

/* D3D12CreateDevice without ppDevice tests whether the device could be
 * made: the back end is given NULL, and builds no device. */
static int
test_toplevel_create_with_null_out_validates(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(d3d12_create_device(&r, 0) == NPT_S_FALSE);
   EXPECT(creates == 1 && null_outs == 1 && object.refs == 0);
   EXPECT(d3d12_create_device(&r, OBJECT_ID) == NPT_S_OK);
   EXPECT(object.refs == 1 && registered(&r, OBJECT_ID));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

int
main(void)
{
   fprintf(stderr, "neptune NULL out pointers:\n");
   RUN(test_d3d11_create_with_null_out_validates);
   RUN(test_failed_create_with_null_out_keeps_its_error);
   RUN(test_d3d12_create_with_null_out_validates);
   RUN(test_required_out_sent_null_is_refused);
   RUN(test_toplevel_create_with_null_out_validates);
   fprintf(stderr, "%d/%d passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
