/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * RING_SUBMIT: a submission of a ring's stream whose fence the host
 * retires when the ring has got as far as the submission says, and has
 * run the command which came with it.  Driven as the render server
 * drives a context: commands, then their fences, in order.
 */

#include "config.h"
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "neptune/npt_context.h"
#include "neptune/npt_profile.h"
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

/* What was retired, in the order it was. */
static pthread_mutex_t retired_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t ring_idx; uint64_t fence; } retired[64];
static int retired_count;

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   pthread_mutex_lock(&retired_lock);
   if (retired_count < 64) {
      retired[retired_count].ring_idx = ring_idx;
      retired[retired_count].fence = fence_id;
      retired_count++;
   }
   pthread_mutex_unlock(&retired_lock);
}

static int
count_retired(void)
{
   pthread_mutex_lock(&retired_lock);
   const int n = retired_count;
   pthread_mutex_unlock(&retired_lock);
   return n;
}

/* Up to a second for `n` retirements. */
static bool
wait_retired(int n)
{
   for (int i = 0; i < 1000 && count_retired() < n; i++)
      usleep(1000);
   return count_retired() >= n;
}

static bool
was_retired(int at, uint32_t ring_idx, uint64_t fence)
{
   pthread_mutex_lock(&retired_lock);
   const bool ok = at < retired_count && retired[at].ring_idx == ring_idx &&
                   retired[at].fence == fence;
   pthread_mutex_unlock(&retired_lock);
   return ok;
}

/* One resource holds the ring and, further up, a reply window. */
enum {
   RES_ID = 1,
   RES_SIZE = 65536,
   RING_ID = 7,
   HEAD_OFF = 0,
   TAIL_OFF = 64,
   STATUS_OFF = 128,
   BUF_OFF = 4096,
   BUF_SIZE = 4096,
   REPLY_OFF = 32768,
   REPLY_SIZE = 64,
};

struct rig {
   struct npt_context *ctx;
   uint8_t *mem;
   uint32_t tail;
};

static bool
rig_init(struct rig *r)
{
   memset(r, 0, sizeof(*r));
   pthread_mutex_lock(&retired_lock);
   retired_count = 0;
   pthread_mutex_unlock(&retired_lock);

   char name[64];
   snprintf(name, sizeof(name), "/npt-ring-submit-%d", (int)getpid());
   shm_unlink(name);
   const int fd = shm_open(name, O_CREAT | O_RDWR, 0600);
   if (fd < 0)
      return false;
   shm_unlink(name);
   if (ftruncate(fd, RES_SIZE) < 0)
      return false;
   r->mem = mmap(NULL, RES_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (r->mem == MAP_FAILED)
      return false;
   memset(r->mem, 0, RES_SIZE);

   r->ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!r->ctx ||
       !npt_context_import_resource(r->ctx, RES_ID, VIRGL_RESOURCE_FD_SHM, fd,
                                    RES_SIZE))
      return false;

   struct npt_cmd_create_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_CREATE);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = RING_ID;
   cmd.res_id = RES_ID;
   cmd.head_offset = HEAD_OFF;
   cmd.tail_offset = TAIL_OFF;
   cmd.status_offset = STATUS_OFF;
   cmd.buffer_offset = BUF_OFF;
   cmd.buffer_size = BUF_SIZE;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

static void
rig_fini(struct rig *r)
{
   if (r->ctx)
      npt_context_destroy(r->ctx);
   if (r->mem && r->mem != MAP_FAILED)
      munmap(r->mem, RES_SIZE);
}

/* Record `n` commands which do nothing into the ring and tell the host:
 * its head moves by 24 bytes each. */
static bool
rig_advance(struct rig *r, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      struct npt_command_header h;
      memset(&h, 0, sizeof(h));
      h.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                          NPT_TRANSPORT_COM_RELEASE);
      h.object_id = 0x7fff0000u + i; /* nothing of that id: ignored */
      h.cmd_size = sizeof(h);
      memcpy(r->mem + BUF_OFF + (r->tail & (BUF_SIZE - 1)), &h, sizeof(h));
      r->tail += sizeof(h);
   }
   atomic_store((_Atomic uint32_t *)(void *)(r->mem + TAIL_OFF), r->tail);

   struct npt_cmd_notify_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_NOTIFY);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = RING_ID;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

/* The reply window rig_submit names: REPLY_SIZE unless a test says less. */
static uint32_t rig_reply_size = REPLY_SIZE;

/* A submission without a command, or with `inner` inline and the reply
 * window. */
static bool
rig_submit(struct rig *r, uint32_t seqno, uint32_t ring_idx,
           const void *inner, uint32_t inner_size)
{
   uint8_t buf[sizeof(struct npt_cmd_submit_ring) + 128];
   struct npt_cmd_submit_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_SUBMIT);
   cmd.header.cmd_size = sizeof(cmd) + inner_size;
   cmd.ring_id = RING_ID;
   cmd.seqno = seqno;
   cmd.ring_idx = ring_idx;
   cmd.cmd_size = inner_size;
   if (inner_size) {
      cmd.reply_res_id = RES_ID;
      cmd.reply_offset = REPLY_OFF;
      cmd.reply_size = rig_reply_size;
   }
   assert(inner_size <= 128);
   memcpy(buf, &cmd, sizeof(cmd));
   if (inner_size)
      memcpy(buf + sizeof(cmd), inner, inner_size);
   return npt_context_submit_cmd(r->ctx, buf, sizeof(cmd) + inner_size);
}

/* The ring is where the submission says already: its fence goes as soon
 * as it comes, though the ring has nothing to decode and is asleep. */
static int
test_idle_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   usleep(20000); /* let the ring's thread go to sleep */
   EXPECT(rig_submit(&r, 0, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   rig_fini(&r);
   return 0;
}

/* The fence comes first and waits for the ring to get there. */
static int
test_fence_waits_for_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 48, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 2));
   usleep(50000);
   EXPECT(count_retired() == 0);
   EXPECT(rig_advance(&r, 1));
   usleep(50000);
   EXPECT(count_retired() == 0);
   EXPECT(rig_advance(&r, 1));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 2));
   rig_fini(&r);
   return 0;
}

/* Two timelines on one ring: each is retired at its own position. */
static int
test_two_timelines(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 96, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 3));
   EXPECT(rig_submit(&r, 72, 2, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 2, 1));
   EXPECT(rig_advance(&r, 3));
   EXPECT(wait_retired(1));
   usleep(50000);
   EXPECT(count_retired() == 1);
   EXPECT(was_retired(0, 2, 1));
   EXPECT(rig_advance(&r, 1));
   EXPECT(wait_retired(2));
   EXPECT(was_retired(1, 1, 3));
   rig_fini(&r);
   return 0;
}

/* A fence with no submission of its own, behind one which waits: it waits
 * too, and goes after it. */
static int
test_fence_behind_parked(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 24, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 4));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 5));
   usleep(50000);
   EXPECT(count_retired() == 0);
   EXPECT(rig_advance(&r, 1));
   EXPECT(wait_retired(2));
   EXPECT(was_retired(0, 1, 4));
   EXPECT(was_retired(1, 1, 5));
   /* Nothing waits now: a fence goes at once. */
   EXPECT(npt_context_submit_fence(r.ctx, 1, 6));
   EXPECT(count_retired() == 3);
   rig_fini(&r);
   return 0;
}

/* The command which comes with a submission is run on the ring, answers
 * into the window named, and then the fence goes.  The command is a gate
 * wait on no fence, which the host answers with a failure. */
static int
test_command_and_reply(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct npt_cmd_gate_wait inner;
   memset(&inner, 0, sizeof(inner));
   inner.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_EVENT,
                                                  NPT_TRANSPORT_EVENT_GATE_WAIT);
   inner.header.cmd_flags = NPT_CMD_FLAG_REPLY;
   inner.header.cmd_size = sizeof(inner);
   inner.ring_idx = NPT_EVENT_RING_BASE;
   memset(r.mem + REPLY_OFF, 0, REPLY_SIZE);
   EXPECT(rig_submit(&r, 0, 1, &inner, sizeof(inner)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 7));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 7));
   struct npt_cmd_gate_wait_reply reply;
   memcpy(&reply, r.mem + REPLY_OFF, sizeof(reply));
   EXPECT(reply.header.cmd_type == inner.header.cmd_type);
   EXPECT(reply.header.cmd_return != 0);
   rig_fini(&r);
   return 0;
}

/* A reply larger than the window the guest gave it is cut at the window,
 * and the ring goes on: the next command answers into its own window. */
static int
test_reply_larger_than_window(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct npt_cmd_gate_wait inner;
   memset(&inner, 0, sizeof(inner));
   inner.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_EVENT,
                                                  NPT_TRANSPORT_EVENT_GATE_WAIT);
   inner.header.cmd_flags = NPT_CMD_FLAG_REPLY;
   inner.header.cmd_size = sizeof(inner);
   inner.ring_idx = NPT_EVENT_RING_BASE;

   /* Half a reply header: nothing of the reply fits. */
   memset(r.mem + REPLY_OFF, 0xa5, REPLY_SIZE);
   rig_reply_size = 4;
   EXPECT(rig_submit(&r, 0, 1, &inner, sizeof(inner)));
   rig_reply_size = REPLY_SIZE;
   EXPECT(npt_context_submit_fence(r.ctx, 1, 7));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 7));
   /* Nothing was written past the window. */
   for (uint32_t i = 4; i < REPLY_SIZE; i++)
      EXPECT(r.mem[REPLY_OFF + i] == 0xa5);

   memset(r.mem + REPLY_OFF, 0, REPLY_SIZE);
   EXPECT(rig_submit(&r, 0, 1, &inner, sizeof(inner)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 8));
   EXPECT(wait_retired(2));
   EXPECT(was_retired(1, 1, 8));
   struct npt_cmd_gate_wait_reply reply;
   memcpy(&reply, r.mem + REPLY_OFF, sizeof(reply));
   EXPECT(reply.header.cmd_type == inner.header.cmd_type);
   EXPECT(reply.header.cmd_return != 0);
   rig_fini(&r);
   return 0;
}

/* A context which goes with a submission the ring never got to: its fence
 * is retired, so nothing in the guest waits for ever. */
static int
test_destroy_with_pending(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 1u << 20, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 8));
   usleep(20000);
   EXPECT(count_retired() == 0);
   rig_fini(&r);
   EXPECT(count_retired() == 1);
   EXPECT(was_retired(0, 1, 8));
   return 0;
}

int
main(void)
{
   /* What the renderer sets up before it makes a context. */
   npt_profile_init();

   RUN(test_idle_ring);
   RUN(test_fence_waits_for_ring);
   RUN(test_two_timelines);
   RUN(test_fence_behind_parked);
   RUN(test_command_and_reply);
   RUN(test_reply_larger_than_window);
   RUN(test_destroy_with_pending);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
