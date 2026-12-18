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
#include <time.h>
#include <unistd.h>
#include "neptune/npt_context.h"
#include "neptune/npt_library.h"
#include "neptune/npt_overrides.h"
#include "neptune/npt_renderer.h"
#include "neptune/npt_profile.h"
#include "neptune/npt_ring.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"
#include "neptune/neptune-protocol/npt_protocol_host_id3d11devicecontext.h"
#include "virgl_util.h"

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

/* What was retired, in the order it was, and the status word of the
 * submissions' ring when it was: a guest which finds a fence done reads
 * its submission's outcome from that word. */
static pthread_mutex_t retired_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t ring_idx; uint64_t fence; uint32_t status; } retired[64];
static int retired_count;
static _Atomic uint32_t *retired_status_word;

static void
retire_fence(uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id)
{
   (void)ctx_id;
   pthread_mutex_lock(&retired_lock);
   if (retired_count < 64) {
      retired[retired_count].ring_idx = ring_idx;
      retired[retired_count].fence = fence_id;
      retired[retired_count].status =
         retired_status_word ? atomic_load(retired_status_word) : 0;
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

/* Whether the ring said FATAL when the `at`th fence was retired. */
static bool
was_retired_fatal(int at)
{
   pthread_mutex_lock(&retired_lock);
   const bool fatal = at < retired_count &&
                      (retired[at].status & NPT_RING_STATUS_FATAL_BIT);
   pthread_mutex_unlock(&retired_lock);
   return fatal;
}

/* One resource holds the rings and, further up, reply windows. */
enum {
   RES_ID = 1,
   RES_SIZE = 65536,
   RING_ID = 7,
   HEAD_OFF = 0,
   TAIL_OFF = 64,
   STATUS_OFF = 128,
   BUF_OFF = 4096,
   BUF_SIZE = 4096,
   /* A second ring, for a command which waits on it. */
   PEER_RING_ID = 8,
   PEER_HEAD_OFF = 192,
   PEER_TAIL_OFF = 256,
   PEER_STATUS_OFF = 320,
   PEER_BUF_OFF = 8192,
   REPLY_OFF = 32768,
   REPLY_SIZE = 64,
   /* The ring's own reply stream, when a test sets one. */
   STREAM_OFF = 40960,
   /* A resource of its own, for a reply stream a test destroys. */
   RES2_ID = 2,
   RES2_SIZE = 4096,
   /* A resource holding a ring of its own, which a test frees. */
   RES3_ID = 3,
   RES3_SIZE = 16384,
   OWN_RING_ID = 9,
};

struct rig_ring {
   uint64_t id;
   uint32_t tail_off, status_off, buf_off;
   uint32_t tail;
   /* The memory the ring is in when not the rig's (RES_ID). */
   uint8_t *mem;
   /* The last virtqueue seqno a hold on the ring waits for. */
   uint32_t vq;
};

struct rig {
   struct npt_context *ctx;
   uint8_t *mem;
   struct rig_ring ring, peer;
};

/* A shared-memory file of `size` bytes, mapped at *mem; its fd, or -1. */
static int
rig_shm(size_t size, uint8_t **mem)
{
   char name[64];
   snprintf(name, sizeof(name), "/npt-ring-submit-%d", (int)getpid());
   shm_unlink(name);
   const int fd = shm_open(name, O_CREAT | O_RDWR, 0600);
   if (fd < 0)
      return -1;
   shm_unlink(name);
   if (ftruncate(fd, (off_t)size) < 0) {
      close(fd);
      return -1;
   }
   *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (*mem == MAP_FAILED) {
      close(fd);
      return -1;
   }
   memset(*mem, 0, size);
   return fd;
}

static bool
rig_create_ring_in(struct rig *r, struct rig_ring *ring, uint64_t id,
                   uint32_t res_id, uint32_t head_off, uint32_t tail_off,
                   uint32_t status_off, uint32_t buf_off)
{
   *ring = (struct rig_ring){ .id = id, .tail_off = tail_off,
                              .status_off = status_off, .buf_off = buf_off };
   struct npt_cmd_create_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_CREATE);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = id;
   cmd.res_id = res_id;
   cmd.head_offset = head_off;
   cmd.tail_offset = tail_off;
   cmd.status_offset = status_off;
   cmd.buffer_offset = buf_off;
   cmd.buffer_size = BUF_SIZE;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

static bool
rig_create_ring(struct rig *r, struct rig_ring *ring, uint64_t id,
                uint32_t head_off, uint32_t tail_off, uint32_t status_off,
                uint32_t buf_off)
{
   return rig_create_ring_in(r, ring, id, RES_ID, head_off, tail_off,
                             status_off, buf_off);
}

static bool
rig_init(struct rig *r)
{
   memset(r, 0, sizeof(*r));
   pthread_mutex_lock(&retired_lock);
   retired_count = 0;
   pthread_mutex_unlock(&retired_lock);

   const int fd = rig_shm(RES_SIZE, &r->mem);
   if (fd < 0)
      return false;
   retired_status_word = (_Atomic uint32_t *)(void *)(r->mem + STATUS_OFF);

   r->ctx = npt_context_create(1, retire_fence, 4, "test");
   if (!r->ctx ||
       !npt_context_import_resource(r->ctx, RES_ID, VIRGL_RESOURCE_FD_SHM, fd,
                                    RES_SIZE))
      return false;

   return rig_create_ring(r, &r->ring, RING_ID, HEAD_OFF, TAIL_OFF,
                          STATUS_OFF, BUF_OFF);
}

static void
rig_fini(struct rig *r)
{
   if (r->ctx)
      npt_context_destroy(r->ctx);
   retired_status_word = NULL;
   if (r->mem && r->mem != MAP_FAILED)
      munmap(r->mem, RES_SIZE);
}

/* Record `size` bytes of commands into a ring and tell the host. */
static bool
rig_record(struct rig *r, struct rig_ring *ring, const void *cmds,
           uint32_t size)
{
   uint8_t *mem = ring->mem ? ring->mem : r->mem;
   for (uint32_t i = 0; i < size; i++)
      mem[ring->buf_off + ((ring->tail + i) & (BUF_SIZE - 1))] =
         ((const uint8_t *)cmds)[i];
   ring->tail += size;
   atomic_store((_Atomic uint32_t *)(void *)(mem + ring->tail_off),
                ring->tail);

   struct npt_cmd_notify_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_NOTIFY);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = ring->id;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

/* Record `n` commands which do nothing into a ring: its head moves by 24
 * bytes each. */
static bool
rig_advance_ring(struct rig *r, struct rig_ring *ring, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      struct npt_command_header h;
      memset(&h, 0, sizeof(h));
      h.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                          NPT_TRANSPORT_COM_RELEASE);
      h.object_id = 0x7fff0000u + i; /* nothing of that id: ignored */
      h.cmd_size = sizeof(h);
      if (!rig_record(r, ring, &h, sizeof(h)))
         return false;
   }
   return true;
}

/* Hold `ring`, as a ring busy with long work is held: it is given a
 * WAIT_VQ_SEQNO for a virtqueue seqno the context path has not submitted,
 * then one command, all published.  *end is the position past both,
 * which the ring reaches once rig_release_ring lets it go -- within
 * NPT_RING_VIRTQUEUE_WAIT_NS, after which the ring gives up and the
 * context is fatal. */
static bool
rig_hold_ring(struct rig *r, struct rig_ring *ring, uint32_t *end)
{
   struct npt_cmd_wait_virtqueue_seqno wait;
   memset(&wait, 0, sizeof(wait));
   wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RING, NPT_TRANSPORT_RING_WAIT_VQ_SEQNO);
   wait.header.cmd_size = sizeof(wait);
   wait.ring_id = ring->id;
   wait.seqno = ++ring->vq;
   if (!rig_record(r, ring, &wait, sizeof(wait)) ||
       !rig_advance_ring(r, ring, 1))
      return false;
   *end = ring->tail;
   return true;
}

static bool
rig_release_ring(struct rig *r, struct rig_ring *ring)
{
   struct npt_cmd_submit_virtqueue_seqno cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RING, NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = ring->id;
   cmd.seqno = ring->vq;
   return npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

static bool
rig_advance(struct rig *r, unsigned n)
{
   return rig_advance_ring(r, &r->ring, n);
}

/* Up to a second for the ring to have run all it was given. */
static bool
rig_drained(struct rig *r)
{
   for (int i = 0; i < 1000; i++) {
      if (atomic_load((_Atomic uint32_t *)(void *)(r->mem + HEAD_OFF)) ==
          r->ring.tail)
         return true;
      usleep(1000);
   }
   return false;
}

/* Up to a second for the context to go fatal. */
static bool
rig_fatal(struct rig *r)
{
   for (int i = 0; i < 1000 && !r->ctx->cs_fatal_error; i++)
      usleep(1000);
   return r->ctx->cs_fatal_error;
}

/* Set the ring's reply stream to `size` bytes at `offset` of `res_id`. */
static bool
rig_set_ring_stream(struct rig *r, uint32_t res_id, uint32_t offset,
                    uint32_t size)
{
   struct npt_cmd_set_reply_stream cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_CORE, NPT_TRANSPORT_CORE_SET_REPLY_STREAM);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.res_id = res_id;
   cmd.offset = offset;
   cmd.size = size;
   return rig_record(r, &r->ring, &cmd, sizeof(cmd)) && rig_drained(r);
}

/* A gate wait on no fence, which the host answers with a failure. */
static struct npt_cmd_gate_wait
gate_wait_cmd(void)
{
   struct npt_cmd_gate_wait inner;
   memset(&inner, 0, sizeof(inner));
   inner.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_EVENT,
                                                  NPT_TRANSPORT_EVENT_GATE_WAIT);
   inner.header.cmd_flags = NPT_CMD_FLAG_REPLY;
   inner.header.cmd_size = sizeof(inner);
   inner.ring_idx = NPT_EVENT_RING_BASE;
   return inner;
}

/* The reply window rig_submit names: REPLY_SIZE unless a test says less,
 * in RES_ID unless a test names another resource. */
static uint32_t rig_reply_size = REPLY_SIZE;
static uint32_t rig_reply_res = RES_ID;
static uint32_t rig_reply_off = REPLY_OFF;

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
   if (inner_size && rig_reply_size) {
      cmd.reply_res_id = rig_reply_res;
      cmd.reply_offset = rig_reply_off;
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
   const struct npt_cmd_gate_wait inner = gate_wait_cmd();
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
   const struct npt_cmd_gate_wait inner = gate_wait_cmd();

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

/* A reply cut after its header is marked NPT_REPLY_FLAG_TRUNCATED, so the
 * guest fails the call instead of taking the zeros past the cut as
 * outputs; the next reply, which fits, is not marked. */
static int
test_cut_reply_is_marked(void)
{
   uint8_t mem[64];
   struct npt_resource res;
   memset(&res, 0, sizeof(res));
   res.res_id = 1;
   res.u.fd = -1;
   res.u.data = mem;
   res.size = sizeof(mem);

   bool fatal = false;
   struct npt_cs_encoder enc;
   EXPECT(npt_cs_encoder_init(&enc, &fatal) == 0);
   const struct npt_reply_header h = { .cmd_type = 0x12345678 };
   const uint64_t out = 0x1122334455667788ull;

   /* The header and half the output fit. */
   memset(mem, 0xa5, sizeof(mem));
   const size_t window = sizeof(h) + sizeof(out) / 2;
   mtx_lock(&enc.mutex);
   npt_cs_encoder_set_stream_locked(&enc, &res, 0, window);
   mtx_unlock(&enc.mutex);
   EXPECT(npt_cs_encoder_acquire(&enc));
   npt_cs_encoder_write(&enc, sizeof(h), &h, sizeof(h));
   npt_cs_encoder_write(&enc, sizeof(out), &out, sizeof(out));
   npt_cs_encoder_release(&enc);
   struct npt_reply_header got;
   memcpy(&got, mem, sizeof(got));
   EXPECT(got.cmd_type == h.cmd_type);
   EXPECT(got.reply_flags & NPT_REPLY_FLAG_TRUNCATED);
   for (size_t i = sizeof(h); i < sizeof(mem); i++)
      EXPECT(mem[i] == 0xa5);

   /* A window the reply fits. */
   memset(mem, 0, sizeof(mem));
   mtx_lock(&enc.mutex);
   npt_cs_encoder_set_stream_locked(&enc, &res, 0, sizeof(h) + sizeof(out));
   mtx_unlock(&enc.mutex);
   EXPECT(npt_cs_encoder_acquire(&enc));
   npt_cs_encoder_write(&enc, sizeof(h), &h, sizeof(h));
   npt_cs_encoder_write(&enc, sizeof(out), &out, sizeof(out));
   npt_cs_encoder_release(&enc);
   memcpy(&got, mem, sizeof(got));
   EXPECT(got.reply_flags == 0);
   EXPECT(!memcmp(mem + sizeof(h), &out, sizeof(out)));
   EXPECT(!fatal);
   npt_cs_encoder_fini(&enc);
   return 0;
}

/* A reply written as one structure, as a transport reply is, which the
 * window cuts before any of it is in: its header goes in, marked. */
static int
test_cut_whole_reply_is_marked(void)
{
   uint8_t mem[64];
   struct npt_resource res;
   memset(&res, 0, sizeof(res));
   res.res_id = 1;
   res.u.fd = -1;
   res.u.data = mem;
   res.size = sizeof(mem);

   bool fatal = false;
   struct npt_cs_encoder enc;
   EXPECT(npt_cs_encoder_init(&enc, &fatal) == 0);
   struct {
      struct npt_reply_header header;
      uint64_t value;
   } whole;
   memset(&whole, 0, sizeof(whole));
   whole.header.cmd_type = 0x12345678;
   whole.value = 0x1122334455667788ull;

   memset(mem, 0xa5, sizeof(mem));
   const size_t window = sizeof(whole.header) + sizeof(whole.value) / 2;
   mtx_lock(&enc.mutex);
   npt_cs_encoder_set_stream_locked(&enc, &res, 0, window);
   mtx_unlock(&enc.mutex);
   EXPECT(npt_cs_encoder_acquire(&enc));
   npt_cs_encoder_write(&enc, sizeof(whole), &whole, sizeof(whole));
   npt_cs_encoder_release(&enc);
   struct npt_reply_header got;
   memcpy(&got, mem, sizeof(got));
   EXPECT(got.cmd_type == whole.header.cmd_type);
   EXPECT(got.reply_flags & NPT_REPLY_FLAG_TRUNCATED);
   for (size_t i = sizeof(got); i < sizeof(mem); i++)
      EXPECT(mem[i] == 0xa5);
   EXPECT(!fatal);
   npt_cs_encoder_fini(&enc);
   return 0;
}

/* After a cut reply, the next reply in the same window is its own: written
 * where it fits, and not marked. */
static int
test_reply_after_cut_one_is_written(void)
{
   uint8_t mem[64];
   struct npt_resource res;
   memset(&res, 0, sizeof(res));
   res.res_id = 1;
   res.u.fd = -1;
   res.u.data = mem;
   res.size = sizeof(mem);

   bool fatal = false;
   struct npt_cs_encoder enc;
   EXPECT(npt_cs_encoder_init(&enc, &fatal) == 0);
   const struct npt_reply_header a = { .cmd_type = 0xaaaa0001 };
   const struct npt_reply_header b = { .cmd_type = 0xbbbb0002 };
   const uint8_t big[sizeof(mem)] = { 0 };
   const uint64_t out = 0x1122334455667788ull;

   memset(mem, 0xa5, sizeof(mem));
   mtx_lock(&enc.mutex);
   npt_cs_encoder_set_stream_locked(&enc, &res, 0, sizeof(mem));
   mtx_unlock(&enc.mutex);
   /* The first reply: its header, then more than the window has. */
   EXPECT(npt_cs_encoder_acquire(&enc));
   npt_cs_encoder_write(&enc, sizeof(a), &a, sizeof(a));
   npt_cs_encoder_write(&enc, sizeof(big), big, sizeof(big));
   npt_cs_encoder_release(&enc);
   /* The second fits in what is left. */
   EXPECT(npt_cs_encoder_acquire(&enc));
   npt_cs_encoder_write(&enc, sizeof(b), &b, sizeof(b));
   npt_cs_encoder_write(&enc, sizeof(out), &out, sizeof(out));
   npt_cs_encoder_release(&enc);

   struct npt_reply_header got;
   memcpy(&got, mem, sizeof(got));
   EXPECT(got.cmd_type == a.cmd_type);
   EXPECT(got.reply_flags & NPT_REPLY_FLAG_TRUNCATED);
   memcpy(&got, mem + sizeof(a), sizeof(got));
   EXPECT(got.cmd_type == b.cmd_type);
   EXPECT(got.reply_flags == 0);
   EXPECT(!memcmp(mem + sizeof(a) + sizeof(b), &out, sizeof(out)));
   EXPECT(!fatal);
   npt_cs_encoder_fini(&enc);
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

/* A command whose submission names no reply window has none: its reply
 * is fatal, and nothing is written into the ring's own reply stream. */
static int
test_command_without_window(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   memset(r.mem + STREAM_OFF, 0xa5, REPLY_SIZE);
   EXPECT(rig_set_ring_stream(&r, RES_ID, STREAM_OFF, REPLY_SIZE));

   const struct npt_cmd_gate_wait inner = gate_wait_cmd();
   rig_reply_size = 0;
   EXPECT(rig_submit(&r, r.ring.tail, 1, &inner, sizeof(inner)));
   rig_reply_size = REPLY_SIZE;
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   EXPECT(wait_retired(1));
   EXPECT(rig_fatal(&r));
   /* The ring said so before the fence went: the guest reads no reply. */
   EXPECT(was_retired_fatal(0));
   for (uint32_t i = 0; i < REPLY_SIZE; i++)
      EXPECT(r.mem[STREAM_OFF + i] == 0xa5);
   rig_fini(&r);
   return 0;
}

/* The ring's reply stream is in a resource the guest destroys while a
 * submission's command runs (it waits on another ring).  The destroy sees
 * the stream, and once the command has run the ring answers into nothing:
 * its next reply is fatal, not a write through the freed resource. */
static int
test_ring_stream_destroyed_while_job_runs(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint8_t *mem2;
   const int fd2 = rig_shm(RES2_SIZE, &mem2);
   EXPECT(fd2 >= 0);
   EXPECT(npt_context_import_resource(r.ctx, RES2_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd2, RES2_SIZE));
   EXPECT(rig_set_ring_stream(&r, RES2_ID, 0, REPLY_SIZE));

   struct npt_cmd_wait_peer_ring wait;
   memset(&wait, 0, sizeof(wait));
   wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                 NPT_TRANSPORT_RING_WAIT_PEER);
   wait.header.cmd_size = sizeof(wait);
   wait.ring_id = PEER_RING_ID;
   EXPECT(rig_hold_ring(&r, &r.peer, &wait.seqno));
   EXPECT(rig_submit(&r, r.ring.tail, 1, &wait, sizeof(wait)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(50000);
   EXPECT(count_retired() == 0);

   npt_context_destroy_resource(r.ctx, RES2_ID);
   munmap(mem2, RES2_SIZE);
   EXPECT(!r.ctx->cs_fatal_error);

   EXPECT(rig_release_ring(&r, &r.peer));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   /* The command ran and left the ring's stream alone. */
   EXPECT(!r.ctx->cs_fatal_error);

   const struct npt_cmd_gate_wait inner = gate_wait_cmd();
   EXPECT(rig_record(&r, &r.ring, &inner, sizeof(inner)));
   EXPECT(rig_fatal(&r));
   rig_fini(&r);
   return 0;
}

/* A submission's reply window is in a resource the guest destroys while
 * the submission's command runs (it waits on another ring, then answers):
 * a guest process which dies inside a call.  The job pins the window, so
 * the answer goes into it, a zombie until the job is done, and the context
 * is not made fatal for it. */
static int
test_reply_window_destroyed_while_job_runs(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint8_t *mem2;
   const int fd2 = rig_shm(RES2_SIZE, &mem2);
   EXPECT(fd2 >= 0);
   EXPECT(npt_context_import_resource(r.ctx, RES2_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd2, RES2_SIZE));

   struct {
      struct npt_cmd_wait_peer_ring wait;
      struct npt_cmd_gate_wait gate;
   } __attribute__((packed)) inner;
   memset(&inner, 0, sizeof(inner));
   inner.wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RING, NPT_TRANSPORT_RING_WAIT_PEER);
   inner.wait.header.cmd_size = sizeof(inner.wait);
   inner.wait.ring_id = PEER_RING_ID;
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.peer, &held_at));
   inner.wait.seqno = held_at;
   inner.gate = gate_wait_cmd();
   rig_reply_res = RES2_ID;
   rig_reply_off = 0;
   const bool submitted = rig_submit(&r, r.ring.tail, 1, &inner, sizeof(inner));
   rig_reply_res = RES_ID;
   rig_reply_off = REPLY_OFF;
   EXPECT(submitted);
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(50000);
   EXPECT(count_retired() == 0);

   npt_context_destroy_resource(r.ctx, RES2_ID);
   EXPECT(!r.ctx->cs_fatal_error);

   EXPECT(rig_release_ring(&r, &r.peer));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(!was_retired_fatal(0));
   EXPECT(!r.ctx->cs_fatal_error);
   /* The answer went into the window (the test's mapping of it is still
    * the same memory). */
   struct npt_cmd_gate_wait_reply reply;
   memcpy(&reply, mem2, sizeof(reply));
   EXPECT(reply.header.cmd_type == inner.gate.header.cmd_type);
   munmap(mem2, RES2_SIZE);

   /* The ring goes on. */
   EXPECT(rig_advance(&r, 1));
   EXPECT(rig_drained(&r));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring which holds as many submissions as it takes refuses the next,
 * and the context goes fatal: the refused one's command never ran.  The
 * submit itself succeeds, so the render server keeps the context and its
 * fences retire. */
static int
test_too_many_submissions(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   for (unsigned i = 0; i < NPT_RING_MAX_JOBS; i++)
      EXPECT(rig_submit(&r, 1u << 20, 1, NULL, 0));
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(rig_submit(&r, 1u << 20, 1, NULL, 0));
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* Fences need not match submissions one to one: a fence covers every
 * submission ahead of it.  Two submissions and one fence: the fence waits
 * for the second, though the first, which has none of its own, is run. */
static int
test_fence_covers_submissions_ahead(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 24, 1, NULL, 0));
   EXPECT(rig_submit(&r, 48, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 9));
   EXPECT(rig_advance(&r, 1));
   usleep(50000);
   EXPECT(count_retired() == 0);
   EXPECT(rig_advance(&r, 1));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 9));
   /* One submission and no fence: nothing is owed when it has run, and
    * the next fence goes at once. */
   EXPECT(rig_submit(&r, 48, 1, NULL, 0));
   usleep(20000);
   EXPECT(npt_context_submit_fence(r.ctx, 1, 10));
   EXPECT(wait_retired(2));
   EXPECT(was_retired(1, 1, 10));
   rig_fini(&r);
   return 0;
}

/* A RING_SUBMIT with every field given, followed by `extra` bytes. */
static bool
rig_submit_raw(struct rig *r, const struct npt_cmd_submit_ring *fields,
               uint32_t header_size, const void *extra, uint32_t extra_size)
{
   static uint8_t buf[sizeof(struct npt_cmd_submit_ring) +
                      NPT_RING_SUBMIT_INLINE_MAX + 64];
   struct npt_cmd_submit_ring cmd = *fields;
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_SUBMIT);
   cmd.header.cmd_size = header_size;
   assert(sizeof(cmd) + extra_size <= sizeof(buf));
   memcpy(buf, &cmd, sizeof(cmd));
   if (extra_size)
      memcpy(buf + sizeof(cmd), extra, extra_size);
   return npt_context_submit_cmd(r->ctx, buf, sizeof(cmd) + extra_size);
}

/* Each malformed submission makes the context fatal, runs nothing and
 * leaves no fence waiting: one which follows goes at once.  The submit
 * itself succeeds, or the render server would drop the context. */
static int
test_malformed_submissions(void)
{
   static const struct {
      const char *what;
      struct npt_cmd_submit_ring cmd;
   } cases[] = {
      { "timeline 0", { .ring_id = RING_ID, .ring_idx = 0 } },
      { "an event timeline",
        { .ring_id = RING_ID, .ring_idx = NPT_EVENT_RING_BASE } },
      { "a timeline past the last",
        { .ring_id = RING_ID, .ring_idx = NPT_MAX_TIMELINES } },
      { "an unknown ring", { .ring_id = RING_ID + 100, .ring_idx = 1 } },
      { "a command past its resource",
        { .ring_id = RING_ID, .ring_idx = 1, .res_id = RES_ID,
          .cmd_offset = RES_SIZE - 16, .cmd_size = 32 } },
      { "a command larger than its resource",
        { .ring_id = RING_ID, .ring_idx = 1, .res_id = RES_ID,
          .cmd_offset = 0, .cmd_size = RES_SIZE + 1 } },
      { "a command whose end wraps",
        { .ring_id = RING_ID, .ring_idx = 1, .res_id = RES_ID,
          .cmd_offset = 0xfffffff0u, .cmd_size = 0x20 } },
      { "a command in an unknown resource",
        { .ring_id = RING_ID, .ring_idx = 1, .res_id = 99,
          .cmd_size = 24 } },
      { "a window past its resource",
        { .ring_id = RING_ID, .ring_idx = 1, .reply_res_id = RES_ID,
          .reply_offset = RES_SIZE - 16, .reply_size = 32 } },
      { "a window whose end wraps",
        { .ring_id = RING_ID, .ring_idx = 1, .reply_res_id = RES_ID,
          .reply_offset = 0xfffffff0u, .reply_size = 0x20 } },
      { "a window in an unknown resource",
        { .ring_id = RING_ID, .ring_idx = 1, .reply_res_id = 99,
          .reply_size = 16 } },
      { "an inline command above the limit",
        { .ring_id = RING_ID, .ring_idx = 1,
          .cmd_size = NPT_RING_SUBMIT_INLINE_MAX + 1 } },
   };
   static uint8_t inline_bytes[NPT_RING_SUBMIT_INLINE_MAX + 1];

   for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      struct rig r;
      EXPECT(rig_init(&r));
      const uint32_t extra = cases[i].cmd.res_id ? 0 : cases[i].cmd.cmd_size;
      const bool ok =
         rig_submit_raw(&r, &cases[i].cmd,
                        (uint32_t)sizeof(struct npt_cmd_submit_ring) + extra,
                        inline_bytes, extra);
      if (!r.ctx->cs_fatal_error) {
         fprintf(stderr, "    %s was taken\n", cases[i].what);
         return 1;
      }
      EXPECT(ok);
      EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
      EXPECT(wait_retired(1));
      rig_fini(&r);
   }

   /* An inline command shorter than its size says. */
   struct rig r;
   EXPECT(rig_init(&r));
   const struct npt_cmd_submit_ring cut = {
      .ring_id = RING_ID, .ring_idx = 1, .cmd_size = 64,
   };
   EXPECT(rig_submit_raw(&r, &cut, sizeof(cut) + 64, inline_bytes, 16));
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A context gone fatal decodes no more submissions, so the fence of one
 * goes at once with its command not run: the ring says FATAL by then, or
 * the guest would read the window as the command's answer. */
static int
test_submission_to_fatal_context(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   const struct npt_cmd_submit_ring bad = { .ring_id = RING_ID, .ring_idx = 0 };
   EXPECT(rig_submit_raw(&r, &bad, sizeof(bad), NULL, 0));
   EXPECT(r.ctx->cs_fatal_error);

   const struct npt_cmd_gate_wait inner = gate_wait_cmd();
   EXPECT(rig_submit(&r, r.ring.tail, 1, &inner, sizeof(inner)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* An event fence waits for the arm which pairs it.  A context gone fatal
 * decodes no arm any more, so its event fences -- parked before it went
 * fatal or arriving after -- retire at once, with the ring saying FATAL,
 * instead of holding the guest's wait until the context is destroyed. */
static int
test_event_fence_on_fatal_context(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(npt_context_submit_fence(r.ctx, NPT_EVENT_RING_BASE, 1));
   usleep(20000);
   EXPECT(count_retired() == 0);

   const struct npt_cmd_submit_ring bad = { .ring_id = RING_ID, .ring_idx = 0 };
   EXPECT(rig_submit_raw(&r, &bad, sizeof(bad), NULL, 0));
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, NPT_EVENT_RING_BASE, 1));
   EXPECT(was_retired_fatal(0));

   EXPECT(npt_context_submit_fence(r.ctx, NPT_EVENT_RING_BASE, 2));
   EXPECT(wait_retired(2));
   EXPECT(was_retired(1, NPT_EVENT_RING_BASE, 2));
   EXPECT(was_retired_fatal(1));
   rig_fini(&r);
   return 0;
}

/* A command in a resource runs from there and answers into its window. */
static int
test_command_in_resource(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   const struct npt_cmd_gate_wait inner = gate_wait_cmd();
   const uint32_t cmd_off = 49152;
   memcpy(r.mem + cmd_off, &inner, sizeof(inner));
   memset(r.mem + REPLY_OFF, 0, REPLY_SIZE);
   const struct npt_cmd_submit_ring cmd = {
      .ring_id = RING_ID, .ring_idx = 1, .res_id = RES_ID,
      .cmd_offset = cmd_off, .cmd_size = sizeof(inner),
      .reply_res_id = RES_ID, .reply_offset = REPLY_OFF,
      .reply_size = REPLY_SIZE,
   };
   EXPECT(rig_submit_raw(&r, &cmd, sizeof(cmd), NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 3));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 3));
   struct npt_cmd_gate_wait_reply reply;
   memcpy(&reply, r.mem + REPLY_OFF, sizeof(reply));
   EXPECT(reply.header.cmd_type == inner.header.cmd_type);
   EXPECT(reply.header.cmd_return != 0);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring destroyed with a submission it never got to gives it up, so its
 * fence goes; a submission to the ring afterwards is fatal. */
static int
test_submission_to_destroyed_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_submit(&r, 1u << 20, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 4));
   usleep(20000);
   EXPECT(count_retired() == 0);

   struct npt_cmd_destroy_ring destroy;
   memset(&destroy, 0, sizeof(destroy));
   destroy.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RING, NPT_TRANSPORT_RING_DESTROY);
   destroy.header.cmd_size = sizeof(destroy);
   destroy.ring_id = RING_ID;
   EXPECT(npt_context_submit_cmd(r.ctx, &destroy, sizeof(destroy)));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 4));
   /* Not reached: the ring said FATAL before the fence went. */
   EXPECT(was_retired_fatal(0));
   EXPECT(!r.ctx->cs_fatal_error);

   EXPECT(rig_submit(&r, 0, 1, NULL, 0));
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A submission for a position past the tail, which the guest never
 * publishes, is fatal once the ring has sat empty for a second, rather
 * than holding its timeline -- and every fence behind it -- until the ring
 * goes.  Its fence goes then, with the ring saying FATAL. */
static int
test_submission_never_reached(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   EXPECT(rig_submit(&r, r.ring.tail + 24, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   for (int i = 0; i < 3000 && !r.ctx->cs_fatal_error; i++)
      usleep(1000);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   EXPECT(r.ctx->cs_fatal_error);
   const long ms = (t1.tv_sec - t0.tv_sec) * 1000 +
                   (t1.tv_nsec - t0.tv_nsec) / 1000000;
   fprintf(stderr, "(fatal after %ld ms) ", ms);
   EXPECT(ms >= 900 && ms < 2000);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* A gate wait on an id nothing registers is fatal after one wait for a
 * create that never comes -- not one wait per fence type -- so the ring
 * stalls well inside the guest's GPU timeout. */
static int
test_gate_wait_unknown_fence(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct npt_cmd_gate_wait inner = gate_wait_cmd();
   inner.fence_id = 0x5eed0000feedull;
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   EXPECT(rig_submit(&r, 0, 1, &inner, sizeof(inner)));
   for (int i = 0; i < 3000 && !r.ctx->cs_fatal_error; i++)
      usleep(1000);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   EXPECT(r.ctx->cs_fatal_error);
   const long ms = (t1.tv_sec - t0.tv_sec) * 1000 +
                   (t1.tv_nsec - t0.tv_nsec) / 1000000;
   fprintf(stderr, "(fatal after %ld ms) ", ms);
   /* The lookup gives a pending create one second. */
   EXPECT(ms >= 900 && ms < 1800);
   rig_fini(&r);
   return 0;
}

/* A gate wait on a fence whose Create failed on the host is refused, as
 * a call on such an object is dropped: the gate's fence retires and the
 * context goes on. */
static int
test_gate_wait_failed_fence(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   const uint64_t fence_id = 0x5eed0000f00dull;
   npt_context_register_failed_object(r.ctx, fence_id);
   EXPECT(npt_context_submit_fence(r.ctx, NPT_EVENT_RING_BASE, 1));
   struct npt_cmd_gate_wait inner = gate_wait_cmd();
   inner.header.cmd_flags = 0;
   inner.fence_id = fence_id;
   EXPECT(rig_record(&r, &r.ring, &inner, sizeof(inner)));
   EXPECT(rig_drained(&r));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, NPT_EVENT_RING_BASE, 1));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A command stream a ring executes from a resource which the guest
 * destroys while the stream runs (its first command waits on another
 * ring): the rest of the stream is still read from a live mapping. */
static int
test_command_stream_resource_destroyed_while_it_runs(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint8_t *mem2;
   const int fd2 = rig_shm(RES2_SIZE, &mem2);
   EXPECT(fd2 >= 0);
   EXPECT(npt_context_import_resource(r.ctx, RES2_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd2, RES2_SIZE));

   struct npt_cmd_wait_peer_ring wait;
   memset(&wait, 0, sizeof(wait));
   wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                 NPT_TRANSPORT_RING_WAIT_PEER);
   wait.header.cmd_size = sizeof(wait);
   wait.ring_id = PEER_RING_ID;
   EXPECT(rig_hold_ring(&r, &r.peer, &wait.seqno));
   struct npt_command_header nop;
   memset(&nop, 0, sizeof(nop));
   nop.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                         NPT_TRANSPORT_COM_RELEASE);
   nop.object_id = 0x7fff0000u;
   nop.cmd_size = sizeof(nop);
   memcpy(mem2, &wait, sizeof(wait));
   memcpy(mem2 + sizeof(wait), &nop, sizeof(nop));

   struct npt_cmd_execute_command_stream exec;
   memset(&exec, 0, sizeof(exec));
   exec.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RESOURCE,
      NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   exec.header.cmd_size = sizeof(exec);
   exec.res_id = RES2_ID;
   exec.size = sizeof(wait) + sizeof(nop);
   EXPECT(rig_record(&r, &r.ring, &exec, sizeof(exec)));
   usleep(50000);

   npt_context_destroy_resource(r.ctx, RES2_ID);
   munmap(mem2, RES2_SIZE);
   EXPECT(rig_release_ring(&r, &r.peer));
   EXPECT(rig_drained(&r));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring's WAIT_PEER for the ring `target_id` to reach `seqno`. */
static struct npt_cmd_wait_peer_ring
wait_peer_cmd(uint64_t target_id, uint32_t seqno)
{
   struct npt_cmd_wait_peer_ring wait;
   memset(&wait, 0, sizeof(wait));
   wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                 NPT_TRANSPORT_RING_WAIT_PEER);
   wait.header.cmd_size = sizeof(wait);
   wait.ring_id = target_id;
   wait.seqno = seqno;
   return wait;
}

/* What the log said while a test listened. */
static char heard[4096];
static size_t heard_len;
static pthread_mutex_t heard_lock = PTHREAD_MUTEX_INITIALIZER;

static void
hear(enum virgl_log_level_flags level, const char *message, void *data)
{
   (void)level, (void)data;
   const size_t n = strlen(message);
   pthread_mutex_lock(&heard_lock);
   if (heard_len + n < sizeof(heard)) {
      memcpy(heard + heard_len, message, n + 1);
      heard_len += n;
   }
   pthread_mutex_unlock(&heard_lock);
}

/* The log once the test has listened: warnings and errors, as before. */
static void
say(enum virgl_log_level_flags level, const char *message, void *data)
{
   (void)data;
   if (level >= VIRGL_LOG_LEVEL_WARNING)
      fputs(message, stderr);
}

/* The memory of a ring goes while the ring is up and another ring waits
 * on it, with a submission behind that wait: what the guest's kernel does
 * when a process exits without destroying its device.  The ring is freed
 * only once the waiter has let go of it; the submission's fence goes and
 * the context takes no more commands -- but the log does not call it
 * fatal. */
static int
test_ring_memory_freed_before_the_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint8_t *mem3;
   const int fd3 = rig_shm(RES3_SIZE, &mem3);
   EXPECT(fd3 >= 0);
   EXPECT(npt_context_import_resource(r.ctx, RES3_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd3, RES3_SIZE));
   struct rig_ring own;
   EXPECT(rig_create_ring_in(&r, &own, OWN_RING_ID, RES3_ID, HEAD_OFF,
                             TAIL_OFF, STATUS_OFF, BUF_OFF));
   own.mem = mem3;
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &own, &held_at));

   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(OWN_RING_ID, held_at);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 3));
   usleep(50000);
   EXPECT(count_retired() == 0);

   heard_len = 0;
   heard[0] = 0;
   virgl_log_set_handler(hear, NULL, NULL);
   npt_context_destroy_resource(r.ctx, RES3_ID);
   virgl_log_set_handler(say, NULL, NULL);
   munmap(mem3, RES3_SIZE);

   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 3));
   EXPECT(r.ctx->cs_fatal_error);
   pthread_mutex_lock(&heard_lock);
   const bool named = strstr(heard, "res 3 is ring 9's memory") != NULL;
   const bool fatal = strstr(heard, "fatal") != NULL;
   pthread_mutex_unlock(&heard_lock);
   EXPECT(named);
   EXPECT(!fatal);
   rig_fini(&r);
   return 0;
}

/* A context goes while one of its rings waits on another which comes
 * before it: every ring is stopped before any is freed. */
static int
test_context_destroyed_while_a_ring_waits(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.ring, &held_at));
   const struct npt_cmd_wait_peer_ring wait = wait_peer_cmd(RING_ID, held_at);
   EXPECT(rig_record(&r, &r.peer, &wait, sizeof(wait)));
   usleep(50000);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A stand-in IDXGIOutput whose TakeOwnership counts its calls. */
static int take_calls;
static void *take_device;

static ULONG NPT_STDMETHODCALLTYPE
output_add_ref_release(void *self)
{
   (void)self;
   return 1;
}

static HRESULT NPT_STDMETHODCALLTYPE
output_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   *out = self;
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
output_take_ownership(void *self, void *device, BOOL exclusive)
{
   (void)self, (void)exclusive;
   take_calls++;
   take_device = device;
   return NPT_S_OK;
}

/* A required argument typed IUnknown -- the device TakeOwnership is
 * asked for -- named before the Create that registers it is decoded:
 * the ring waits for it, as for a typed argument, and the call reaches
 * the back end with the device rather than being dropped. */
static int
test_required_iunknown_argument_waits_for_create(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   static void *vtbl[64];
   static struct { void **vtbl; } output = { vtbl }, device = { vtbl };
   vtbl[0] = (void *)output_query_interface;
   vtbl[1] = (void *)output_add_ref_release;
   vtbl[2] = (void *)output_add_ref_release;
   vtbl[NPT_VTBL_IDXGIOutput_TakeOwnership] = (void *)output_take_ownership;
   const uint64_t output_id = 0x400, device_id = 0x401;
   npt_context_register_object(r.ctx, output_id, &output,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   take_calls = 0;
   take_device = NULL;

   struct {
      struct npt_command_header h;
      uint64_t device;
      BOOL exclusive;
   } __attribute__((packed)) cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.h.cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_IDXGIOutput,
                                 NPT_METHOD_IDXGIOutput_TakeOwnership);
   cmd.h.object_id = output_id;
   cmd.h.cmd_size = sizeof(cmd);
   cmd.device = device_id;
   cmd.exclusive = 1;
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   usleep(100000);
   EXPECT(take_calls == 0);
   npt_context_register_object(r.ctx, device_id, &device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   EXPECT(rig_drained(&r));
   EXPECT(take_calls == 1);
   EXPECT(take_device == &device);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A resource update naming an id nothing registers waits once for a
 * Create that never comes -- not once for each API it tries the id as --
 * so the ring stalls well inside the guest's GPU timeout. */
static int
test_update_of_unknown_resource_waits_once(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct npt_cmd_resource_update cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RESOURCE, NPT_TRANSPORT_RESOURCE_UPDATE);
   cmd.header.cmd_size = sizeof(cmd) + 8;
   cmd.header.object_id = 0x5eed0000beefull;
   cmd.byte_size = 8;
   uint8_t buf[sizeof(cmd) + 8];
   memset(buf, 0, sizeof(buf));
   memcpy(buf, &cmd, sizeof(cmd));
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   EXPECT(rig_record(&r, &r.ring, buf, sizeof(buf)));
   for (int i = 0; i < 3000; i++) {
      if (atomic_load((_Atomic uint32_t *)(void *)(r.mem + HEAD_OFF)) ==
          r.ring.tail)
         break;
      usleep(1000);
   }
   clock_gettime(CLOCK_MONOTONIC, &t1);
   const long ms = (t1.tv_sec - t0.tv_sec) * 1000 +
                   (t1.tv_nsec - t0.tv_nsec) / 1000000;
   fprintf(stderr, "(ran after %ld ms) ", ms);
   EXPECT(rig_drained(&r));
   EXPECT(ms >= 900 && ms < 1800);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A state object whose subobject is an association naming a subobject
 * which is an association naming one ... nested far past anything a
 * description has, executed on a ring from a resource.  The decode
 * refuses it as malformed rather than recursing until the ring thread's
 * stack runs out. */
static int
test_deeply_nested_state_subobject(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   enum { LEVELS = 200000, LEVEL_SIZE = 4 + 8 + 8 };
   const size_t body = 8 + 4 + 4 + 8 + (size_t)LEVELS * LEVEL_SIZE;
   const size_t cmd_size = sizeof(struct npt_command_header) + body;
   const size_t res_size = (cmd_size + 4095) & ~(size_t)4095;
   uint8_t *mem2;
   const int fd2 = rig_shm(res_size, &mem2);
   EXPECT(fd2 >= 0);

   struct npt_command_header h;
   memset(&h, 0, sizeof(h));
   h.cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_ID3D12Device5,
                             NPT_METHOD_ID3D12Device5_CreateStateObject);
   h.cmd_size = (uint32_t)cmd_size;
   h.object_id = 0x7fff0000u; /* nothing of that id: decoded first */
   uint8_t *p = mem2;
   memcpy(p, &h, sizeof(h));
   p += sizeof(h);
   const uint64_t present = 1;
   const uint32_t type = D3D12_STATE_OBJECT_TYPE_EXECUTABLE, one = 1;
   memcpy(p, &present, 8), p += 8;      /* pDesc */
   memcpy(p, &type, 4), p += 4;         /* Type */
   memcpy(p, &one, 4), p += 4;          /* NumSubobjects */
   memcpy(p, &present, 8), p += 8;      /* pSubobjects: one */
   const uint32_t assoc =
      D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION;
   for (unsigned i = 0; i < LEVELS; i++) {
      memcpy(p, &assoc, 4), p += 4;     /* the subobject's Type */
      memcpy(p, &present, 8), p += 8;   /* its association */
      memcpy(p, &present, 8), p += 8;   /* the association's subobject */
   }
   EXPECT(npt_context_import_resource(r.ctx, RES2_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd2, res_size));

   struct npt_cmd_execute_command_stream exec;
   memset(&exec, 0, sizeof(exec));
   exec.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RESOURCE,
      NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   exec.header.cmd_size = sizeof(exec);
   exec.res_id = RES2_ID;
   exec.size = (uint32_t)cmd_size;
   EXPECT(rig_record(&r, &r.ring, &exec, sizeof(exec)));
   EXPECT(rig_fatal(&r));
   rig_fini(&r);
   munmap(mem2, res_size);
   return 0;
}


/* ---- EVENT_FENCE11_SIGNAL ------------------------------------------------ */

/* A stand-in ID3D11Fence: its references counted, its completed value
 * what the stand-in back end last raised it to. */
static int fence_refs;
static uint64_t fence_value;
static int raise_calls;
static void *raise_fence;
static uint64_t raise_value;

static ULONG NPT_STDMETHODCALLTYPE
fence_add_ref(void *self)
{
   (void)self;
   return (ULONG)++fence_refs;
}

static ULONG NPT_STDMETHODCALLTYPE
fence_release(void *self)
{
   (void)self;
   return (ULONG)--fence_refs;
}

static HRESULT NPT_STDMETHODCALLTYPE
fence_query_interface(void *self, const IID *riid, void **out)
{
   (void)riid;
   *out = self;
   fence_refs++;
   return NPT_S_OK;
}

static UINT64 NPT_STDMETHODCALLTYPE
fence_completed(void *self)
{
   (void)self;
   return fence_value;
}

static int asks;
static bool refuse;
/* Raises the stand-in stops short of (S_FALSE) before it raises again. */
static int short_raises;

static int32_t
backend_fence_signal(void *fence, uint64_t value)
{
   if (refuse)
      return (int32_t)0x80070057; /* E_INVALIDARG: no event for it */
   if (!value) {
      asks++;
      return 0;
   }
   raise_calls++;
   raise_fence = fence;
   raise_value = value;
   if (short_raises > 0) {
      short_raises--;
      return 1; /* S_FALSE */
   }
   if (value > fence_value)
      fence_value = value;
   return 0;
}

static void *fence_vtbl[64];
static struct { void **vtbl; } fence_obj = { fence_vtbl };

/* A renderer without a back end, which then has the stand-in's signal (or
 * none), and a fence registered as `fence_id`. */
static bool
fence11_rig_init_as(struct rig *r, uint64_t fence_id, bool can_signal,
                    int backend);

static bool
fence11_rig_init(struct rig *r, uint64_t fence_id, bool can_signal)
{
   return fence11_rig_init_as(r, fence_id, can_signal, -1);
}

static bool
fence11_rig_init_backend(struct rig *r, uint64_t fence_id, int backend)
{
   return fence11_rig_init_as(r, fence_id, true, backend);
}

static bool
fence11_rig_init_as(struct rig *r, uint64_t fence_id, bool can_signal,
                    int backend)
{
   setenv("NPT_D3D11_LIBRARY_PATH", "/nonexistent/libd3d11.dylib", 1);
   setenv("NPT_D3D12_LIBRARY_PATH", "/nonexistent/libd3d12.dylib", 1);
   setenv("NPT_DXGI_LIBRARY_PATH", "/nonexistent/libdxgi.dylib", 1);
   if (!npt_renderer_init(0, NULL))
      return false;
   struct npt_d3d_library *lib = npt_renderer_get_library();
   if (!lib)
      return false;
   lib->pfn_d3d11_fence_signal = can_signal ? backend_fence_signal : NULL;
   if (backend >= 0)
      lib->backend = backend;
   fence_vtbl[0] = (void *)fence_query_interface;
   fence_vtbl[1] = (void *)fence_add_ref;
   fence_vtbl[2] = (void *)fence_release;
   fence_vtbl[NPT_VTBL_ID3D11Fence_GetCompletedValue] = (void *)fence_completed;
   fence_refs = 1; /* the guest's */
   fence_value = 0;
   raise_calls = 0;
   asks = 0;
   refuse = false;
   short_raises = 0;
   raise_fence = NULL;
   raise_value = 0;
   if (!rig_init(r))
      return false;
   npt_context_register_object(r->ctx, fence_id, &fence_obj,
                               NPT_OBJECT_TYPE_ID3D11FENCE);
   return true;
}

static void
fence11_rig_fini(struct rig *r)
{
   rig_fini(r);
   npt_renderer_fini();
}

static struct npt_cmd_fence11_signal
fence11_cmd(uint64_t fence_id, uint64_t value, bool reply)
{
   struct npt_cmd_fence11_signal cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_EVENT, NPT_TRANSPORT_EVENT_FENCE11_SIGNAL);
   cmd.header.cmd_flags = reply ? NPT_CMD_FLAG_REPLY : 0;
   cmd.header.cmd_size = sizeof(cmd);
   cmd.header.object_id = fence_id;
   cmd.value = value;
   return cmd;
}

/* The context's reply stream, at REPLY_OFF of RES_ID. */
static bool
fence11_context_stream(struct rig *r)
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

/* From the context: the back end raises the fence, a reply says S_OK, and
 * the fence is kept with a reference of the host's own. */
static int
test_fence11_signal(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   EXPECT(fence11_context_stream(&r));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 0, true);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + REPLY_OFF);
   EXPECT(reply->header.cmd_type == cmd.header.cmd_type);
   EXPECT(reply->header.cmd_return == 0);
   EXPECT(raise_calls == 0 && asks == 1); /* 0 only asks */
   EXPECT(fence_refs == 2);
   cmd = fence11_cmd(fence_id, 5, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(raise_calls == 1 && raise_fence == &fence_obj && raise_value == 5);
   EXPECT(fence_refs == 2); /* kept once */
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* A back end without the signal: E_NOTIMPL, nothing kept, context fine. */
static int
test_fence11_signal_not_supported(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, false));
   EXPECT(fence11_context_stream(&r));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 0, true);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + REPLY_OFF);
   EXPECT(reply->header.cmd_return == 0x80004001u);
   EXPECT(fence_refs == 1);
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* A back end which has the export but cannot raise this fence (no event
 * for it) refuses the question: E_NOTIMPL, nothing kept, and a raise of
 * it later is refused the same way without the context going fatal. */
static int
test_fence11_back_end_refuses(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   refuse = true;
   EXPECT(fence11_context_stream(&r));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 0, true);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + REPLY_OFF);
   EXPECT(reply->header.cmd_return == 0x80004001u);
   EXPECT(fence_refs == 1);
   cmd = fence11_cmd(fence_id, 5, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(fence_refs == 1);
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* From a ring it would take effect in the stream's order: fatal, and the
 * fence is not raised. */
static int
test_fence11_signal_from_ring(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 5, false);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   EXPECT(rig_fatal(&r));
   EXPECT(raise_calls == 0);
   fence11_rig_fini(&r);
   return 0;
}

/* The question (value 0) raises nothing and may come from a ring. */
static int
test_fence11_question_from_ring(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   EXPECT(rig_set_ring_stream(&r, RES_ID, STREAM_OFF, REPLY_SIZE));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 0, true);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   EXPECT(rig_drained(&r));
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + STREAM_OFF);
   EXPECT(reply->header.cmd_type == cmd.header.cmd_type);
   EXPECT(reply->header.cmd_return == 0);
   EXPECT(raise_calls == 0);
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* An id which is not an ID3D11Fence -- here a device, whose vtable slot
 * the back end would call as a fence's, and which no id of the context
 * names as a fence -- is fatal and raises nothing. */
static int
test_fence11_signal_not_a_fence(void)
{
   struct rig r;
   EXPECT(fence11_rig_init(&r, 0x500, true));
   static void *device_obj[1];
   device_obj[0] = fence_vtbl;
   npt_context_register_object(r.ctx, 0x501, device_obj,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   struct npt_cmd_fence11_signal cmd = fence11_cmd(0x501, 5, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(raise_calls == 0);
   fence11_rig_fini(&r);
   return 0;
}

/* A Wait on `fence` for `value`, decoded on a ring: the context's
 * override of ID3D11DeviceContext4::Wait, around a stand-in Wait. */
static int waits_called;

static HRESULT NPT_STDMETHODCALLTYPE
stand_in_wait(void *self, ID3D11Fence *fence, UINT64 value)
{
   (void)self;
   (void)fence;
   (void)value;
   waits_called++;
   return NPT_S_OK;
}

static void
fence11_wait(struct rig *r, void *fence, uint64_t value)
{
   struct npt_dispatch_context dctx;
   memset(&dctx, 0, sizeof(dctx));
   dctx.data = r->ctx;
   struct npt_command_ID3D11DeviceContext4_Wait args;
   memset(&args, 0, sizeof(args));
   args.pFence = fence;
   args.Value = value;
   npt_fence_dc4_overrides.Wait(&dctx, &args, stand_in_wait);
}

static uint64_t
fence11_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* Up to `ms` for the stand-in back end to have raised the fence to at
 * least `value`. */
static bool
fence11_raised_within(uint64_t value, unsigned ms)
{
   for (unsigned i = 0; i < ms; i++) {
      if (__atomic_load_n(&fence_value, __ATOMIC_ACQUIRE) >= value)
         return true;
      usleep(1000);
   }
   return __atomic_load_n(&fence_value, __ATOMIC_ACQUIRE) >= value;
}

/* Before the rings stop -- a ring thread may be blocked on work behind
 * the fence -- every fence the guest raises goes to the highest value a
 * Wait on it named, and no further: the fence may be shared, and a raise
 * to its maximum would latch it for every process that waits on it.  The
 * host's reference goes with the context. */
static int
test_fence11_raised_at_teardown(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 3, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(fence_refs == 2);
   fence11_wait(&r, &fence_obj, 7);
   npt_context_destroy(r.ctx);
   r.ctx = NULL;
   EXPECT(raise_value == 7);
   EXPECT(fence_refs == 1);
   fence11_rig_fini(&r);
   return 0;
}

/* The same when the rings go fatal; and the context then takes no fence
 * on, and raises a Wait on a fence it keeps as it is decoded, since
 * nothing else will. */
static int
test_fence11_ring_fatal(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   static void *other_vtbl_obj[1];
   other_vtbl_obj[0] = fence_vtbl;
   npt_context_register_object(r.ctx, 0x501, other_vtbl_obj,
                               NPT_OBJECT_TYPE_ID3D11FENCE);
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 3, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   fence11_wait(&r, &fence_obj, 7);
   npt_context_on_ring_fatal(r.ctx);
   EXPECT(raise_value == 7);
   fence11_wait(&r, &fence_obj, 9);
   EXPECT(raise_value == 9);
   const int refs = fence_refs;
   EXPECT(npt_fence11_signal(r.ctx, 0x501, 0) == NPT_E_NOTIMPL);
   EXPECT(fence_refs == refs);
   fence11_rig_fini(&r);
   return 0;
}

/* The guest's last release of a fence it raises lets the host's reference
 * go too, after raising it to what its Waits named; the fence is no longer
 * kept, so a later teardown raises nothing. */
static int
test_fence11_released(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 2, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(fence_refs == 2);
   fence11_wait(&r, &fence_obj, 4);
   npt_context_release_object(r.ctx, fence_id);
   EXPECT(fence_refs == 0);
   EXPECT(raise_value == 4);
   raise_calls = 0;
   npt_context_destroy(r.ctx);
   r.ctx = NULL;
   EXPECT(raise_calls == 0);
   fence11_rig_fini(&r);
   return 0;
}

/* Up to a second for the stand-in fence to reach `value` and for the
 * host to hold `refs` references on it. */
static bool
fence11_settles(uint64_t value, int refs)
{
   for (int i = 0; i < 1000; i++) {
      if (fence_value >= value && fence_refs == refs)
         return true;
      usleep(1000);
   }
   return false;
}

/* The back end stops short of the guest's raise (S_FALSE): the raise is
 * asked again soon, not left until the hold limit lets work go (before:
 * never asked again). */
static int
test_fence11_short_raise_is_asked_again(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   short_raises = 1;
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 5, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(raise_calls == 1 && fence_value == 0);
   EXPECT(fence11_settles(5, 2));
   EXPECT(raise_calls == 2);
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* The guest lets go of a fence whose Waits hold work, and the back end
 * stops short of the raise past them: the host keeps the fence and asks
 * again, and lets go of it once the raise lands (before: it let go at
 * once, and the work stayed held). */
static int
test_fence11_released_with_a_short_raise(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 2, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   fence11_wait(&r, &fence_obj, 4);
   short_raises = 1;
   npt_context_release_object(r.ctx, fence_id);
   EXPECT(fence_value == 2 && fence_refs == 1);
   EXPECT(fence11_settles(4, 0));
   EXPECT(!r.ctx->cs_fatal_error);
   fence11_rig_fini(&r);
   return 0;
}

/* Past the 16 fences there was room for, a context keeps taking fences
 * on, and one past its room is refused to the guest (E_OUTOFMEMORY), not
 * made fatal. */
static int
test_fence11_many_fences(void)
{
   struct rig r;
   EXPECT(fence11_rig_init(&r, 0x500, true));
   EXPECT(fence11_context_stream(&r));
   static void *objs[80][1];
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + REPLY_OFF);
   uint32_t ok = 0, refused = 0;
   for (unsigned i = 0; i < 80; i++) {
      objs[i][0] = fence_vtbl;
      npt_context_register_object(r.ctx, 0x600 + i, objs[i],
                                  NPT_OBJECT_TYPE_ID3D11FENCE);
      struct npt_cmd_fence11_signal cmd = fence11_cmd(0x600 + i, 0, true);
      EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
      EXPECT(!r.ctx->cs_fatal_error);
      if (reply->header.cmd_return == 0)
         ok++;
      else if (reply->header.cmd_return == 0x8007000Eu)
         refused++;
   }
   EXPECT(ok >= 17 && ok + refused == 80);
   fence11_rig_fini(&r);
   return 0;
}

/* A Wait through another interface pointer of a kept fence is that
 * fence's: slots go by COM identity. */
static void *alias_vtbl[64];
static struct { void **vtbl; } alias_obj = { alias_vtbl };

static HRESULT NPT_STDMETHODCALLTYPE
alias_query_interface(void *self, const IID *riid, void **out)
{
   (void)self;
   (void)riid;
   *out = &fence_obj; /* IUnknown: the fence */
   fence_refs++;
   return NPT_S_OK;
}

static int
test_fence11_wait_by_identity(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   memcpy(alias_vtbl, fence_vtbl, sizeof(alias_vtbl));
   alias_vtbl[0] = (void *)alias_query_interface;
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 1, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   fence11_wait(&r, &alias_obj, 6);
   npt_context_destroy(r.ctx);
   r.ctx = NULL;
   EXPECT(raise_value == 6);
   fence11_rig_fini(&r);
   return 0;
}

/* The ask can reach the host before the Create its id names, which is on
 * a ring still decoding: it waits for it, as a use on a ring does, and an
 * id registered as IUnknown resolves to the fence's ID3D11Fence id. */
static struct rig *late_rig;

static void *
late_register(void *arg)
{
   (void)arg;
   usleep(50 * 1000);
   npt_context_register_object(late_rig->ctx, 0x502, &fence_obj,
                               NPT_OBJECT_TYPE_ID3D11FENCE);
   return NULL;
}

static int
test_fence11_ask_before_create(void)
{
   struct rig r;
   EXPECT(fence11_rig_init(&r, 0x500, true));
   EXPECT(fence11_context_stream(&r));
   late_rig = &r;
   pthread_t t;
   EXPECT(pthread_create(&t, NULL, late_register, NULL) == 0);
   struct npt_cmd_fence11_signal cmd = fence11_cmd(0x502, 0, true);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   pthread_join(t, NULL);
   const struct npt_cmd_fence11_signal_reply *reply =
      (const void *)(r.mem + REPLY_OFF);
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(reply->header.cmd_return == 0);
   /* The fence as IUnknown, under an id of its own. */
   npt_context_register_object(r.ctx, 0x503, &fence_obj,
                               NPT_OBJECT_TYPE_IUNKNOWN);
   cmd = fence11_cmd(0x503, 4, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(raise_value == 4);
   fence11_rig_fini(&r);
   return 0;
}

/* A raise inside a ring submission is decoded on the ring: refused, and
 * the context goes fatal. */
static int
test_fence11_raise_in_ring_submit(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init(&r, fence_id, true));
   struct npt_cmd_fence11_signal inner = fence11_cmd(fence_id, 5, false);
   EXPECT(rig_submit(&r, 0, 1, &inner, sizeof(inner)));
   EXPECT(rig_fatal(&r));
   EXPECT(raise_calls == 0);
   fence11_rig_fini(&r);
   return 0;
}

/* Work a Wait has held past the back end's bound (3 s on DXMT) is let go
 * -- on a context with no monitored ring, by the context itself -- by
 * raising the fence to that Wait's value; each Wait keeps its own clock,
 * so a later, higher Wait neither restarts the first one's nor goes
 * early; and a Wait the fence reached by itself is never raised for. */
static int
test_fence11_let_go(void)
{
   struct rig r;
   const uint64_t fence_id = 0x500;
   EXPECT(fence11_rig_init_backend(&r, fence_id, NPT_BACKEND_DXMT));
   struct npt_cmd_fence11_signal cmd = fence11_cmd(fence_id, 1, false);
   EXPECT(npt_context_submit_cmd(r.ctx, &cmd, sizeof(cmd)));
   const uint64_t t0 = fence11_ms();
   fence11_wait(&r, &fence_obj, 5);
   usleep(1500 * 1000);
   fence11_wait(&r, &fence_obj, 6);
   /* The first is let go at t0 + 3 s, the second not before t0 + 4.5 s. */
   EXPECT(fence11_raised_within(5, 2500));
   const uint64_t t5 = fence11_ms() - t0;
   EXPECT(t5 >= 2900 && t5 < 3800);
   EXPECT(__atomic_load_n(&fence_value, __ATOMIC_ACQUIRE) == 5);
   EXPECT(fence11_raised_within(6, 2000));
   const uint64_t t6 = fence11_ms() - t0;
   EXPECT(t6 >= 4400);
   /* Reached by the GPU: nothing to let go. */
   const int calls = raise_calls;
   __atomic_store_n(&fence_value, 20, __ATOMIC_RELEASE);
   fence11_wait(&r, &fence_obj, 12);
   usleep(3500 * 1000);
   EXPECT(raise_calls == calls);
   fence11_rig_fini(&r);
   return 0;
}

/* A call that may hang (a teardown joining a thread that never ends): it
 * runs on a thread of its own, and a test which waits for it longer than
 * `ms` fails and ends the program, whose hung thread cannot be undone. */
struct bounded_call {
   void (*fn)(void *);
   void *arg;
   _Atomic bool done;
};

static void *
bounded_call_thread(void *p)
{
   struct bounded_call *c = p;
   c->fn(c->arg);
   atomic_store(&c->done, true);
   return NULL;
}

static bool
run_bounded(void (*fn)(void *), void *arg, unsigned ms)
{
   static struct bounded_call c;
   c.fn = fn;
   c.arg = arg;
   atomic_store(&c.done, false);
   pthread_t t;
   if (pthread_create(&t, NULL, bounded_call_thread, &c))
      return false;
   for (unsigned i = 0; i < ms && !atomic_load(&c.done); i++)
      usleep(1000);
   if (!atomic_load(&c.done)) {
      fprintf(stderr, "FAIL (still running after %u ms; giving up)\n", ms);
      fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed - 1,
              tests_run);
      _exit(1);
   }
   pthread_join(t, NULL);
   return true;
}

static void
bounded_rig_fini(void *r)
{
   rig_fini(r);
}

/* The id a guest names and never creates. */
enum { NEVER_RING_ID = 4242 };

/* A ring waits (WAIT_PEER) on a ring the guest never creates, and the
 * context goes: the waiting ring's thread gives up, and the teardown which
 * joins it ends. */
static int
test_context_destroyed_while_a_ring_waits_for_a_ring_never_created(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   const struct npt_cmd_wait_peer_ring wait = wait_peer_cmd(NEVER_RING_ID, 24);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   usleep(50000);
   EXPECT(run_bounded(bounded_rig_fini, &r, 3000));
   return 0;
}

struct destroy_ring_call {
   struct rig *r;
   uint64_t id;
   bool ok;
};

static void
destroy_ring_call(void *p)
{
   struct destroy_ring_call *c = p;
   struct npt_cmd_destroy_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_DESTROY);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = c->id;
   c->ok = npt_context_submit_cmd(c->r->ctx, &cmd, sizeof(cmd));
}

/* The same, ended by the waiting ring's DESTROY_RING: the ring's thread
 * gives up the wait when it is stopped, and the context goes on. */
static int
test_ring_destroyed_while_it_waits_for_a_ring_never_created(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   const struct npt_cmd_wait_peer_ring wait = wait_peer_cmd(NEVER_RING_ID, 24);
   EXPECT(rig_record(&r, &r.peer, &wait, sizeof(wait)));
   usleep(50000);
   struct destroy_ring_call c = { &r, PEER_RING_ID, false };
   EXPECT(run_bounded(destroy_ring_call, &c, 3000));
   EXPECT(c.ok);
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(rig_advance(&r, 2));
   EXPECT(rig_drained(&r));
   rig_fini(&r);
   return 0;
}

/* A COM_RELEASE which waits for a ring position, as raw bytes. */
struct release_cmd {
   struct npt_command_header header;
   struct npt_cmd_com_release_wait wait;
};

static struct release_cmd
release_cmd(uint64_t object_id, uint64_t ring_id, uint32_t seqno)
{
   struct release_cmd cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                                NPT_TRANSPORT_COM_RELEASE);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.header.object_id = object_id;
   cmd.wait.ring_id = ring_id;
   cmd.wait.seqno = seqno;
   return cmd;
}

static void
submit_release_call(void *p)
{
   struct rig *r = p;
   const struct release_cmd cmd = release_cmd(0x7fff1000u, NEVER_RING_ID, 24);
   npt_context_submit_cmd(r->ctx, &cmd, sizeof(cmd));
}

/* The context path decodes a release ordered after a ring the guest never
 * created: it is the thread which would register that ring, so it does
 * not wait for it, and the context goes on. */
static int
test_context_release_naming_a_ring_never_created(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(run_bounded(submit_release_call, &r, 3000));
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(rig_advance(&r, 2));
   EXPECT(rig_drained(&r));
   rig_fini(&r);
   return 0;
}

/* A ring decodes such a release, and the context goes: the ring's thread
 * gives up the wait as WAIT_PEER's does. */
static int
test_context_destroyed_while_a_ring_release_waits_for_a_ring_never_created(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   const struct release_cmd cmd = release_cmd(0x7fff1000u, NEVER_RING_ID, 24);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   usleep(50000);
   EXPECT(run_bounded(bounded_rig_fini, &r, 3000));
   return 0;
}

/* Milliseconds since `t0`. */
static long
ms_since(const struct timespec *t0)
{
   struct timespec t1;
   clock_gettime(CLOCK_MONOTONIC, &t1);
   return (t1.tv_sec - t0->tv_sec) * 1000 +
          (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Up to three seconds for the context to go fatal. */
static void
wait_fatal(struct rig *r)
{
   for (int i = 0; i < 3000 && !r->ctx->cs_fatal_error; i++)
      usleep(1000);
}

/* A ring waits (WAIT_PEER) on a ring the guest never creates, with a
 * submission and its fence behind the wait: the ring gives up after about
 * a second and the context is fatal, so the fence retires and the guest
 * reads FATAL, rather than the fence holding its timeline for as long as
 * the ring lives. */
static int
test_ring_waiting_for_a_ring_never_created_gives_up(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   const struct npt_cmd_wait_peer_ring wait = wait_peer_cmd(NEVER_RING_ID, 24);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   wait_fatal(&r);
   const long ms = ms_since(&t0);
   fprintf(stderr, "(fatal after %ld ms) ", ms);
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(ms >= 900 && ms < 2000);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* A COM_RELEASE which waits for positions on three rings. */
struct release3_cmd {
   struct npt_command_header header;
   struct npt_cmd_com_release_wait wait[3];
};

/* A ring decodes a release ordered after three rings the guest never
 * creates: the bound is the ring's, not each name's, so the context is
 * fatal after about a second and the fence behind it retires. */
static int
test_ring_release_naming_rings_never_created_gives_up(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct release3_cmd cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                                NPT_TRANSPORT_COM_RELEASE);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.header.object_id = 0x7fff1000u;
   for (uint32_t i = 0; i < 3; i++) {
      cmd.wait[i].ring_id = NEVER_RING_ID + i;
      cmd.wait[i].seqno = 24;
   }
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   wait_fatal(&r);
   const long ms = ms_since(&t0);
   fprintf(stderr, "(fatal after %ld ms) ", ms);
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(ms >= 900 && ms < 2000);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* A ring names a ring whose CREATE_RING the context path decodes 400 ms
 * later, at a position the guest has published there already: the ring
 * waits for it, and runs on once the named ring reaches the position; the
 * context is not fatal. */
static int
test_ring_waits_for_a_ring_created_late(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   r.peer = (struct rig_ring){ .id = PEER_RING_ID, .tail_off = PEER_TAIL_OFF,
                               .status_off = PEER_STATUS_OFF,
                               .buf_off = PEER_BUF_OFF };
   EXPECT(rig_advance_ring(&r, &r.peer, 1)); /* its NOTIFY misses */
   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(400000);
   EXPECT(count_retired() == 0);
   EXPECT(!r.ctx->cs_fatal_error);
   struct rig_ring created;
   EXPECT(rig_create_ring(&r, &created, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   EXPECT(rig_drained(&r));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(!was_retired_fatal(0));
   /* Past the bound since the name, the context stays well. */
   usleep(1000000);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

static bool
rig_destroy_ring(struct rig *r, uint64_t id)
{
   struct destroy_ring_call c = { r, id, false };
   destroy_ring_call(&c);
   return c.ok;
}

/* A ring made and destroyed again and again under one id: the context
 * remembers the id once, and goes on. */
static int
test_ring_id_made_and_destroyed_again(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   for (int i = 0; i < 2000; i++) {
      EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                             PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
      EXPECT(rig_destroy_ring(&r, PEER_RING_ID));
   }
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(r.ctx->destroyed_ring_count == 1);
   rig_fini(&r);
   return 0;
}

/* Rings made and destroyed under ever new ids: the ids a context keeps
 * are bounded, and the destroy past the bound makes the context fatal. */
static int
test_destroyed_ring_ids_are_bounded(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   int fatal_at = -1;
   for (int i = 0; i < 2000 && fatal_at < 0; i++) {
      EXPECT(rig_create_ring(&r, &r.peer, 1000 + i, PEER_HEAD_OFF,
                             PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
      rig_destroy_ring(&r, 1000 + i);
      if (r.ctx->cs_fatal_error)
         fatal_at = i;
   }
   EXPECT(fatal_at == 1024);
   EXPECT(r.ctx->destroyed_ring_count == 1024);
   rig_fini(&r);
   return 0;
}

/* A resource of its own for rings the bound tests make: each ring's words
 * and buffer in a slot of their own, since a running ring writes its
 * status word and a ring made on words not zero is refused. */
enum {
   RES4_ID = 4,
   RES4_SLOT = 8192,
   RES4_SLOTS = 16,
   RES4_SIZE = RES4_SLOT * RES4_SLOTS,
};

static bool
rig_import_res4(struct rig *r, uint8_t **mem4)
{
   const int fd4 = rig_shm(RES4_SIZE, mem4);
   return fd4 >= 0 &&
          npt_context_import_resource(r->ctx, RES4_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd4, RES4_SIZE);
}

/* A ring of `id` in slot `slot` of RES4. */
static bool
rig_create_ring_in_slot(struct rig *r, uint64_t id, uint32_t slot)
{
   struct rig_ring ring;
   const uint32_t base = slot * RES4_SLOT;
   return rig_create_ring_in(r, &ring, id, RES4_ID, base + HEAD_OFF,
                             base + TAIL_OFF, base + STATUS_OFF,
                             base + BUF_OFF);
}

static uint32_t
live_rings(struct rig *r, uint64_t id, uint32_t *named)
{
   uint32_t live = 0;
   *named = 0;
   mtx_lock(&r->ctx->ring_mutex);
   list_for_each_entry(struct npt_ring, ring, &r->ctx->rings, head) {
      live++;
      *named += ring->id == id;
   }
   mtx_unlock(&r->ctx->ring_mutex);
   return live;
}

/* Rings made under new ids and never destroyed: the context takes 16
 * live rings, the rig's own included, and the CREATE_RING past them
 * fails and makes the context fatal. */
static int
test_live_rings_are_bounded(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint8_t *mem4;
   EXPECT(rig_import_res4(&r, &mem4));
   int fatal_at = -1;
   for (int i = 0; i < RES4_SLOTS && fatal_at < 0; i++) {
      EXPECT(rig_create_ring_in_slot(&r, 100 + i, i));
      if (r.ctx->cs_fatal_error)
         fatal_at = i;
   }
   fprintf(stderr, "(fatal at the %dth extra ring) ", fatal_at + 1);
   EXPECT(fatal_at == 15);
   uint32_t named;
   EXPECT(live_rings(&r, 115, &named) == 16);
   EXPECT(named == 0);
   rig_fini(&r);
   munmap(mem4, RES4_SIZE);
   return 0;
}

/* A destroyed ring leaves room for another: a guest making and destroying
 * rings never meets the bound. */
static int
test_destroyed_ring_leaves_room(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint8_t *mem4;
   EXPECT(rig_import_res4(&r, &mem4));
   for (int i = 0; i < 15; i++)
      EXPECT(rig_create_ring_in_slot(&r, 100 + i, i));
   for (int i = 0; i < 100; i++) {
      const uint32_t slot = i % 15;
      EXPECT(rig_destroy_ring(&r, 100 + i));
      /* The destroyed ring's words, as a guest makes them for a new
       * ring. */
      memset(mem4 + slot * RES4_SLOT, 0, BUF_OFF);
      EXPECT(rig_create_ring_in_slot(&r, 115 + i, slot));
   }
   EXPECT(!r.ctx->cs_fatal_error);
   uint32_t named;
   EXPECT(live_rings(&r, RING_ID, &named) == 16);
   EXPECT(rig_advance(&r, 2));
   EXPECT(rig_drained(&r));
   rig_fini(&r);
   munmap(mem4, RES4_SIZE);
   return 0;
}

/* A CREATE_RING naming the id of a live ring fails and makes the context
 * fatal; the live ring is still the one ring of that id, and the refused
 * create wrote nothing into the memory it named. */
static int
test_duplicate_live_ring_id(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint8_t *mem4;
   EXPECT(rig_import_res4(&r, &mem4));
   EXPECT(rig_advance(&r, 2));
   EXPECT(rig_drained(&r));
   struct npt_ring *live = npt_ring_find_by_id(r.ctx, RING_ID);
   EXPECT(live);
   EXPECT(rig_create_ring_in_slot(&r, RING_ID, 0));
   EXPECT(r.ctx->cs_fatal_error);
   uint32_t named;
   EXPECT(live_rings(&r, RING_ID, &named) == 1);
   EXPECT(named == 1);
   EXPECT(npt_ring_find_by_id(r.ctx, RING_ID) == live);
   bool untouched = true;
   for (uint32_t i = 0; i < RES4_SIZE; i++)
      untouched &= mem4[i] == 0;
   EXPECT(untouched);
   rig_fini(&r);
   munmap(mem4, RES4_SIZE);
   return 0;
}

/* A ring waits (WAIT_VQ_SEQNO) for a virtqueue seqno the guest never
 * submits, with a submission and its fence behind the wait: the ring
 * gives up after about a second and the context is fatal, so the fence
 * retires with FATAL rather than holding its timeline for as long as the
 * ring lives. */
static int
test_virtqueue_seqno_never_submitted(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.ring, &held_at));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   wait_fatal(&r);
   const long ms = ms_since(&t0);
   fprintf(stderr, "(%s after %ld ms) ", r.ctx->cs_fatal_error ? "fatal" :
           "still not fatal", ms);
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(ms >= 900 && ms < 2000);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* A ring waits for a seqno the context path submits 300 ms later: it runs
 * on, and the context is not fatal. */
static int
test_virtqueue_seqno_submitted_late(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.ring, &held_at));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(300000);
   EXPECT(count_retired() == 0);
   EXPECT(rig_release_ring(&r, &r.ring));
   EXPECT(rig_drained(&r));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(!was_retired_fatal(0));
   usleep(1000000);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A submission and its fence behind whatever r.ring was given, then up
 * to three seconds for the context to go fatal: the milliseconds it took,
 * or -1 when it did not.  The fence must then have retired with FATAL. */
static long
fatal_with_fence_ms(struct rig *r, const struct timespec *t0)
{
   if (!rig_submit(r, r->ring.tail, 1, NULL, 0) ||
       !npt_context_submit_fence(r->ctx, 1, 1))
      return -1;
   wait_fatal(r);
   const long ms = ms_since(t0);
   fprintf(stderr, "(%s after %ld ms) ", r->ctx->cs_fatal_error ? "fatal" :
           "still not fatal", ms);
   if (!r->ctx->cs_fatal_error || !wait_retired(1) || !was_retired(0, 1, 1) ||
       !was_retired_fatal(0))
      return -1;
   return ms;
}

/* A ring waits for a live ring the guest never wrote to reach a position:
 * a position past the tail, which may never come.  The context is fatal
 * at once and the fence behind the wait retires, rather than both rings
 * holding for as long as they live. */
static int
test_wait_for_a_ring_never_written(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   const struct npt_cmd_wait_peer_ring wait = wait_peer_cmd(PEER_RING_ID, 24);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   const long ms = fatal_with_fence_ms(&r, &t0);
   EXPECT(ms >= 0 && ms < 500);
   rig_fini(&r);
   return 0;
}

/* The same for a ring the guest wrote, at a position past what it
 * published there. */
static int
test_wait_past_the_tail(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   EXPECT(rig_advance_ring(&r, &r.peer, 1));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail + 24);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   const long ms = fatal_with_fence_ms(&r, &t0);
   EXPECT(ms >= 0 && ms < 500);
   rig_fini(&r);
   return 0;
}

/* A ring decodes a release ordered after another ring reaching a position
 * past its tail: the release would wait for as long as that ring lives.
 * The context is fatal. */
static int
test_release_past_the_tail(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   EXPECT(rig_advance_ring(&r, &r.peer, 1));
   const struct release_cmd cmd =
      release_cmd(0x7fff1000u, PEER_RING_ID, r.peer.tail + 24);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   wait_fatal(&r);
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

struct wait_ring_seqno_call {
   struct rig *r;
   uint32_t seqno;
};

static void
wait_ring_seqno_call(void *p)
{
   struct wait_ring_seqno_call *c = p;
   struct npt_cmd_wait_ring_seqno cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_WAIT_SEQNO);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = RING_ID;
   cmd.seqno = c->seqno;
   npt_context_submit_cmd(c->r->ctx, &cmd, sizeof(cmd));
}

/* The context path waits (RING_WAIT_SEQNO) for a busy ring to reach a
 * position past its tail.  The ring is not idle, so its own check for an
 * unreachable wait never runs: the context path would wait for as long as
 * the ring is busy.  The command is fatal as it is decoded. */
static int
test_context_wait_past_the_tail_of_a_busy_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.ring, &held_at));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   struct wait_ring_seqno_call c = { &r, held_at + 24 };
   EXPECT(run_bounded(wait_ring_seqno_call, &c, 3000));
   const long ms = ms_since(&t0);
   fprintf(stderr, "(%ld ms) ", ms);
   EXPECT(r.ctx->cs_fatal_error);
   /* At once, not once the busy ring gives up its own wait. */
   EXPECT(ms < 500);
   rig_fini(&r);
   return 0;
}

/* Write commands into a ring without publishing them. */
static void
rig_stage(struct rig *r, struct rig_ring *ring, const void *cmds,
          uint32_t size)
{
   uint8_t *mem = ring->mem ? ring->mem : r->mem;
   for (uint32_t i = 0; i < size; i++)
      mem[ring->buf_off + ((ring->tail + i) & (BUF_SIZE - 1))] =
         ((const uint8_t *)cmds)[i];
   ring->tail += size;
}

/* Publish what was staged and tell the host. */
static bool
rig_publish(struct rig *r, struct rig_ring *ring)
{
   return rig_record(r, ring, NULL, 0);
}

/* Two rings, each with a WAIT_PEER for the other to get past its own, all
 * published before the host decodes either: every position named is
 * published, and neither ring ever reaches it.  The wait that closes the
 * cycle makes the context fatal, and the fence behind it retires. */
static int
test_wait_cycle(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   struct npt_command_header nop;
   memset(&nop, 0, sizeof(nop));
   nop.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                         NPT_TRANSPORT_COM_RELEASE);
   nop.object_id = 0x7fff0000u;
   nop.cmd_size = sizeof(nop);
   const uint32_t end =
      (uint32_t)(sizeof(struct npt_cmd_wait_peer_ring) + sizeof(nop));
   const struct npt_cmd_wait_peer_ring a = wait_peer_cmd(PEER_RING_ID, end);
   const struct npt_cmd_wait_peer_ring b = wait_peer_cmd(RING_ID, end);
   rig_stage(&r, &r.ring, &a, sizeof(a));
   rig_stage(&r, &r.ring, &nop, sizeof(nop));
   rig_stage(&r, &r.peer, &b, sizeof(b));
   rig_stage(&r, &r.peer, &nop, sizeof(nop));
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   EXPECT(rig_publish(&r, &r.peer));
   EXPECT(rig_publish(&r, &r.ring));
   const long ms = fatal_with_fence_ms(&r, &t0);
   EXPECT(ms >= 0 && ms < 500);
   rig_fini(&r);
   return 0;
}

/* Legitimate waits in a chain: the rig's ring waits for the peer, the
 * peer for a third ring busy with long work, each at a position published.
 * No cycle: everything waits until the third ring is let go, then runs
 * on, and the context is not fatal. */
static int
test_wait_chain_is_not_a_cycle(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   uint8_t *mem4;
   EXPECT(rig_import_res4(&r, &mem4));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   struct rig_ring third;
   EXPECT(rig_create_ring_in(&r, &third, 300, RES4_ID, HEAD_OFF, TAIL_OFF,
                             STATUS_OFF, BUF_OFF));
   third.mem = mem4;
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &third, &held_at));
   const struct npt_cmd_wait_peer_ring on_third = wait_peer_cmd(300, held_at);
   EXPECT(rig_record(&r, &r.peer, &on_third, sizeof(on_third)));
   EXPECT(rig_advance_ring(&r, &r.peer, 1));
   const struct npt_cmd_wait_peer_ring on_peer =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail);
   EXPECT(rig_record(&r, &r.ring, &on_peer, sizeof(on_peer)));
   EXPECT(rig_advance(&r, 1));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(200000);
   EXPECT(count_retired() == 0);
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(rig_release_ring(&r, &third));
   EXPECT(rig_drained(&r));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(!was_retired_fatal(0));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   munmap(mem4, RES4_SIZE);
   return 0;
}

/* A ring waits for a busy peer at a position the guest published there
 * and then took back: the tail moves back below the position once the
 * wait has started, and the peer, let go, stops short of it.  The waiter
 * sees the tail go back and the context is fatal, so the fence behind the
 * wait retires, rather than both holding for as long as the rings live. */
static int
test_wait_for_a_position_taken_back(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.peer, &held_at));
   /* Let the peer take in what was published and stop in its hold before
    * the tail moves: what it read is all it decodes until let go. */
   usleep(50000);
   /* A command which does nothing goes where the tail is raised to, so a
    * peer which did read the raised tail would satisfy the wait, and the
    * test fail, rather than stop on bytes never written. */
   struct npt_command_header nop;
   memset(&nop, 0, sizeof(nop));
   nop.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                         NPT_TRANSPORT_COM_RELEASE);
   nop.object_id = 0x7fff0000u;
   nop.cmd_size = sizeof(nop);
   rig_stage(&r, &r.peer, &nop, sizeof(nop));
   r.peer.tail = held_at;
   _Atomic uint32_t *peer_tail =
      (_Atomic uint32_t *)(void *)(r.mem + PEER_TAIL_OFF);
   atomic_store(peer_tail, held_at + 24);
   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, held_at + 24);
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   EXPECT(rig_submit(&r, r.ring.tail, 1, NULL, 0));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 1));
   usleep(50000);
   EXPECT(!r.ctx->cs_fatal_error);
   atomic_store(peer_tail, held_at);
   EXPECT(rig_release_ring(&r, &r.peer));
   wait_fatal(&r);
   EXPECT(r.ctx->cs_fatal_error);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 1));
   EXPECT(was_retired_fatal(0));
   rig_fini(&r);
   return 0;
}

/* A ring's WAIT_VQ_SEQNO names another ring, whose seqno the context path
 * then submits.  A ring waits for its own seqno only: the other ring is
 * one its thread holds no pin on.  The context is fatal at once (before:
 * the ring waited on the other ring and ran on). */
static int
test_virtqueue_wait_naming_another_ring(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   struct npt_cmd_wait_virtqueue_seqno wait;
   memset(&wait, 0, sizeof(wait));
   wait.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RING, NPT_TRANSPORT_RING_WAIT_VQ_SEQNO);
   wait.header.cmd_size = sizeof(wait);
   wait.ring_id = PEER_RING_ID;
   wait.seqno = 1;
   EXPECT(rig_record(&r, &r.ring, &wait, sizeof(wait)));
   r.peer.vq = 1;
   EXPECT(rig_release_ring(&r, &r.peer));
   EXPECT(rig_fatal(&r));
   rig_fini(&r);
   return 0;
}

/* ---- DESTROY_RING decodes what was published before it ---------------- */

static void *drain_vtbl[64];
static struct { void **vtbl; } drain_output = { drain_vtbl },
                               drain_device = { drain_vtbl };

/* A stand-in IDXGIOutput whose TakeOwnership blocks until let go: a
 * back-end call that does not return. */
static pthread_mutex_t block_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t block_cond = PTHREAD_COND_INITIALIZER;
static bool blocked, unblock;

static HRESULT NPT_STDMETHODCALLTYPE
blocking_take_ownership(void *self, void *device, BOOL exclusive)
{
   (void)self, (void)device, (void)exclusive;
   pthread_mutex_lock(&block_lock);
   blocked = true;
   while (!unblock)
      pthread_cond_wait(&block_cond, &block_lock);
   pthread_mutex_unlock(&block_lock);
   return NPT_S_OK;
}

static void
unblock_take_ownership(void)
{
   pthread_mutex_lock(&block_lock);
   unblock = true;
   pthread_cond_broadcast(&block_cond);
   pthread_mutex_unlock(&block_lock);
}

static void *block_vtbl[64];
static struct { void **vtbl; } block_output = { block_vtbl };

enum { DRAIN_OUTPUT_ID = 0x600, DRAIN_DEVICE_ID = 0x601,
       BLOCK_OUTPUT_ID = 0x602 };

static void
drain_objects(struct rig *r)
{
   drain_vtbl[0] = block_vtbl[0] = (void *)output_query_interface;
   drain_vtbl[1] = block_vtbl[1] = (void *)output_add_ref_release;
   drain_vtbl[2] = block_vtbl[2] = (void *)output_add_ref_release;
   drain_vtbl[NPT_VTBL_IDXGIOutput_TakeOwnership] =
      (void *)output_take_ownership;
   block_vtbl[NPT_VTBL_IDXGIOutput_TakeOwnership] =
      (void *)blocking_take_ownership;
   npt_context_register_object(r->ctx, DRAIN_OUTPUT_ID, &drain_output,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   npt_context_register_object(r->ctx, BLOCK_OUTPUT_ID, &block_output,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   take_calls = 0;
   take_device = NULL;
   blocked = unblock = false;
}

/* IDXGIOutput::TakeOwnership of `output_id` for `device_id`. */
struct take_cmd {
   struct npt_command_header h;
   uint64_t device;
   BOOL exclusive;
} __attribute__((packed));

static struct take_cmd
take_cmd(uint64_t output_id, uint64_t device_id)
{
   struct take_cmd cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.h.cmd_type = NPT_CMD_TYPE(255, NPT_IFACE_ID_IDXGIOutput,
                                 NPT_METHOD_IDXGIOutput_TakeOwnership);
   cmd.h.object_id = output_id;
   cmd.h.cmd_size = sizeof(cmd);
   cmd.device = device_id;
   cmd.exclusive = 1;
   return cmd;
}

struct timed_destroy {
   pthread_t thread;
   struct destroy_ring_call call;
   struct timespec t0;
   long ms;
};

static void *
timed_destroy_thread(void *p)
{
   struct timed_destroy *d = p;
   destroy_ring_call(&d->call);
   d->ms = ms_since(&d->t0);
   return NULL;
}

static bool
start_destroy(struct timed_destroy *d, struct rig *r, uint64_t id)
{
   d->call = (struct destroy_ring_call){ r, id, false };
   d->ms = -1;
   clock_gettime(CLOCK_MONOTONIC, &d->t0);
   return pthread_create(&d->thread, NULL, timed_destroy_thread, d) == 0;
}

/* A ring's published commands are a call waiting for an object another
 * ring has yet to register, and a second call behind it; the guest then
 * destroys the ring.  The object is registered while the DESTROY_RING
 * runs: both calls run, the ring is destroyed at its tail, and the context
 * is not fatal (before: the stop ended the wait, and neither ran). */
static int
test_destroy_runs_what_was_published(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   const struct take_cmd waits = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   const struct take_cmd then = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   rig_stage(&r, &r.peer, &waits, sizeof(waits));
   rig_stage(&r, &r.peer, &then, sizeof(then));
   EXPECT(rig_publish(&r, &r.peer));
   usleep(50000);
   EXPECT(take_calls == 0);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, PEER_RING_ID));
   usleep(100000);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   pthread_join(d.thread, NULL);
   fprintf(stderr, "(destroyed after %ld ms) ", d.ms);
   EXPECT(d.call.ok);
   EXPECT(take_calls == 2);
   EXPECT(take_device == &drain_device);
   EXPECT(atomic_load((_Atomic uint32_t *)(void *)(r.mem + PEER_HEAD_OFF)) ==
          r.peer.tail);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring's published commands are a WAIT_PEER on a ring inside a back-end
 * call that does not return, and a call behind it; the guest destroys the
 * waiting ring.  The DESTROY_RING gives the drain about a second, then
 * stops the ring where it is: the call behind the cut wait does not run,
 * and the context is not fatal (before: the stop ended the wait at once
 * and the call ran, unordered). */
static int
test_destroy_drain_is_bounded(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   const struct take_cmd hangs = take_cmd(BLOCK_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_record(&r, &r.peer, &hangs, sizeof(hangs)));
   for (int i = 0; i < 1000 && !blocked; i++)
      usleep(1000);
   EXPECT(blocked);

   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail);
   const struct take_cmd behind = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   rig_stage(&r, &r.ring, &wait, sizeof(wait));
   rig_stage(&r, &r.ring, &behind, sizeof(behind));
   EXPECT(rig_publish(&r, &r.ring));
   usleep(50000);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, RING_ID));
   pthread_join(d.thread, NULL);
   fprintf(stderr, "(destroyed after %ld ms) ", d.ms);
   EXPECT(d.call.ok);
   EXPECT(d.ms >= 900 && d.ms < 2000);
   EXPECT(take_calls == 0);
   EXPECT(!r.ctx->cs_fatal_error);

   unblock_take_ownership();
   rig_fini(&r);
   return 0;
}

/* A ring submission's command is inside a back-end call when the guest
 * destroys the ring; the call returns once the DESTROY_RING has stopped
 * the ring.  The command ran to its end, so its fence retires without
 * FATAL (before: the stop counted it as cut short). */
static int
test_destroy_while_a_submission_runs(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   const struct take_cmd hangs = take_cmd(BLOCK_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_submit(&r, r.ring.tail, 1, &hangs, sizeof(hangs)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 5));
   for (int i = 0; i < 1000 && !blocked; i++)
      usleep(1000);
   EXPECT(blocked);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, RING_ID));
   usleep(100000);
   unblock_take_ownership();
   pthread_join(d.thread, NULL);
   EXPECT(d.call.ok);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 5));
   EXPECT(!was_retired_fatal(0));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring's published command waits for an object another ring has yet to
 * register, and a ring submission is due where the ring's stream ends;
 * the guest destroys the ring, and the object comes during the
 * DESTROY_RING.  The drain runs both: the command, then the submission,
 * whose fence retires without FATAL. */
static int
test_destroy_runs_a_submission_at_the_tail(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   const struct take_cmd waits = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_record(&r, &r.ring, &waits, sizeof(waits)));
   const struct take_cmd then = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_submit(&r, r.ring.tail, 1, &then, sizeof(then)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 6));
   usleep(50000);
   EXPECT(take_calls == 0);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, RING_ID));
   usleep(100000);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   pthread_join(d.thread, NULL);
   EXPECT(d.call.ok);
   EXPECT(take_calls == 2);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 6));
   EXPECT(!was_retired_fatal(0));
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring held in a WAIT_VQ_SEQNO for a seqno the context path has not
 * submitted is destroyed.  The context path is the one destroying it, so
 * the seqno never comes: the drain stops there at once, and the context
 * is not fatal (before: the stop failed the wait, which made the context
 * fatal). */
static int
test_destroy_ring_held_for_a_virtqueue_seqno(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.peer, &held_at));
   usleep(50000);
   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, PEER_RING_ID));
   pthread_join(d.thread, NULL);
   fprintf(stderr, "(destroyed after %ld ms) ", d.ms);
   EXPECT(d.call.ok);
   EXPECT(d.ms < 500);
   usleep(50000);
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(rig_advance(&r, 2));
   EXPECT(rig_drained(&r));
   rig_fini(&r);
   return 0;
}

/* A ring executes a command stream from a resource: a WAIT_PEER on a ring
 * inside a back-end call that does not return, and a call behind it.  The
 * guest destroys the waiting ring; the drain runs out and the stop ends the
 * wait unmet.  The call behind the edge does not run, as in the ring's own
 * stream (before: the stream's loop went on and ran it). */
static int
test_destroy_cuts_an_executed_stream(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   const struct take_cmd hangs = take_cmd(BLOCK_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_record(&r, &r.peer, &hangs, sizeof(hangs)));
   for (int i = 0; i < 1000 && !blocked; i++)
      usleep(1000);
   EXPECT(blocked);

   uint8_t *mem2;
   const int fd2 = rig_shm(RES2_SIZE, &mem2);
   EXPECT(fd2 >= 0);
   EXPECT(npt_context_import_resource(r.ctx, RES2_ID, VIRGL_RESOURCE_FD_SHM,
                                      fd2, RES2_SIZE));
   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail);
   const struct take_cmd behind = take_cmd(DRAIN_OUTPUT_ID, DRAIN_DEVICE_ID);
   memcpy(mem2, &wait, sizeof(wait));
   memcpy(mem2 + sizeof(wait), &behind, sizeof(behind));
   struct npt_cmd_execute_command_stream exec;
   memset(&exec, 0, sizeof(exec));
   exec.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_RESOURCE,
      NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   exec.header.cmd_size = sizeof(exec);
   exec.res_id = RES2_ID;
   exec.size = sizeof(wait) + sizeof(behind);
   EXPECT(rig_record(&r, &r.ring, &exec, sizeof(exec)));
   usleep(50000);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, RING_ID));
   pthread_join(d.thread, NULL);
   fprintf(stderr, "(destroyed after %ld ms) ", d.ms);
   EXPECT(d.call.ok);
   EXPECT(take_calls == 0);
   EXPECT(!r.ctx->cs_fatal_error);

   unblock_take_ownership();
   rig_fini(&r);
   munmap(mem2, RES2_SIZE);
   return 0;
}

/* A ring submission's command is a WAIT_PEER on a ring inside a back-end
 * call that does not return; the guest destroys the ring, the drain runs
 * out and the stop ends the wait unmet.  The submission did not run as
 * written, so its fence retires FATAL (before: without, as if the edge had
 * been met). */
static int
test_destroy_cuts_a_submission_waiting_on_a_peer(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   const struct take_cmd hangs = take_cmd(BLOCK_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_record(&r, &r.peer, &hangs, sizeof(hangs)));
   for (int i = 0; i < 1000 && !blocked; i++)
      usleep(1000);
   EXPECT(blocked);

   const struct npt_cmd_wait_peer_ring wait =
      wait_peer_cmd(PEER_RING_ID, r.peer.tail);
   EXPECT(rig_submit(&r, r.ring.tail, 1, &wait, sizeof(wait)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 7));
   usleep(50000);
   EXPECT(count_retired() == 0);

   struct timed_destroy d;
   EXPECT(start_destroy(&d, &r, RING_ID));
   pthread_join(d.thread, NULL);
   fprintf(stderr, "(destroyed after %ld ms) ", d.ms);
   EXPECT(d.call.ok);
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 7));
   EXPECT(was_retired_fatal(0));

   unblock_take_ownership();
   rig_fini(&r);
   return 0;
}

/* A stand-in object whose Releases are counted. */
static int counted_releases;

static ULONG NPT_STDMETHODCALLTYPE
counted_add_ref(void *self)
{
   (void)self;
   return 2;
}

static ULONG NPT_STDMETHODCALLTYPE
counted_release(void *self)
{
   (void)self;
   counted_releases++;
   return 1;
}

static void *counted_vtbl[8];
static struct { void **vtbl; } counted_obj = { counted_vtbl };

enum { COUNTED_ID = 0x500 };

static void
register_counted(struct rig *r)
{
   counted_vtbl[0] = (void *)output_query_interface;
   counted_vtbl[1] = (void *)counted_add_ref;
   counted_vtbl[2] = (void *)counted_release;
   npt_context_register_object(r->ctx, COUNTED_ID, &counted_obj,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   /* Registering asks the object for its identity, a reference it lets go
    * of again. */
   counted_releases = 0;
}

/* An object a ring is inside a back-end call on, which the guest releases
 * from the context path meanwhile: the host's last reference goes only
 * once the call has returned (before: at once, under the call). */
static void *held_vtbl[64];
static struct { void **vtbl; } held_output = { held_vtbl };
enum { HELD_OUTPUT_ID = 0x604 };

static int
test_release_while_a_ring_calls_the_object(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   drain_objects(&r);
   npt_context_register_object(r.ctx, DRAIN_DEVICE_ID, &drain_device,
                               NPT_OBJECT_TYPE_ID3D11DEVICE);
   memcpy(held_vtbl, block_vtbl, sizeof(held_vtbl));
   held_vtbl[1] = (void *)counted_add_ref;
   held_vtbl[2] = (void *)counted_release;
   npt_context_register_object(r.ctx, HELD_OUTPUT_ID, &held_output,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   counted_releases = 0;

   const struct take_cmd call = take_cmd(HELD_OUTPUT_ID, DRAIN_DEVICE_ID);
   EXPECT(rig_record(&r, &r.ring, &call, sizeof(call)));
   for (int i = 0; i < 1000 && !blocked; i++)
      usleep(1000);
   EXPECT(blocked);

   struct npt_command_header rel;
   memset(&rel, 0, sizeof(rel));
   rel.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                         NPT_TRANSPORT_COM_RELEASE);
   rel.object_id = HELD_OUTPUT_ID;
   rel.cmd_size = sizeof(rel);
   EXPECT(npt_context_submit_cmd(r.ctx, &rel, sizeof(rel)));
   usleep(50000);
   EXPECT(counted_releases == 0);

   unblock_take_ownership();
   EXPECT(rig_drained(&r));
   for (int i = 0; i < 1000 && counted_releases < 1; i++)
      usleep(1000);
   EXPECT(counted_releases == 1);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* A ring submission whose command sets a reply stream of its own: the
 * stream would be a resource nothing pins while the job answers into it,
 * so the context is fatal and the submission's fence says FATAL (before:
 * the stream was taken). */
static int
test_submission_sets_no_reply_stream(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   struct npt_cmd_set_reply_stream set;
   memset(&set, 0, sizeof(set));
   set.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
      NPT_TRANSPORT_SUBGROUP_CORE, NPT_TRANSPORT_CORE_SET_REPLY_STREAM);
   set.header.cmd_size = sizeof(set);
   set.res_id = RES_ID;
   set.offset = STREAM_OFF;
   set.size = 64;
   EXPECT(rig_submit(&r, r.ring.tail, 1, &set, sizeof(set)));
   EXPECT(npt_context_submit_fence(r.ctx, 1, 9));
   EXPECT(wait_retired(1));
   EXPECT(was_retired(0, 1, 9));
   EXPECT(was_retired_fatal(0));
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   return 0;
}

/* An id the guest still holds, given to another object: the context is
 * fatal and the id keeps naming its own object as what it was (before:
 * its type was raised over the first object's pointer). */
static void *other_vtbl[8];
static struct { void **vtbl; } other_obj = { other_vtbl };

static int
test_id_given_to_another_object(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   register_counted(&r);
   other_vtbl[0] = (void *)output_query_interface;
   other_vtbl[1] = (void *)counted_add_ref;
   other_vtbl[2] = (void *)counted_release;
   npt_context_register_object(r.ctx, COUNTED_ID + 1, &other_obj,
                               NPT_OBJECT_TYPE_IUNKNOWN);
   counted_releases = 0;
   npt_context_register_object(r.ctx, COUNTED_ID + 1, &counted_obj,
                               NPT_OBJECT_TYPE_IDXGIOUTPUT);
   EXPECT(r.ctx->cs_fatal_error);
   /* Not an IDXGIOutput over the first object's pointer. */
   EXPECT(npt_context_lookup_object_as(r.ctx, COUNTED_ID + 1,
                                       NPT_OBJECT_TYPE_IDXGIOUTPUT) !=
          (void *)&other_obj);
   /* Its identity asked for, and its reference let go of. */
   EXPECT(counted_releases == 2);
   rig_fini(&r);
   return 0;
}

/* A release ordered after a busy peer reaching a position the guest
 * published there and then took back: the tail moves back below it while
 * the release waits, and the peer, let go, idles short of it.  The context
 * is fatal, rather than the release being held for as long as the peer
 * lives; the release runs when the context goes. */
static int
test_release_for_a_position_taken_back(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   register_counted(&r);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.peer, &held_at));
   usleep(50000);
   struct npt_command_header nop;
   memset(&nop, 0, sizeof(nop));
   nop.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                                         NPT_TRANSPORT_COM_RELEASE);
   nop.object_id = 0x7fff0000u;
   nop.cmd_size = sizeof(nop);
   rig_stage(&r, &r.peer, &nop, sizeof(nop));
   r.peer.tail = held_at;
   _Atomic uint32_t *peer_tail =
      (_Atomic uint32_t *)(void *)(r.mem + PEER_TAIL_OFF);
   atomic_store(peer_tail, held_at + 24);
   const struct release_cmd cmd =
      release_cmd(COUNTED_ID, PEER_RING_ID, held_at + 24);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   EXPECT(rig_drained(&r));
   usleep(50000);
   EXPECT(!r.ctx->cs_fatal_error);
   EXPECT(counted_releases == 0);
   atomic_store(peer_tail, held_at);
   EXPECT(rig_release_ring(&r, &r.peer));
   wait_fatal(&r);
   EXPECT(r.ctx->cs_fatal_error);
   rig_fini(&r);
   EXPECT(counted_releases == 1);
   return 0;
}

/* The context goes while a release waits for a busy peer to reach a
 * position it published: the release runs as the context goes. */
static int
test_context_destroyed_while_a_release_waits(void)
{
   struct rig r;
   EXPECT(rig_init(&r));
   register_counted(&r);
   EXPECT(rig_create_ring(&r, &r.peer, PEER_RING_ID, PEER_HEAD_OFF,
                          PEER_TAIL_OFF, PEER_STATUS_OFF, PEER_BUF_OFF));
   uint32_t held_at;
   EXPECT(rig_hold_ring(&r, &r.peer, &held_at));
   const struct release_cmd cmd =
      release_cmd(COUNTED_ID, PEER_RING_ID, held_at);
   EXPECT(rig_record(&r, &r.ring, &cmd, sizeof(cmd)));
   EXPECT(rig_drained(&r));
   EXPECT(counted_releases == 0);
   EXPECT(!r.ctx->cs_fatal_error);
   rig_fini(&r);
   EXPECT(counted_releases == 1);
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
   RUN(test_cut_reply_is_marked);
   RUN(test_cut_whole_reply_is_marked);
   RUN(test_reply_after_cut_one_is_written);
   RUN(test_destroy_with_pending);
   RUN(test_command_without_window);
   RUN(test_ring_stream_destroyed_while_job_runs);
   RUN(test_reply_window_destroyed_while_job_runs);
   RUN(test_too_many_submissions);
   RUN(test_fence_covers_submissions_ahead);
   RUN(test_malformed_submissions);
   RUN(test_submission_to_fatal_context);
   RUN(test_event_fence_on_fatal_context);
   RUN(test_command_in_resource);
   RUN(test_submission_to_destroyed_ring);
   RUN(test_gate_wait_unknown_fence);
   RUN(test_gate_wait_failed_fence);
   RUN(test_command_stream_resource_destroyed_while_it_runs);
   RUN(test_required_iunknown_argument_waits_for_create);
   RUN(test_update_of_unknown_resource_waits_once);
   RUN(test_deeply_nested_state_subobject);
   RUN(test_submission_never_reached);
   RUN(test_fence11_signal);
   RUN(test_fence11_signal_not_supported);
   RUN(test_fence11_back_end_refuses);
   RUN(test_fence11_signal_from_ring);
   RUN(test_fence11_question_from_ring);
   RUN(test_fence11_signal_not_a_fence);
   RUN(test_fence11_raised_at_teardown);
   RUN(test_fence11_ring_fatal);
   RUN(test_fence11_released);
   RUN(test_fence11_many_fences);
   RUN(test_fence11_wait_by_identity);
   RUN(test_fence11_ask_before_create);
   RUN(test_fence11_raise_in_ring_submit);
   RUN(test_fence11_let_go);
   RUN(test_fence11_short_raise_is_asked_again);
   RUN(test_fence11_released_with_a_short_raise);
   RUN(test_ring_memory_freed_before_the_ring);
   RUN(test_context_destroyed_while_a_ring_waits);
   RUN(test_context_destroyed_while_a_ring_waits_for_a_ring_never_created);
   RUN(test_ring_destroyed_while_it_waits_for_a_ring_never_created);
   RUN(test_context_release_naming_a_ring_never_created);
   RUN(test_context_destroyed_while_a_ring_release_waits_for_a_ring_never_created);
   RUN(test_ring_waiting_for_a_ring_never_created_gives_up);
   RUN(test_ring_release_naming_rings_never_created_gives_up);
   RUN(test_ring_waits_for_a_ring_created_late);
   RUN(test_ring_id_made_and_destroyed_again);
   RUN(test_destroyed_ring_ids_are_bounded);
   RUN(test_live_rings_are_bounded);
   RUN(test_destroyed_ring_leaves_room);
   RUN(test_duplicate_live_ring_id);
   RUN(test_virtqueue_seqno_never_submitted);
   RUN(test_virtqueue_seqno_submitted_late);
   RUN(test_wait_for_a_ring_never_written);
   RUN(test_wait_past_the_tail);
   RUN(test_release_past_the_tail);
   RUN(test_context_wait_past_the_tail_of_a_busy_ring);
   RUN(test_wait_cycle);
   RUN(test_wait_chain_is_not_a_cycle);
   RUN(test_wait_for_a_position_taken_back);
   RUN(test_virtqueue_wait_naming_another_ring);
   RUN(test_destroy_runs_what_was_published);
   RUN(test_destroy_drain_is_bounded);
   RUN(test_destroy_while_a_submission_runs);
   RUN(test_destroy_runs_a_submission_at_the_tail);
   RUN(test_destroy_ring_held_for_a_virtqueue_seqno);
   RUN(test_destroy_cuts_an_executed_stream);
   RUN(test_destroy_cuts_a_submission_waiting_on_a_peer);
   RUN(test_release_while_a_ring_calls_the_object);
   RUN(test_submission_sets_no_reply_stream);
   RUN(test_id_given_to_another_object);
   RUN(test_release_for_a_position_taken_back);
   RUN(test_context_destroyed_while_a_release_waits);
   fprintf(stderr, "%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}
