/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * An object argument the API requires, sent as id 0, does not reach the
 * back end as NULL: the call is dropped (or the stream fails, when the
 * call owes a reply), as for an id the context does not know.  An
 * optional one still reaches it as NULL.  The back end here is a stand-in
 * command list which counts its calls.
 */

#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "neptune/npt_context.h"
#include "neptune/npt_profile.h"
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

/* A COM object whose vtable is ours. */
struct fake {
   void **vtbl;
};

static int copy_calls, clear_calls;
static void *copy_dst, *clear_pso;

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

static void NPT_STDMETHODCALLTYPE
fake_copy_resource(void *self, void *dst, void *src)
{
   (void)self, (void)src;
   copy_calls++;
   copy_dst = dst;
}

static void NPT_STDMETHODCALLTYPE
fake_clear_state(void *self, void *pso)
{
   (void)self;
   clear_calls++;
   clear_pso = pso;
}

static void *vtbl[64];
static struct fake list = { vtbl }, resource = { vtbl };

enum {
   LIST_ID = 0x100,
   RESOURCE_ID = 0x101,
};

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id, (void)ring_idx, (void)fence_id;
}

static struct npt_context *
make_context(void)
{
   vtbl[0] = (void *)fake_query_interface;
   vtbl[1] = (void *)fake_add_ref;
   vtbl[2] = (void *)fake_release;
   vtbl[NPT_VTBL_ID3D12GraphicsCommandList_CopyResource] =
      (void *)fake_copy_resource;
   vtbl[NPT_VTBL_ID3D12GraphicsCommandList_ClearState] =
      (void *)fake_clear_state;
   copy_calls = clear_calls = 0;
   copy_dst = clear_pso = NULL;

   struct npt_context *ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!ctx)
      return NULL;
   npt_context_register_object(ctx, LIST_ID, &list,
                               NPT_OBJECT_TYPE_ID3D12GRAPHICSCOMMANDLIST);
   npt_context_register_object(ctx, RESOURCE_ID, &resource,
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   return ctx;
}

/* A call on object `self` with `count` object ids as its arguments. */
static bool
call_on(struct npt_context *ctx, uint64_t self, uint32_t method,
        uint32_t flags, const uint64_t *ids, unsigned count)
{
   uint8_t buf[sizeof(struct npt_command_header) + 4 * sizeof(uint64_t)];
   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type =
      NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12GraphicsCommandList, method);
   h.cmd_flags = flags;
   h.object_id = self;
   h.cmd_size = (uint32_t)(sizeof(h) + count * sizeof(uint64_t));
   memcpy(buf, &h, sizeof(h));
   memcpy(buf + sizeof(h), ids, count * sizeof(uint64_t));
   return npt_context_submit_cmd(ctx, buf, h.cmd_size);
}

/* A call on the command list. */
static bool
call(struct npt_context *ctx, uint32_t method, uint32_t flags,
     const uint64_t *ids, unsigned count)
{
   return call_on(ctx, LIST_ID, method, flags, ids, count);
}

static int
test_required_argument_zero_is_dropped(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);

   const uint64_t both[2] = { RESOURCE_ID, RESOURCE_ID };
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
               both, 2));
   EXPECT(copy_calls == 1 && copy_dst == &resource);

   const uint64_t no_dst[2] = { 0, RESOURCE_ID };
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
               no_dst, 2));
   EXPECT(copy_calls == 1);
   EXPECT(!ctx->cs_fatal_error);

   /* The context goes on: the next call is the back end's again. */
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
               both, 2));
   EXPECT(copy_calls == 2);
   npt_context_destroy(ctx);
   return 0;
}

static int
test_required_argument_zero_owing_a_reply_is_fatal(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint64_t no_dst[2] = { 0, RESOURCE_ID };
   /* Fatal, though the submit succeeds: the render server keeps the
    * context, so the guest's fences on it still retire. */
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_CopyResource,
               NPT_CMD_FLAG_REPLY, no_dst, 2));
   EXPECT(copy_calls == 0);
   EXPECT(ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static int
test_optional_argument_zero_is_null(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   const uint64_t none = 0;
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_ClearState, 0,
               &none, 1));
   EXPECT(clear_calls == 1 && clear_pso == NULL);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

/* The command list known to the context only as IUnknown, or only as
 * the base interface ID3D12CommandList: CopyResource, a slot of
 * ID3D12GraphicsCommandList, is not called on it -- the call is dropped
 * as one on an unknown object, as is one naming such an object as its
 * resource.  Once the guest has queried the object for
 * ID3D12GraphicsCommandList, both the new id and the IUnknown one reach
 * it. */
static int
test_self_known_only_as_iunknown(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   static struct fake other = { vtbl }, base = { vtbl };
   const uint64_t unknown_id = 0x200, base_id = 0x201, queried_id = 0x202;
   npt_context_register_object(ctx, unknown_id, &other,
                               NPT_OBJECT_TYPE_IUNKNOWN);
   npt_context_register_object(ctx, base_id, &base,
                               NPT_OBJECT_TYPE_ID3D12COMMANDLIST);

   const uint64_t both[2] = { RESOURCE_ID, RESOURCE_ID };
   EXPECT(call_on(ctx, unknown_id,
                  NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
                  both, 2));
   EXPECT(call_on(ctx, base_id,
                  NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
                  both, 2));
   /* An argument known only as IUnknown is a miss too. */
   const uint64_t unknown_dst[2] = { unknown_id, RESOURCE_ID };
   EXPECT(call(ctx, NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
               unknown_dst, 2));
   EXPECT(copy_calls == 0);
   EXPECT(!ctx->cs_fatal_error);

   struct npt_wire_object_ref ref;
   EXPECT(npt_context_query_interface(ctx, unknown_id,
                                      &NPT_IID_ID3D12GraphicsCommandList,
                                      queried_id, &ref) == NPT_S_OK);
   EXPECT(call_on(ctx, ref.id,
                  NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
                  both, 2));
   EXPECT(copy_calls == 1);
   EXPECT(call_on(ctx, unknown_id,
                  NPT_METHOD_ID3D12GraphicsCommandList_CopyResource, 0,
                  both, 2));
   EXPECT(copy_calls == 2);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static int execute_calls;

static void NPT_STDMETHODCALLTYPE
fake_execute_command_lists(void *self, UINT count, void *const *lists)
{
   (void)self, (void)count, (void)lists;
   execute_calls++;
}

/* ExecuteCommandLists on a stand-in queue with `count` list ids. */
static bool
execute(struct npt_context *ctx, uint64_t queue, const uint64_t *ids,
        uint32_t count)
{
   uint8_t buf[sizeof(struct npt_command_header) + sizeof(uint32_t) +
               sizeof(uint64_t) + 4 * sizeof(uint64_t)];
   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12CommandQueue,
                             NPT_METHOD_ID3D12CommandQueue_ExecuteCommandLists);
   h.object_id = queue;
   h.cmd_size = (uint32_t)(sizeof(h) + sizeof(uint32_t) + sizeof(uint64_t) +
                           count * sizeof(uint64_t));
   const uint64_t wire_count = count;
   uint8_t *p = buf;
   memcpy(p, &h, sizeof(h));
   p += sizeof(h);
   memcpy(p, &count, sizeof(count));
   p += sizeof(count);
   memcpy(p, &wire_count, sizeof(wire_count));
   p += sizeof(wire_count);
   memcpy(p, ids, count * sizeof(uint64_t));
   return npt_context_submit_cmd(ctx, buf, h.cmd_size);
}

/* An element of an object array the API requires -- a command list
 * ExecuteCommandLists runs -- sent as id 0 drops the call, as a NULL
 * required parameter does; with every element an object it runs. */
static int
test_required_array_element_zero_is_dropped(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   static void *queue_vtbl[64];
   static struct fake queue = { queue_vtbl };
   queue_vtbl[0] = (void *)fake_query_interface;
   queue_vtbl[1] = (void *)fake_add_ref;
   queue_vtbl[2] = (void *)fake_release;
   queue_vtbl[NPT_VTBL_ID3D12CommandQueue_ExecuteCommandLists] =
      (void *)fake_execute_command_lists;
   const uint64_t queue_id = 0x300;
   npt_context_register_object(ctx, queue_id, &queue,
                               NPT_OBJECT_TYPE_ID3D12COMMANDQUEUE);
   execute_calls = 0;

   const uint64_t with_null[2] = { LIST_ID, 0 };
   EXPECT(execute(ctx, queue_id, with_null, 2));
   EXPECT(execute_calls == 0);
   const uint64_t lists[2] = { LIST_ID, LIST_ID };
   EXPECT(execute(ctx, queue_id, lists, 2));
   EXPECT(execute_calls == 1);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

static int counted_releases;

static ULONG NPT_STDMETHODCALLTYPE
fake_counted_release(void *self)
{
   (void)self;
   counted_releases++;
   return 1;
}

/* The objects a call registered for a reply which was cut: the guest
 * fails the call and drops their ids, so the host drops what it
 * registered -- a fresh id leaves the table, and an object a canonical
 * method answered under an id already there loses that answer only. */
static int
test_cut_call_registrations_are_released(void)
{
   struct npt_context *ctx = make_context();
   EXPECT(ctx);
   static void *obj_vtbl[64];
   static struct fake fresh = { obj_vtbl }, known = { obj_vtbl };
   obj_vtbl[0] = (void *)fake_query_interface;
   obj_vtbl[1] = (void *)fake_add_ref;
   obj_vtbl[2] = (void *)fake_counted_release;

   npt_context_register_object(ctx, 0x400, &fresh,
                               NPT_OBJECT_TYPE_ID3D12RESOURCE);
   counted_releases = 0;
   npt_cs_handle_release_guest_id(&ctx->dispatch, 0x400);
   EXPECT(counted_releases == 1);
   EXPECT(!npt_context_lookup_object(ctx, NULL, 0x400,
                                     NPT_OBJECT_TYPE_ID3D12RESOURCE));

   struct npt_wire_object_ref first, again;
   memset(&first, 0, sizeof(first));
   memset(&again, 0, sizeof(again));
   npt_context_register_canonical_object(ctx, 0x401, &known,
                                         NPT_OBJECT_TYPE_ID3D12RESOURCE,
                                         &first);
   npt_context_register_canonical_object(ctx, 0x402, &known,
                                         NPT_OBJECT_TYPE_ID3D12RESOURCE,
                                         &again);
   EXPECT(first.id == 0x401 && again.id == 0x401);
   counted_releases = 0;
   npt_cs_handle_release_guest_id(&ctx->dispatch, again.id);
   EXPECT(counted_releases == 1);
   EXPECT(npt_context_lookup_object(ctx, NULL, 0x401,
                                    NPT_OBJECT_TYPE_ID3D12RESOURCE) == &known);

   /* An id the context does not know is ignored. */
   npt_cs_handle_release_guest_id(&ctx->dispatch, 0x4ff);
   EXPECT(!ctx->cs_fatal_error);
   npt_context_destroy(ctx);
   return 0;
}

int
main(void)
{
   /* What the renderer sets up before it makes a context. */
   npt_profile_init();

   RUN(test_required_argument_zero_is_dropped);
   RUN(test_required_argument_zero_owing_a_reply_is_fatal);
   RUN(test_optional_argument_zero_is_null);
   RUN(test_self_known_only_as_iunknown);
   RUN(test_required_array_element_zero_is_dropped);
   RUN(test_cut_call_registrations_are_released);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
