/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The host calls a method of a guest-named object straight through its
 * vtable in RESOURCE_UPDATE, MAP/UNMAP and SHARED_OPEN_RES.  It may only
 * do so on an object registered as the interface which owns the slot (or
 * one derived from it): an object known only as IUnknown, or of another
 * interface, has some other method there.  The objects here are stand-ins
 * whose every method past IUnknown counts its calls.
 */

#include "config.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "neptune/npt_context.h"
#include "neptune/npt_profile.h"
#include "neptune/npt_resource.h"
#include "neptune/npt_shared.h"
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

/* Calls of any method past IUnknown, on any stand-in. */
static int slot_calls;

static HRESULT NPT_STDMETHODCALLTYPE
fake_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   *out = self;
   return NPT_S_OK;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_add_ref(void *self)
{
   (void)self;
   return 1;
}

static ULONG NPT_STDMETHODCALLTYPE
fake_release(void *self)
{
   (void)self;
   return 1;
}

/* Stands in for every other method: the stand-ins are only ever called
 * with arguments this ignores, and it returns 0 (S_OK, or no value). */
static uintptr_t NPT_STDMETHODCALLTYPE
fake_slot(void)
{
   slot_calls++;
   return 0;
}

struct fake {
   void **vtbl;
};

static void *vtbl[128];
/* Distinct objects, each its own identity. */
static struct fake objects[4] = { { vtbl }, { vtbl }, { vtbl }, { vtbl } };

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

/* SHARED_ID is the same memory as a shared texture's export, which is
 * of the fd type the host's library backs one with (NPT_SHARED_FD_TYPE:
 * a dma-buf on Linux). */
enum {
   SHM_ID = 1,
   SHARED_ID = 2,
   SHM_SIZE = 4096,
};

static struct npt_context *
make_context(void)
{
   vtbl[0] = (void *)fake_query_interface;
   vtbl[1] = (void *)fake_add_ref;
   vtbl[2] = (void *)fake_release;
   for (unsigned i = 3; i < sizeof(vtbl) / sizeof(vtbl[0]); i++)
      vtbl[i] = (void *)fake_slot;
   slot_calls = 0;

   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!ctx)
      return NULL;

   char name[64];
   snprintf(name, sizeof(name), "/npt-slot-types-%d", (int)getpid());
   shm_unlink(name);
   const int fd = shm_open(name, O_CREAT | O_RDWR, 0600);
   shm_unlink(name);
   if (fd < 0 || ftruncate(fd, SHM_SIZE) < 0 ||
       !npt_context_import_resource(ctx, SHM_ID, VIRGL_RESOURCE_FD_SHM, fd,
                                    SHM_SIZE) ||
       !npt_context_import_resource(ctx, SHARED_ID, NPT_SHARED_FD_TYPE,
                                    dup(fd), SHM_SIZE)) {
      npt_context_destroy(ctx);
      return NULL;
   }
   return ctx;
}

static void
update(struct npt_context *ctx, uint64_t id)
{
   static const uint8_t payload[16];
   npt_resource_update(ctx, 0, id, 0, 16, 16, sizeof(payload), false, 0, 0,
                       0, 0, 0, 0, payload);
}

static HRESULT
map12(struct npt_context *ctx, uint64_t id)
{
   uint32_t row, depth, size, cookie;
   return npt_resource_map(ctx, 0, id, 0, NPT_MAP_ACCESS_WRITE, 0, SHM_ID,
                           NPT_MAP_RANGE_NULL, NPT_MAP_RANGE_NULL, 16, 0, 0,
                           0, &row, &depth, &size, &cookie);
}

static HRESULT
open_shared(struct npt_context *ctx, uint64_t device_id)
{
   struct npt_cmd_shared_open_res cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.mint_object_id = 0x900;
   cmd.res_id = SHARED_ID;
   cmd.width = cmd.height = cmd.mip_levels = cmd.array_size = 1;
   cmd.sample_count = 1;
   cmd.export_info.plane_count = 1;
   return npt_shared_open_res(ctx, device_id, &cmd);
}

/* RESOURCE_UPDATE calls ID3D12Resource's Map/WriteToSubresource/Unmap or
 * ID3D11DeviceChild::GetDevice on the resource. */
static int
test_update(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   npt_context_register_object(ctx, 0x10, &objects[0],
                               NPT_OBJECT_TYPE_IUNKNOWN);
   npt_context_register_object(ctx, 0x11, &objects[1],
                               NPT_OBJECT_TYPE_ID3D12FENCE);
   npt_context_register_object(ctx, 0x12, &objects[2],
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   npt_context_register_object(ctx, 0x13, &objects[3],
                               NPT_OBJECT_TYPE_ID3D11TEXTURE2D);

   update(ctx, 0x10); /* known only as IUnknown */
   EXPECT(slot_calls == 0);
   update(ctx, 0x11); /* of another interface */
   EXPECT(slot_calls == 0);
   update(ctx, 0x12);
   EXPECT(slot_calls > 0);
   slot_calls = 0;
   update(ctx, 0x13);
   EXPECT(slot_calls > 0);
   npt_context_destroy(ctx);
   return 0;
}

/* MAP with no context calls ID3D12Resource::Map on the resource. */
static int
test_map(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   npt_context_register_object(ctx, 0x10, &objects[0],
                               NPT_OBJECT_TYPE_IUNKNOWN);
   npt_context_register_object(ctx, 0x11, &objects[1],
                               NPT_OBJECT_TYPE_ID3D11TEXTURE2D);
   npt_context_register_object(ctx, 0x12, &objects[2],
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   /* The same object, also known as IUnknown under another id. */
   npt_context_register_object(ctx, 0x14, &objects[2],
                               NPT_OBJECT_TYPE_IUNKNOWN);

   EXPECT(map12(ctx, 0x10) == NPT_E_INVALIDARG);
   EXPECT(map12(ctx, 0x11) == NPT_E_INVALIDARG);
   EXPECT(slot_calls == 0);
   map12(ctx, 0x12);
   EXPECT(slot_calls == 1);
   /* The IUnknown id of an object registered as a D3D12 resource maps it
    * as one. */
   map12(ctx, 0x14);
   EXPECT(slot_calls == 2);
   npt_context_destroy(ctx);
   return 0;
}

/* SHARED_OPEN_RES calls ID3D11Device::OpenSharedResource or
 * ID3D12Device::OpenSharedHandle on the device. */
static int
test_open_shared(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   npt_context_register_object(ctx, 0x10, &objects[0],
                               NPT_OBJECT_TYPE_IUNKNOWN);
   npt_context_register_object(ctx, 0x11, &objects[1],
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   npt_context_register_object(ctx, 0x12, &objects[2],
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   npt_context_register_object(ctx, 0x13, &objects[3],
                               NPT_OBJECT_TYPE_ID3D12DEVICE);

   EXPECT(open_shared(ctx, 0x10) == NPT_E_INVALIDARG);
   EXPECT(open_shared(ctx, 0x11) == NPT_E_INVALIDARG);
   EXPECT(slot_calls == 0);
   /* The stand-in opens nothing: the call is made and fails. */
   EXPECT(open_shared(ctx, 0x12) == NPT_E_FAIL);
   EXPECT(slot_calls == 1);
   EXPECT(open_shared(ctx, 0x13) == NPT_E_FAIL);
   EXPECT(slot_calls == 2);
   npt_context_destroy(ctx);
   return 0;
}

int
main(void)
{
   /* What the renderer sets up before it makes a context. */
   npt_profile_init();

   RUN(test_update);
   RUN(test_map);
   RUN(test_open_shared);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
