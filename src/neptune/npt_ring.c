/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_ring.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/resource.h>

#if defined(__APPLE__)
#include <pthread.h>
#include <sys/qos.h>
#endif
#endif

#include "npt_context.h"
#include "npt_cs.h"
#include "npt_feedback.h"  /* NPT_FEEDBACK_POLL_INTERVAL_NS */
#include "npt_library.h"   /* struct npt_d3d_library (workaround_flags) */
#include "npt_profile.h"
#include "npt_dispatch.h"
#include "neptune-protocol/npt_protocol_host_dispatch.h"

/* Idle park bounds (npt_ring.h park_ns).  The guest rings a doorbell for
 * every submit that follows the ring's previous one by at least the idle
 * timeout, so a parked ring is always woken for new work; the bound is a
 * safety net, not the wake-up path, and backs off while the ring is idle. */
#define NPT_RING_PARK_MIN_NS (1000ull * 1000)
#define NPT_RING_PARK_MAX_NS (100ull * 1000 * 1000)

/* How long a ring with nothing to decode keeps a ring submission for a
 * position past its tail.  A guest publishes its stream before it submits
 * for it, so the tail is short only for a moment, if at all; one still
 * short after this names a position the ring will never reach, and the
 * submission would hold its timeline, and every fence behind it, until
 * the ring goes.  Well inside the guest's GPU timeout, as an object
 * lookup waiting for its Create is. */
#define NPT_RING_JOB_UNREACHED_NS (1000ull * 1000 * 1000)

/* How long a ring waits (WAIT_VQ_SEQNO) for the context path to decode
 * the SUBMIT_VQ_SEQNO it pairs with.  The guest submits that
 * synchronously -- it returns once the render server has the command --
 * before it writes the wait, so the wait covers only the host's lag in
 * decoding it; one still short after this names a seqno the guest never
 * submitted, and the ring would hold its timeline, and every fence
 * behind it, until it goes.  Well inside the guest's GPU timeout, as a
 * ring submission past the tail is. */
#define NPT_RING_VIRTQUEUE_WAIT_NS (1000ull * 1000 * 1000)

/* How long DESTROY_RING decodes what the guest published before it.  The
 * guest does not wait for that itself: a ring parked on a wait nothing
 * will end -- a queue waiting on a fence of a device that is gone, a
 * back-end call that does not return -- would hold its teardown.  So the
 * drain is bounded as the ring's own waits are; what is left after it
 * goes with the context, as it does when the context goes. */
#define NPT_RING_DRAIN_NS (1000ull * 1000 * 1000)

/* The most rings a context has at a time.  A guest makes one ring per
 * device, and a device per context; each ring costs a host thread and a
 * command buffer of up to NPT_RING_BUFFER_MAX_SIZE, and the timelines are
 * sized for this many rings full of submissions (NPT_TIMELINE_MAX_ENTRIES). */
#define NPT_RING_LIVE_MAX 16u

static _Thread_local struct npt_ring *npt_ring_thread_current;

static bool
npt_ring_idle_watches(struct npt_ring *ring);

static void
npt_ring_update_peer_wake_at(struct npt_ring *ring);

struct npt_ring *
npt_ring_current(void)
{
   return npt_ring_thread_current;
}

static inline void *
get_resource_pointer(const struct npt_resource *res, size_t offset)
{
   assert(offset < res->size);
   return res->u.data + offset;
}

static void
npt_ring_init_extra(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_extra *extra = &ring->extra;

   extra->offset = layout->extra.begin;
   extra->region = npt_region_make_relative(&layout->extra);
}

static void
npt_ring_init_buffer(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_buffer *buf = &ring->buffer;

   buf->size = npt_region_size(&layout->buffer);
   assert(util_is_power_of_two_nonzero(buf->size));
   buf->mask = buf->size - 1;
   buf->cur = 0;
   buf->data = get_resource_pointer(layout->resource, layout->buffer.begin);
}

static bool
npt_ring_init_control(struct npt_ring *ring, const struct npt_ring_layout *layout)
{
   struct npt_ring_control *ctrl = &ring->control;

   ctrl->head = get_resource_pointer(layout->resource, layout->head.begin);
   ctrl->tail = get_resource_pointer(layout->resource, layout->tail.begin);
   ctrl->status = get_resource_pointer(layout->resource, layout->status.begin);

   /* head and status are host-owned: reject pre-populated values. */
   if (*ctrl->head || *ctrl->status) {
      npt_log("ring: res %u head@%u=0x%08x status@%u=0x%08x tail@%u=0x%08x "
              "not zero at create (stale ring memory or aliased blob)",
              layout->resource->res_id, (unsigned)layout->head.begin,
              *ctrl->head, (unsigned)layout->status.begin, *ctrl->status,
              (unsigned)layout->tail.begin, *ctrl->tail);
      return false;
   }

   return true;
}

static void
npt_ring_store_head(struct npt_ring *ring, uint32_t ring_head)
{
   atomic_store_explicit(ring->control.head, ring_head, memory_order_release);
}

static void
npt_ring_unset_status_bits(struct npt_ring *ring, uint32_t mask)
{
   atomic_fetch_and_explicit(ring->control.status, ~mask, memory_order_seq_cst);
}

static void
npt_ring_read_buffer(struct npt_ring *ring, void *data, uint32_t size)
{
   struct npt_ring_buffer *buf = &ring->buffer;

   const size_t offset = buf->cur & buf->mask;
   assert(size <= buf->size);
   if (offset + size <= buf->size) {
      memcpy(data, buf->data + offset, size);
   } else {
      const size_t s = buf->size - offset;
      memcpy(data, buf->data + offset, s);
      memcpy((uint8_t *)data + s, buf->data, size - s);
   }

   buf->cur += size;
}

/* dispatch.data stays pointing at the context so override functions
 * recover it the same way from either dispatch path. */
static void
npt_ring_init_dispatch(struct npt_ring *ring, struct npt_context *ctx)
{
   ring->context = ctx;
   ring->dispatch = ctx->dispatch;
   ring->dispatch.encoder = &ring->encoder;
   ring->dispatch.decoder = &ring->decoder;
   ring->job_dispatch = ring->dispatch;
   ring->job_dispatch.encoder = &ring->job_encoder;
}

struct npt_ring *
npt_ring_create(const struct npt_ring_layout *layout,
                struct npt_context *ctx,
                uint64_t idle_timeout)
{
   struct npt_ring *ring = calloc(1, sizeof(*ring));
   if (!ring)
      return NULL;

   ring->resource = layout->resource;

   if (!npt_ring_init_control(ring, layout))
      goto err_init_control;

   npt_ring_init_buffer(ring, layout);
   npt_ring_init_extra(ring, layout);

   ring->cmd = malloc(ring->buffer.size);
   if (!ring->cmd)
      goto err_cmd_malloc;

   if (npt_cs_decoder_init(&ring->decoder, &ctx->cs_fatal_error))
      goto err_cs_decoder_init;

   if (npt_cs_encoder_init(&ring->encoder, &ctx->cs_fatal_error))
      goto err_cs_encoder_init;

   if (npt_cs_encoder_init(&ring->job_encoder, &ctx->cs_fatal_error))
      goto err_job_encoder_init;

   npt_ring_init_dispatch(ring, ctx);

   ring->idle_timeout = idle_timeout;
   ring->park_ns = NPT_RING_PARK_MIN_NS;

   if (mtx_init(&ring->mutex, mtx_plain) != thrd_success)
      goto err_mtx_init;

   if (cnd_init(&ring->cond) != thrd_success)
      goto err_cond_init;

   if (mtx_init(&ring->watch_mutex, mtx_plain) != thrd_success)
      goto err_watch_mtx_init;

   ring->virtqueue_seqno = 0;
   atomic_store_explicit(&ring->peer_waiters, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->peer_wake_at, 0, memory_order_relaxed);
   atomic_store_explicit(&ring->peer_pins, 0, memory_order_relaxed);
   /* npt_ring_destroy unlinks it: a ring never published is its own. */
   list_inithead(&ring->head);
   list_inithead(&ring->peer_waits);
   list_inithead(&ring->watch);
   list_inithead(&ring->jobs);
   atomic_store_explicit(&ring->watch_pending, false, memory_order_relaxed);

   /* Safe to call unconditionally; no-op when profiling is disabled. */
   npt_profile_register_ring(ring);

   return ring;

err_watch_mtx_init:
   cnd_destroy(&ring->cond);
err_cond_init:
   mtx_destroy(&ring->mutex);
err_mtx_init:
   npt_cs_encoder_fini(&ring->job_encoder);
err_job_encoder_init:
   npt_cs_encoder_fini(&ring->encoder);
err_cs_encoder_init:
   npt_cs_decoder_fini(&ring->decoder);
err_cs_decoder_init:
   free(ring->cmd);
err_cmd_malloc:
err_init_control:
   free(ring);
   return NULL;
}

void
npt_ring_destroy(struct npt_ring *ring)
{
   list_del(&ring->head);

   assert(!ring->started);
   npt_profile_unregister_ring(ring);
   npt_cs_decoder_fini(&ring->decoder);
   npt_cs_encoder_fini(&ring->job_encoder);
   npt_cs_encoder_fini(&ring->encoder);
   mtx_destroy(&ring->watch_mutex);
   mtx_destroy(&ring->mutex);
   cnd_destroy(&ring->cond);
   free(ring->cmd);
   free(ring);
}

void
npt_ring_store_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno)
{
   /* Monotonic.  Broadcast, not signal: the idle wait and every
    * wait_virtqueue_seqno waiter share this mutex/cond and test
    * different predicates, so a single wake could land on a waiter that
    * just sleeps again and swallow it. */
   mtx_lock(&ring->mutex);
   if (seqno > ring->virtqueue_seqno)
      ring->virtqueue_seqno = seqno;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

static uint64_t
npt_ring_now(void)
{
   const uint64_t ns_per_sec = 1000000000llu;
   struct timespec now;
   if (clock_gettime(CLOCK_MONOTONIC, &now))
      return 0;
   return ns_per_sec * now.tv_sec + now.tv_nsec;
}

/* Feedback entries owe the idle-gap poll an advance.  A fence entry
 * clears itself once GetCompletedValue catches up to the signalled
 * target, so a nonzero count means a poll really is outstanding rather
 * than merely "a fence is registered". */
static bool
npt_ring_feedback_pending(const struct npt_context *ctx)
{
   return atomic_load_explicit((_Atomic uint32_t *)&ctx->feedback.pending_count,
                               memory_order_relaxed) != 0;
}

static void
npt_ring_cond_wait_ns(struct npt_ring *ring, uint64_t ns)
{
   npt_cnd_wait_rel_ns(&ring->cond, &ring->mutex, ns);
}

bool
npt_ring_wait_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno)
{
   const uint64_t t0 = npt_ring_now();
   bool late = false;
   mtx_lock(&ring->mutex);
   while (!ring->context->cs_fatal_error && ring->virtqueue_seqno < seqno) {
      /* Stopped, or the context path, which submits the seqno, is in the
       * DESTROY_RING draining this ring: it never comes now. */
      if (!ring->started ||
          atomic_load_explicit(&ring->draining, memory_order_relaxed)) {
         ring->cut = true;
         break;
      }
      if (npt_ring_now() - t0 >= NPT_RING_VIRTQUEUE_WAIT_NS) {
         late = true;
         break;
      }
      npt_ring_cond_wait_ns(ring, 10ull * 1000 * 1000);
   }
   mtx_unlock(&ring->mutex);

   if (late)
      npt_log("ring %" PRIu64 ": virtqueue seqno %" PRIu64 " still not "
              "submitted after %" PRIu64 " ms", ring->id, seqno,
              (npt_ring_now() - t0) / 1000000);
   return !late;
}

/* Relax passes below this many yield; from it on they sleep. */
#define NPT_RING_RELAX_SLEEP_ITER 16u

static void
npt_ring_relax(uint32_t *iter)
{
   const uint32_t base_sleep_us = 10;

   (*iter)++;
   if (*iter < NPT_RING_RELAX_SLEEP_ITER) {
      thrd_yield();
      return;
   }

   const uint32_t shift =
      util_last_bit(*iter) - util_last_bit(NPT_RING_RELAX_SLEEP_ITER);
   const uint32_t us = base_sleep_us << shift;
   const struct timespec ts = {
      .tv_sec = us / 1000000,
      .tv_nsec = (us % 1000000) * 1000,
   };
#ifdef __APPLE__
   nanosleep(&ts, NULL);
#else
   clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
#endif
}

/* Give a job up: its fence goes when its turn comes, its resources are
 * let go.  The guest takes a done fence for a done submission -- the
 * command run, its window answered, the position reached -- unless the
 * ring says FATAL then.  So a job which was not (or the context is fatal,
 * and its command may have stopped short) marks the ring FATAL first. */
static void
npt_ring_job_finish(struct npt_ring *ring, struct npt_ring_job *job,
                    bool done)
{
   struct npt_context *ctx = ring->context;
   if (!done || npt_cs_decoder_get_fatal(&ring->decoder))
      npt_ring_set_status_bits(ring, NPT_RING_STATUS_FATAL_BIT);
   npt_context_timeline_done(ctx, job->ring_idx, job->entry);
   if (job->cmd_res)
      npt_context_unpin_resource(ctx, job->cmd_res);
   if (job->reply_res)
      npt_context_unpin_resource(ctx, job->reply_res);
   free(job->cmd_copy);
   free(job);
}

/* Run a job's command on this (the ring's) thread.  The ring's decoder
 * may be in the middle of the ring's stream, at a command boundary: its
 * position is saved and restored, as for a command stream executed from a
 * resource, which is why a job's command cannot itself execute one.  It
 * answers into its own window through the job encoder, so the ring's reply
 * stream is neither used nor touched; with no window, a reply is fatal.
 * False when a stop or a drain left the command unrun or cut short (a
 * failed command makes the decoder fatal, which npt_ring_job_finish sees);
 * a command that was running when the ring was stopped ran to its end. */
static bool
npt_ring_job_run(struct npt_ring *ring, struct npt_ring_job *job)
{
   struct npt_cs_decoder *dec = &ring->decoder;
   struct npt_cs_encoder *enc = &ring->job_encoder;

   if (!job->cmd_size || npt_cs_decoder_get_fatal(dec))
      return true;
   if (npt_cs_decoder_has_saved_state(dec)) {
      npt_log("ring %" PRIu64 ": a ring submission inside an executed "
              "command stream", ring->id);
      npt_cs_decoder_set_fatal(dec);
      return true;
   }

   /* The window is pinned until the job is finished. */
   npt_cs_encoder_set_stream(enc, job->reply_res, job->reply_offset,
                             job->reply_size);

   bool whole = true;
   npt_cs_decoder_save_state(dec);
   npt_cs_decoder_set_buffer_stream(dec, job->cmd, job->cmd_size);
   while (npt_cs_decoder_has_command(dec)) {
      if (ring->cut || !ring->started) {
         whole = false;
         break;
      }
      if (!npt_context_dispatch_one_command(ring->context, &ring->job_dispatch,
                                            dec, enc))
         break;
   }
   npt_cs_decoder_restore_state(dec);

   npt_cs_encoder_set_stream(enc, NULL, 0, 0);
   return whole && !ring->cut;
}

/* Publish whether there is a job and the lowest position at which one
 * can run: a job waits behind an earlier one of its timeline, so only each
 * timeline's first counts.  Caller holds ring->mutex. */
static void
npt_ring_update_job_due_locked(struct npt_ring *ring)
{
   bool blocked[NPT_EVENT_RING_BASE] = { false };
   bool any = false;
   uint32_t due_at = 0;
   list_for_each_entry(struct npt_ring_job, job, &ring->jobs, head) {
      if (blocked[job->ring_idx])
         continue;
      blocked[job->ring_idx] = true;
      if (!any || !npt_seqno_ge(job->seqno, due_at))
         due_at = job->seqno;
      any = true;
   }
   atomic_store_explicit(&ring->job_due_at, due_at, memory_order_relaxed);
   atomic_store_explicit(&ring->job_pending, any, memory_order_release);
}

/* Whether a job can run at `ring_head`.  Exact under ring->mutex; without
 * it a job published a moment ago may be seen one command late, which the
 * decode loop and the idle wait (which asks under the mutex) absorb. */
static inline bool
npt_ring_job_due(struct npt_ring *ring, uint32_t ring_head)
{
   return unlikely(atomic_load_explicit(&ring->job_pending,
                                        memory_order_acquire)) &&
          npt_seqno_ge(ring_head, atomic_load_explicit(&ring->job_due_at,
                                                       memory_order_relaxed));
}

/* On the ring's thread: run every job the head has reached.  A job waits
 * behind an earlier one of its timeline, so that a timeline's jobs are
 * done in the order they came. */
static void
npt_ring_run_jobs(struct npt_ring *ring, uint32_t ring_head)
{
   while (true) {
      struct npt_ring_job *due = NULL;
      bool blocked[NPT_EVENT_RING_BASE] = { false };

      mtx_lock(&ring->mutex);
      list_for_each_entry(struct npt_ring_job, job, &ring->jobs, head) {
         if (blocked[job->ring_idx])
            continue;
         if (npt_seqno_ge(ring_head, job->seqno)) {
            due = job;
            break;
         }
         blocked[job->ring_idx] = true;
      }
      if (due) {
         list_del(&due->head);
         ring->job_count--;
      }
      npt_ring_update_job_due_locked(ring);
      mtx_unlock(&ring->mutex);

      if (!due)
         return;
      const bool done = npt_ring_job_run(ring, due);
      npt_ring_job_finish(ring, due, done);
      if (!done)
         return;
   }
}

/* The ring is going: nothing more is run.  Every job is given up, in
 * order, so that the guest's waits for their fences end.  Only one with
 * no command, whose position the ring reached, is done: for any other the
 * ring says FATAL, though a DESTROY_RING leaves the context as it was. */
static void
npt_ring_drain_jobs(struct npt_ring *ring)
{
   const uint32_t head = npt_ring_load_head(ring);
   while (true) {
      mtx_lock(&ring->mutex);
      struct npt_ring_job *job =
         list_is_empty(&ring->jobs)
            ? NULL : list_first_entry(&ring->jobs, struct npt_ring_job, head);
      if (job) {
         list_del(&job->head);
         ring->job_count--;
      }
      npt_ring_update_job_due_locked(ring);
      mtx_unlock(&ring->mutex);
      if (!job)
         return;
      npt_ring_job_finish(ring, job,
                          !job->cmd_size && npt_seqno_ge(head, job->seqno));
   }
}

bool
npt_ring_submit_job(struct npt_ring *ring, struct npt_ring_job *job)
{
   mtx_lock(&ring->mutex);
   const bool take = ring->started && !ring->jobs_closed &&
                     ring->job_count < NPT_RING_MAX_JOBS;
   if (take) {
      list_addtail(&job->head, &ring->jobs);
      ring->job_count++;
      npt_ring_update_job_due_locked(ring);
      /* As a notify: the thread is woken, or sees the job where it
       * decides to wait. */
      ring->pending_notify = true;
      cnd_broadcast(&ring->cond);
   }
   mtx_unlock(&ring->mutex);
   if (!take)
      npt_ring_job_finish(ring, job, false);
   return take;
}

static bool
npt_ring_submit_cmd(struct npt_ring *ring,
                    const uint8_t *buffer,
                    size_t size,
                    uint32_t ring_head)
{
   struct npt_cs_decoder *dec = &ring->decoder;
   if (npt_cs_decoder_get_fatal(dec)) {
      npt_log("ring_submit_cmd: early bail due to fatal decoder state");
      return false;
   }

   npt_cs_decoder_set_buffer_stream(dec, buffer, size);
   /* One batch for the release barrier (npt_context_decoder_enter). */
   npt_context_decoder_enter(dec);
   const bool prof_enabled = npt_profile_enabled();
   npt_profile_record_read(&ring->profile, (uint32_t)size);

   while (npt_cs_decoder_has_command(dec)) {
      /* Peek for per-method attribution; the dispatcher peeks again. */
      uint32_t cmd_type = 0;
      uint64_t t0 = 0;
      if (prof_enabled) {
         struct npt_command_header peek;
         npt_cs_decoder_peek(dec, sizeof(peek), &peek, sizeof(peek));
         cmd_type = peek.cmd_type;
         t0 = npt_profile_now_ns();
      }

      if (!npt_context_dispatch_one_command(ring->context, &ring->dispatch,
                                            dec, &ring->encoder)) {
         npt_log("ring_submit_cmd: dispatch failed");
         npt_context_decoder_leave(ring->context, dec);
         npt_cs_decoder_reset(dec);
         return false;
      }

      if (prof_enabled) {
         const uint64_t dispatch_ns = npt_profile_now_ns() - t0;
         npt_profile_record_dispatch(&ring->profile, cmd_type, dispatch_ns);
         npt_profile_maybe_dump(&ring->profile);
      }

      /* Publish head mid-stream so the producer can refill space. */
      const uint32_t cur_ring_head = ring_head + (dec->cur - buffer);
      npt_ring_store_head(ring, cur_ring_head);

      /* Dekker pairing with npt_ring_wait_peer_seqno: it registers as
       * a waiter, fences, then reads the head; this side publishes the
       * head, fences, then reads the waiter count.  One of the two
       * always sees the other, so a waiter never sleeps on a head that
       * was published without a broadcast. */
      atomic_thread_fence(memory_order_seq_cst);
      if (unlikely(atomic_load_explicit(&ring->peer_waiters,
                                        memory_order_acquire)) &&
          npt_seqno_ge(cur_ring_head,
                       atomic_load_explicit(&ring->peer_wake_at,
                                            memory_order_relaxed)))
         npt_ring_wake(ring);

      if (unlikely(atomic_load_explicit(&ring->watch_pending,
                                        memory_order_relaxed)))
         npt_ring_settle_watches(ring, cur_ring_head);

      /* A ring submission whose position this is runs here, between the
       * command before it and the one after. */
      if (npt_ring_job_due(ring, cur_ring_head))
         npt_ring_run_jobs(ring, cur_ring_head);

      npt_context_on_ring_seqno_update(ring->context, ring->id, cur_ring_head);

      /* A sustained batch keeps the ring busy for seconds at a time, so
       * publishing feedback only once the ring drains would freeze the
       * guest-visible fence values and stall every guest wait keyed on them.
       * This runs on the dispatch thread, keeping the host D3D11 context
       * single-threaded; the poll rate-limits itself and early-outs when
       * nothing is pending. */
      npt_feedback_poll(ring->context, &ring->feedback_poll_skip);

      /* Stopped, or a drain cut short: nothing after this command runs,
       * not even the rest of what was read -- a wait the stop ended was
       * not met. */
      if (unlikely(ring->cut || !ring->started))
         break;
   }
   npt_context_decoder_leave(ring->context, dec);

   npt_cs_decoder_reset(dec);
   return true;
}

static int
npt_ring_thread(void *arg)
{
   struct npt_ring *ring = arg;
   struct npt_context *ctx = ring->context;
   char thread_name[16];

   snprintf(thread_name, ARRAY_SIZE(thread_name), "npt-ring-%d", ctx->ctx_id);
   u_thread_setname(thread_name);
   npt_ring_thread_current = ring;

#if defined(__APPLE__)
   /* Darwin has no per-thread nice: setpriority(PRIO_PROCESS, 0, ...)
    * is process-wide here (the "0 means calling thread" behaviour the
    * guest value is meant for is a Linux extension), so honouring the
    * guest's nice would renice the WHOLE render server -- every ring of
    * every context in it -- on behalf of one guest thread.  Set the QoS
    * class instead: it is per-thread and it, not nice, is what decides
    * scheduling band and core placement on macOS.
    *
    * Every ring of a multi-ring guest runs UTILITY, which on Apple silicon
    * confines the thread to the efficiency cores: those threads mostly
    * poll (npt_ring_relax between bursts, the bounded park when idle),
    * there is one per recording thread, and on the performance cores they
    * take time from the vCPU threads that is worth more than their decode
    * speed.  A single-ring guest keeps its one ring USER_INTERACTIVE: that
    * decoder is on the frame's critical path and loses frame time on an
    * efficiency core.  The first ring therefore starts USER_INTERACTIVE
    * and moves itself once the context turns multi-ring (see the loop). */
   ring->qos_utility =
      atomic_load_explicit(&ctx->multi_ring, memory_order_acquire);
   {
      const int qos_rc = pthread_set_qos_class_self_np(
         ring->qos_utility ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE, 0);
      static _Atomic bool qos_logged;
      if (!atomic_exchange(&qos_logged, true)) {
         qos_class_t got = QOS_CLASS_UNSPECIFIED;
         pthread_get_qos_class_np(pthread_self(), &got, NULL);
         npt_log("ring thread QoS: set rc=%d, effective class=0x%x "
                 "(USER_INTERACTIVE=0x%x UTILITY=0x%x)", qos_rc, (unsigned)got,
                 (unsigned)QOS_CLASS_USER_INTERACTIVE, (unsigned)QOS_CLASS_UTILITY);
      }
   }
#elif !defined(_WIN32)
   if (ring->prio_valid) {
      errno = 0;
      if (setpriority(PRIO_PROCESS, 0, ring->prio) == -1 && errno) {
#ifdef DEBUG
         /* Non-fatal; needs CAP_SYS_NICE for a negative nice value. */
         npt_log("ring thread setpriority(%d) failed: %d",
                 ring->prio, errno);
#endif
      }
   }
#endif

   /* The idle timeout is measured from the first sleeping relax pass
    * after the last submit, not from the submit itself, so the clock is
    * read only on passes that sleep anyway.  The yield passes before the
    * first sleep add microseconds to a millisecond timeout. */
   uint64_t idle_since = 0;
   bool idle_timed = false;
   uint64_t unreached_since = 0;
   uint32_t relax_iter = 0;
   int ret = 0;
   /* Before its first command: a release waits out the commands of every
    * decoder registered (npt_context_retire_object). */
   const bool registered = npt_context_decoder_register(ctx, &ring->decoder);
   if (!registered) {
      npt_log("ring %" PRIu64 ": more decoders than a context keeps",
              ring->id);
      ret = -EINVAL;
   }
   while (registered && ring->started) {
#if defined(__APPLE__)
      if (unlikely(!ring->qos_utility) &&
          atomic_load_explicit(&ctx->multi_ring, memory_order_acquire)) {
         pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
         ring->qos_utility = true;
      }
#endif
      /* An empty ring past the idle timeout waits; feedback decides only
       * whether the wait is bounded by the poll cadence. */
      bool notified = false;
      bool parked_empty = false;
      if (idle_timed && npt_ring_now() >= idle_since + ring->idle_timeout) {
         const uint64_t idle_t0 =
            npt_profile_enabled() ? npt_profile_now_ns() : 0;

         /* Clearing the flags, reading the tail and entering the wait
          * all happen under ring->mutex -- the lock the notify helpers
          * set those flags under.  That is what makes a notify arriving
          * mid-decision unmissable: it either lands before the clear and
          * is seen here, or it blocks on the mutex until this thread is
          * inside the wait, where the broadcast reaches it. */
         mtx_lock(&ring->mutex);
         ring->pending_notify = false;
         /* A poll is owed if an entry is on the pending list or one was
          * armed off this thread since the last look. */
         const bool poll_owed =
            ring->feedback_notify || npt_ring_feedback_pending(ctx);
         ring->feedback_notify = false;

         /* Work published before the tail read below is seen by it.
          * Work published after it follows the guest's previous submit
          * by at least idle_timeout -- this thread only gets here after
          * idle_timeout without work -- so the guest rings a doorbell
          * for it, and the doorbell takes ring->mutex, so it cannot land
          * between this decision and the wait.  IDLE is informational:
          * the guest no longer decides its doorbell from it. */
         npt_ring_set_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);
         /* A ring submission moves no tail: it is looked for here, under
          * the mutex it is added under. */
         const bool wait = ring->buffer.cur == npt_ring_load_tail(ring) &&
                           !npt_ring_job_due(ring, ring->buffer.cur);
         if (wait && ring->started) {
            if (poll_owed) {
               /* Sleep straight to the next poll deadline instead of
                * spending the yield/10us relax ramp to get there. */
               npt_ring_cond_wait_ns(ring, NPT_FEEDBACK_POLL_INTERVAL_NS);
            } else {
               /* The wait ends on the doorbell the guest rings for work
                * arriving after an idle gap; its bound backs off while the
                * ring stays empty (NPT_RING_PARK_MIN_NS..MAX_NS). */
               npt_ring_cond_wait_ns(ring, ring->park_ns);
               if (!ring->pending_notify &&
                   ring->buffer.cur == npt_ring_load_tail(ring) &&
                   !npt_ring_job_due(ring, ring->buffer.cur)) {
                  parked_empty = true;
                  ring->park_ns = MIN2(ring->park_ns * 2, NPT_RING_PARK_MAX_NS);
               } else {
                  ring->park_ns = NPT_RING_PARK_MIN_NS;
               }
            }
         }
         npt_ring_unset_status_bits(ring, NPT_RING_STATUS_IDLE_BIT);
         /* Only a guest doorbell puts the thread back on the hot path.
          * A poll-cadence timeout or a feedback wake must not, or the
          * thread drops out of the idle regime into the relax spin the
          * wait exists to avoid -- so read the doorbell flag rather than
          * the wait's return code, which cannot tell them apart. */
         notified = ring->pending_notify;
         mtx_unlock(&ring->mutex);

         if (wait && npt_profile_enabled())
            npt_profile_record_idle_wait(&ring->profile,
                                         npt_profile_now_ns() - idle_t0);

         if (!ring->started)
            break;
      }

      if (notified) {
         relax_iter = 0;
         idle_timed = false;
      }

      const uint32_t cmd_size = npt_ring_load_tail(ring) - ring->buffer.cur;
      if (cmd_size) {
         if (cmd_size > ring->buffer.size) {
            npt_log("%s: cmd_size(%u) > ring->buffer.size(%u)", __func__, cmd_size,
                    ring->buffer.size);
            ret = -EINVAL;
            break;
         }

         const uint32_t ring_head = ring->buffer.cur;
         npt_ring_read_buffer(ring, ring->cmd, cmd_size);

         if (!npt_ring_submit_cmd(ring, ring->cmd, cmd_size, ring_head)) {
            ret = -EINVAL;
            break;
         }
         if (ring->cut)
            break;

         relax_iter = 0;
         idle_timed = false;
         unreached_since = 0;
      } else {
         /* The context went fatal elsewhere -- another ring, the context
          * path, a submission's command -- and this ring runs nothing more:
          * it stops and says so, as one whose own stream failed does. */
         if (unlikely(npt_cs_decoder_get_fatal(&ring->decoder))) {
            ret = -EINVAL;
            break;
         }

         /* Nothing to decode: a ring submission for where the ring already
          * is runs now. */
         if (npt_ring_job_due(ring, ring->buffer.cur)) {
            npt_ring_run_jobs(ring, ring->buffer.cur);
            if (ring->cut)
               break;
         }

         /* What is left is for a position past the tail. */
         if (unlikely(atomic_load_explicit(&ring->job_pending,
                                           memory_order_acquire) &&
                      !npt_ring_job_due(ring, ring->buffer.cur))) {
            const uint64_t now = npt_ring_now();
            if (!unreached_since) {
               unreached_since = now;
            } else if (now - unreached_since >= NPT_RING_JOB_UNREACHED_NS) {
               npt_log("%s: ring %" PRIu64 ": a ring submission for %u, "
                       "past the tail %u, was never reached", __func__,
                       ring->id,
                       atomic_load_explicit(&ring->job_due_at,
                                            memory_order_relaxed),
                       ring->buffer.cur);
               ret = -EINVAL;
               break;
            }
         } else {
            unreached_since = 0;
         }

         if (!idle_timed && relax_iter + 1 >= NPT_RING_RELAX_SLEEP_ITER) {
            idle_since = npt_ring_now();
            idle_timed = true;
         }

         /* Buffer empty.  Catch a driver bug where the guest waits
          * on a seqno this ring can't reach. */
         uint32_t wait_ring_seqno = 0;
         if (npt_context_get_wait_ring_seqno(ctx, ring->id,
                                             &wait_ring_seqno)) {
            const uint32_t ring_tail = npt_ring_load_tail(ring);
            if (unlikely(!npt_seqno_ge(ring_tail, wait_ring_seqno))) {
               npt_log("%s: ring seqno(%u) unable to reach wait seqno(%u)",
                       __func__, ring_tail, wait_ring_seqno);
               ret = -EINVAL;
               break;
            }
         }

         /* A release watching this ring waits for a position the guest
          * had published here when it sent it.  One past the tail now
          * names bytes the guest took back, which the ring never reaches:
          * the release would be held for as long as the ring lives. */
         if (unlikely(atomic_load_explicit(&ring->watch_pending,
                                           memory_order_relaxed)) &&
             !npt_ring_idle_watches(ring)) {
            ret = -EINVAL;
            break;
         }

         /* Drain pending feedback while idle.  The host D3D11
          * context is single-threaded — interleaving feedback polls
          * with batched draws would break the host driver, so the
          * poll has to land in the idle gap.  Idle polls use the
          * short interval: nothing is being decoded, so the only
          * cost is the poll itself, and this is what bounds guest
          * GetCompletedValue latency on a quiet ring. */
         npt_feedback_poll_interval(ctx, NPT_FEEDBACK_POLL_IDLE_INTERVAL_NS);

         /* Cap relax_iter while feedback is pending: GPU execution
          * of a queued Signal lags by ms, so longer sleeps would
          * miss the value advancing.  The cap keeps the next sleep at
          * the shortest, ~10 us. */
         if (npt_ring_feedback_pending(ctx) &&
             relax_iter > NPT_RING_RELAX_SLEEP_ITER)
            relax_iter = NPT_RING_RELAX_SLEEP_ITER;

         /* Straight back into the park after an empty one: the relax
          * nanosleep cannot be cut short by a doorbell. */
         if (parked_empty)
            continue;

         const uint64_t relax_t0 =
            npt_profile_enabled() ? npt_profile_now_ns() : 0;
         npt_ring_relax(&relax_iter);
         if (npt_profile_enabled())
            npt_profile_record_relax(&ring->profile,
                                     npt_profile_now_ns() - relax_t0);
      }
   }

   if (ret < 0) {
      npt_ring_set_status_bits(ring, NPT_RING_STATUS_FATAL_BIT);
      npt_context_on_ring_fatal(ring->context);
   }

   /* No more is run on this ring.  Closed first, under the mutex a
    * submission is added under, so that none is added behind the drain;
    * broadcast for a DESTROY_RING waiting for the head (npt_ring_drain). */
   mtx_lock(&ring->mutex);
   ring->jobs_closed = true;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
   npt_ring_drain_jobs(ring);

   if (registered)
      npt_context_decoder_unregister(ctx, &ring->decoder);
   return ret;
}

void
npt_ring_start(struct npt_ring *ring)
{
   int ret;

   assert(!ring->started);
   ring->started = true;
   ret = thrd_create(&ring->thread, npt_ring_thread, ring);
   if (ret != thrd_success)
      ring->started = false;
}

bool
npt_ring_stop(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   /* Nothing to join: ring->thread is only valid once npt_ring_start
    * has run, and joining the zero value would fault. */
   if (!ring->started) {
      mtx_unlock(&ring->mutex);
      return true;
   }
   if (thrd_equal(ring->thread, thrd_current())) {
      mtx_unlock(&ring->mutex);
      return false;
   }
   ring->started = false;
   /* Broadcast: the ring thread and any wait_virtqueue_seqno waiter
    * both have to observe the cleared started flag. */
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
   /* And a ring lookup the thread waits in (npt_ring_lookup_wait_locked),
    * which ends on the flag. */
   struct npt_context *ctx = ring->context;
   mtx_lock(&ctx->ring_mutex);
   cnd_broadcast(&ctx->ring_cond);
   mtx_unlock(&ctx->ring_mutex);

   thrd_join(ring->thread, NULL);

   return true;
}

void
npt_ring_drain(struct npt_ring *ring)
{
   struct npt_context *ctx = ring->context;

   /* Read once: the guest published it before it sent the DESTROY_RING,
    * and what it writes there later is not the ring's to decode. */
   const uint32_t tail = npt_ring_load_tail(ring);
   const uint64_t t0 = npt_ring_now();

   mtx_lock(&ring->mutex);
   if (!ring->started || thrd_equal(ring->thread, thrd_current())) {
      mtx_unlock(&ring->mutex);
      return;
   }
   atomic_store_explicit(&ring->draining, true, memory_order_relaxed);
   /* As a doorbell: a parked thread decodes now. */
   ring->pending_notify = true;
   /* Waited for as a peer ring waits for a position (the decode loop's
    * Dekker pairing), so the wake comes as the head gets there. */
   struct npt_ring_peer_wait wait = { .seqno = tail };
   list_addtail(&wait.head, &ring->peer_waits);
   npt_ring_update_peer_wake_at(ring);
   atomic_fetch_add_explicit(&ring->peer_waiters, 1, memory_order_release);
   atomic_thread_fence(memory_order_seq_cst);
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
   /* And a ring lookup the thread waits in, which ends on the flag. */
   mtx_lock(&ctx->ring_mutex);
   cnd_broadcast(&ctx->ring_cond);
   mtx_unlock(&ctx->ring_mutex);

   bool late = false;
   mtx_lock(&ring->mutex);
   /* Done once the head is at the tail and no ring submission is due
    * there: those came on the context path before the DESTROY_RING. */
   while ((!npt_seqno_ge(npt_ring_load_head(ring), tail) ||
           npt_ring_job_due(ring, npt_ring_load_head(ring))) &&
          !ring->jobs_closed && !ctx->cs_fatal_error) {
      if (npt_ring_now() - t0 >= NPT_RING_DRAIN_NS) {
         late = true;
         break;
      }
      npt_ring_cond_wait_ns(ring, 10ull * 1000 * 1000);
   }
   list_del(&wait.head);
   npt_ring_update_peer_wake_at(ring);
   atomic_fetch_sub_explicit(&ring->peer_waiters, 1, memory_order_relaxed);
   const uint32_t head = npt_ring_load_head(ring);
   mtx_unlock(&ring->mutex);

   if (late)
      npt_log("destroy_ring: ring %" PRIu64 " still short of its tail %u "
              "(head %u) after %" PRIu64 " ms; what is left goes with the "
              "context", ring->id, tail, head, (npt_ring_now() - t0) / 1000000);
}

void
npt_ring_notify(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   ring->pending_notify = true;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

void
npt_ring_notify_feedback(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   ring->feedback_notify = true;
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

void
npt_ring_wake(struct npt_ring *ring)
{
   mtx_lock(&ring->mutex);
   cnd_broadcast(&ring->cond);
   mtx_unlock(&ring->mutex);
}

/* Caller holds ctx->ring_mutex; `self` has just set its peer wait.
 * Follows the waits from `self`: each ring named waits in turn for the
 * next, at a position its head has not reached.  A ring in a peer wait
 * decodes nothing more until the wait ends, so its head stays where it
 * is, and a chain of such waits back to `self` is a cycle none of them
 * leaves.  A chain that reaches a ring not waiting, or a position already
 * passed, ends.  Every wait runs this walk as it starts, so a cycle is
 * found by the wait that closes it, and no chain is longer than the
 * context's live rings. */
static bool
npt_ring_peer_wait_closes_cycle_locked(const struct npt_ring *self)
{
   const struct npt_ring *r = self->peer_wait_target;
   uint32_t need = self->peer_wait_seqno;
   for (uint32_t i = 0; r && i <= NPT_RING_LIVE_MAX; i++) {
      if (npt_seqno_ge(npt_ring_load_head(r), need))
         return false;
      if (r == self)
         return true;
      need = r->peer_wait_seqno;
      r = r->peer_wait_target;
   }
   return false;
}

void
npt_ring_wait_peer_seqno(struct npt_context *ctx, struct npt_ring *self,
                         uint64_t target_id, uint32_t seqno)
{
   const uint64_t report_ns = 5000000000ull;
   const uint64_t t0 = npt_ring_now();
   uint64_t next_report = t0 + report_ns;

   /* Register as a waiter under the list lock: destroy_by_id drops a
    * ring only once it sees no waiters under that same lock, so from
    * here until the decrement the target cannot go away. */
   mtx_lock(&ctx->ring_mutex);
   struct npt_ring *target = npt_ring_lookup_wait_locked(ctx, target_id);
   if (!target) {
      mtx_unlock(&ctx->ring_mutex);
      return;
   }
   /* A position the guest has not published on the target may never be
    * reached -- a ring never written stays at 0 -- and the wait would
    * hold this ring, and every fence behind it, for as long as both
    * live. */
   if (!npt_ring_seqno_published(target, seqno)) {
      npt_log("wait_peer: ring %" PRIu64 " waits for ring %" PRIu64
              " to reach %u, past its tail %u; the context is fatal",
              self->id, target->id, seqno, npt_ring_load_tail(target));
      ctx->cs_fatal_error = true;
      mtx_unlock(&ctx->ring_mutex);
      return;
   }
   /* A ring decodes what was published on it unless it waits or is in a
    * back-end call; its other waits are bounded (an object's Create, a
    * CREATE_RING, a virtqueue seqno, a D3D11 fence's raise).  So a peer
    * wait which never ends is in a cycle of peer waits, or behind a
    * back-end call that never returns.  A guest keeps its edges acyclic
    * by naming only bytes written before the edge, which the host cannot
    * see; one that publishes rings whose edges name each other's later
    * positions would stop them all. */
   if (!npt_seqno_ge(npt_ring_load_head(target), seqno)) {
      self->peer_wait_target = target;
      self->peer_wait_seqno = seqno;
      if (npt_ring_peer_wait_closes_cycle_locked(self)) {
         npt_log("wait_peer: ring %" PRIu64 " waiting for ring %" PRIu64
                 " to reach %u closes a cycle of waits; the context is "
                 "fatal", self->id, target->id, seqno);
         self->peer_wait_target = NULL;
         ctx->cs_fatal_error = true;
         mtx_unlock(&ctx->ring_mutex);
         return;
      }
   }
   atomic_fetch_add_explicit(&target->peer_pins, 1, memory_order_relaxed);
   mtx_unlock(&ctx->ring_mutex);

   mtx_lock(&target->mutex);
   struct npt_ring_peer_wait wait = { .seqno = seqno };
   list_addtail(&wait.head, &target->peer_waits);
   npt_ring_update_peer_wake_at(target);
   /* Only now, with the wake position published, announce the waiter:
    * the decode loop reads the count first and the position second, so
    * a count it sees always comes with a position that covers this
    * wait.  The count must then be visible to the loop before this
    * thread reads the head it might already have published; the loop
    * pairs the same way (publish head, then read the count). */
   atomic_fetch_add_explicit(&target->peer_waiters, 1, memory_order_release);
   atomic_thread_fence(memory_order_seq_cst);
   /* The tail is the guest's to write, and a guest that moved it back
    * below the position after the check would leave the target idle
    * short of it; a conforming guest's tail only grows. */
   bool withdrawn = false;
   while (!npt_seqno_ge(npt_ring_load_head(target), seqno) &&
          target->started && self->started && !ctx->cs_fatal_error) {
      if (!npt_ring_seqno_published(target, seqno)) {
         withdrawn = true;
         break;
      }
      npt_ring_cond_wait_ns(target, 10ull * 1000 * 1000);
      const uint64_t now = npt_ring_now();
      if (now >= next_report) {
         npt_log("wait_peer: ring %" PRIu64 " has waited %" PRIu64
                 " ms for ring %" PRIu64 " to reach %u (head=%u tail=%u)",
                 self->id, (now - t0) / 1000000, target->id, seqno,
                 npt_ring_load_head(target), npt_ring_load_tail(target));
         next_report = now + report_ns;
      }
   }
   /* Ended by this ring's stop, the position not reached: the edge was
    * not met, so nothing behind it runs. */
   if (!self->started && !npt_seqno_ge(npt_ring_load_head(target), seqno))
      self->cut = true;
   list_del(&wait.head);
   npt_ring_update_peer_wake_at(target);
   atomic_fetch_sub_explicit(&target->peer_waiters, 1, memory_order_relaxed);
   mtx_unlock(&target->mutex);
   /* Before the pin goes: a cycle walk follows the pointer under
    * ring_mutex, and the pin is what keeps the target alive. */
   mtx_lock(&ctx->ring_mutex);
   self->peer_wait_target = NULL;
   if (withdrawn) {
      npt_log("wait_peer: ring %" PRIu64 " waits for ring %" PRIu64
              " to reach %u, and its tail went back to %u; the context is "
              "fatal", self->id, target->id, seqno,
              npt_ring_load_tail(target));
      ctx->cs_fatal_error = true;
   }
   mtx_unlock(&ctx->ring_mutex);
   atomic_fetch_sub_explicit(&target->peer_pins, 1, memory_order_release);
}

/* Caller holds ring->mutex. */
static void
npt_ring_update_peer_wake_at(struct npt_ring *ring)
{
   bool any = false;
   uint32_t min = 0;
   list_for_each_entry(struct npt_ring_peer_wait, w, &ring->peer_waits, head) {
      if (!any || !npt_seqno_ge(w->seqno, min))
         min = w->seqno;
      any = true;
   }
   atomic_store_explicit(&ring->peer_wake_at, min, memory_order_relaxed);
}

void
npt_ring_watch_add(struct npt_ring *ring, struct npt_ring_watch *watch)
{
   mtx_lock(&ring->watch_mutex);
   list_addtail(&watch->head, &ring->watch);
   atomic_store_explicit(&ring->watch_pending, true, memory_order_release);
   mtx_unlock(&ring->watch_mutex);
}

/* Move every watch whose position `head` has reached (all of them when
 * `all`) onto `settled`. */
static void
npt_ring_detach_watches(struct npt_ring *ring, uint32_t head, bool all,
                        struct list_head *settled)
{
   mtx_lock(&ring->watch_mutex);
   list_for_each_entry_safe(struct npt_ring_watch, w, &ring->watch, head) {
      if (!all && !npt_seqno_ge(head, w->seqno))
         break;
      list_del(&w->head);
      list_addtail(&w->head, settled);
   }
   if (list_is_empty(&ring->watch))
      atomic_store_explicit(&ring->watch_pending, false,
                            memory_order_relaxed);
   mtx_unlock(&ring->watch_mutex);
}

static void
npt_ring_settle_list(struct npt_context *ctx, struct list_head *settled)
{
   list_for_each_entry_safe(struct npt_ring_watch, w, settled, head) {
      list_del(&w->head);
      npt_context_deferred_release_settle(ctx, w->release);
   }
}

void
npt_ring_settle_watches(struct npt_ring *ring, uint32_t head)
{
   struct list_head settled;
   list_inithead(&settled);
   npt_ring_detach_watches(ring, head, false, &settled);
   npt_ring_settle_list(ring->context, &settled);
}

void
npt_ring_settle_all_watches(struct npt_ring *ring)
{
   struct list_head settled;
   list_inithead(&settled);
   npt_ring_detach_watches(ring, 0, true, &settled);
   npt_ring_settle_list(ring->context, &settled);
}

/* On the ring's thread, with nothing to decode.  Settles the watches the
 * head has reached -- one placed as the head passed its position, after
 * the decode loop last looked, is settled only here -- and returns false
 * for a watch past the tail.  The tail is read under watch_mutex, after
 * the one the watch was placed against (npt_context_release_object_ordered
 * reads it before it takes the mutex), so a tail below the watch has moved
 * back since. */
static bool
npt_ring_idle_watches(struct npt_ring *ring)
{
   npt_ring_settle_watches(ring, npt_ring_load_head(ring));

   bool past = false;
   uint32_t seqno = 0, tail = 0;
   mtx_lock(&ring->watch_mutex);
   tail = npt_ring_load_tail(ring);
   list_for_each_entry(struct npt_ring_watch, w, &ring->watch, head) {
      if (!npt_seqno_ge(tail, w->seqno)) {
         past = true;
         seqno = w->seqno;
         break;
      }
   }
   mtx_unlock(&ring->watch_mutex);

   if (past)
      npt_log("ring %" PRIu64 ": a release waits for it to reach %u, and its "
              "tail went back to %u; the context is fatal", ring->id, seqno,
              tail);
   return !past;
}

bool
npt_ring_write_extra(struct npt_ring *ring, size_t offset, uint32_t val)
{
   struct npt_ring_extra *extra = &ring->extra;

   if (unlikely(extra->cached_offset != offset || !extra->cached_data)) {
      const struct npt_region access = NPT_REGION_INIT(offset, sizeof(val));
      if (!npt_region_is_valid(&access) || !npt_region_is_within(&access, &extra->region))
         return false;

      extra->cached_offset = offset;
      extra->cached_data = get_resource_pointer(ring->resource, extra->offset + offset);
   }

   atomic_store_explicit(extra->cached_data, val, memory_order_release);

   return true;
}

/* ====================================================================== */
/* Per-command helpers                                                    */
/* ====================================================================== */

static bool
npt_ring_validate_layout(const struct npt_ring_layout *layout)
{
   const struct npt_resource *res = layout->resource;
   const struct npt_region res_region = { .begin = 0, .end = res->size };

   if (!npt_region_is_valid(&layout->head) ||
       !npt_region_is_valid(&layout->tail) ||
       !npt_region_is_valid(&layout->status) ||
       !npt_region_is_valid(&layout->buffer) ||
       !npt_region_is_valid(&layout->extra))
      return false;

   if (npt_region_size(&layout->head) != sizeof(uint32_t) ||
       npt_region_size(&layout->tail) != sizeof(uint32_t) ||
       npt_region_size(&layout->status) != sizeof(uint32_t))
      return false;

   if (!npt_region_is_aligned(&layout->head, 4) ||
       !npt_region_is_aligned(&layout->tail, 4) ||
       !npt_region_is_aligned(&layout->status, 4))
      return false;

   const size_t buf_size = npt_region_size(&layout->buffer);
   if (!buf_size || !util_is_power_of_two_nonzero(buf_size) ||
       buf_size > NPT_RING_BUFFER_MAX_SIZE)
      return false;

   if (!npt_region_is_within(&layout->head, &res_region) ||
       !npt_region_is_within(&layout->tail, &res_region) ||
       !npt_region_is_within(&layout->status, &res_region) ||
       !npt_region_is_within(&layout->buffer, &res_region) ||
       !npt_region_is_within(&layout->extra, &res_region))
      return false;

   /* Reject overlapping control regions: a buggy guest aliasing head
    * onto tail would corrupt the producer/consumer invariant. */
   if (!npt_region_is_disjoint(&layout->head, &layout->tail) ||
       !npt_region_is_disjoint(&layout->head, &layout->status) ||
       !npt_region_is_disjoint(&layout->tail, &layout->status))
      return false;
   if (!npt_region_is_disjoint(&layout->head, &layout->buffer) ||
       !npt_region_is_disjoint(&layout->tail, &layout->buffer) ||
       !npt_region_is_disjoint(&layout->status, &layout->buffer))
      return false;
   if (!npt_region_is_disjoint(&layout->head, &layout->extra) ||
       !npt_region_is_disjoint(&layout->tail, &layout->extra) ||
       !npt_region_is_disjoint(&layout->status, &layout->extra) ||
       !npt_region_is_disjoint(&layout->buffer, &layout->extra))
      return false;

   return true;
}

struct npt_ring *
npt_ring_find_by_id(struct npt_context *ctx, uint64_t ring_id)
{
   mtx_lock(&ctx->ring_mutex);
   struct npt_ring *ring = NULL;
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
      if (r->id == ring_id) {
         ring = r;
         break;
      }
   }
   mtx_unlock(&ctx->ring_mutex);
   return ring;
}

/* How long a ring's thread waits for a ring the guest named to be
 * registered.  The guest sends CREATE_RING on the context path before any
 * thread of its own can name the ring, so the wait only covers the host's
 * lag in decoding it; a ring still unknown after this is one the guest
 * never created, and the waiting ring would hold its timeline, and every
 * fence behind it, until the ring goes.  Well inside the guest's GPU
 * timeout, as an object lookup waiting for its Create is. */
#define NPT_RING_UNREGISTERED_WAIT_NS (1000ull * 1000 * 1000)

/* Caller holds ctx->ring_mutex, which is dropped while waiting.  Returns
 * the ring with `ring_id`, waiting for the context path to register it
 * when the guest named it before its CREATE_RING was decoded.  Returns
 * NULL for a ring already destroyed by DESTROY_RING, once the context is
 * fatal or closing, and once the calling ring is stopped or draining (the
 * calling ring then decodes nothing more, see ring->cut), so the thread
 * does not hold up the DESTROY_RING or the context teardown which joins
 * it.  A ring still unregistered after NPT_RING_UNREGISTERED_WAIT_NS was
 * never created: the context is made fatal and NULL returned, which fails
 * the command and stops the ring, so its submissions and fences retire.
 * The context path does not wait: it is the thread which registers
 * rings, so one it has not registered when it names it is never coming
 * while it waits. */
struct npt_ring *
npt_ring_lookup_wait_locked(struct npt_context *ctx, uint64_t ring_id)
{
   const uint64_t t0 = npt_ring_now();
   struct npt_ring *self = npt_ring_current();
   for (;;) {
      list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
         if (r->id == ring_id)
            return r;
      }
      for (uint32_t i = 0; i < ctx->destroyed_ring_count; i++) {
         if (ctx->destroyed_ring_ids[i] == ring_id)
            return NULL;
      }
      if (!self || ctx->rings_closing || ctx->cs_fatal_error)
         return NULL;
      /* Stopped, or the context path, which registers rings, is in the
       * DESTROY_RING draining the calling ring: this one never comes now. */
      if (!self->started ||
          atomic_load_explicit(&self->draining, memory_order_relaxed)) {
         self->cut = true;
         return NULL;
      }
      /* Measured from the first look, not summed over the waits:
       * ring_cond is broadcast for every ring made, destroyed or
       * stopped, so a wait can end well before its slice. */
      const uint64_t waited_ns = npt_ring_now() - t0;
      if (waited_ns >= NPT_RING_UNREGISTERED_WAIT_NS) {
         npt_log("ring %" PRIu64 ": ring %" PRIu64 " it names is still "
                 "not created after %" PRIu64 " ms; the context is fatal",
                 self->id, ring_id, waited_ns / 1000000);
         /* Under ring_mutex, as npt_ring_retire sets it.  The decoder
          * shares the flag, so the command fails and the ring's thread
          * stops and makes the context fatal as for any failed
          * command. */
         ctx->cs_fatal_error = true;
         return NULL;
      }
      npt_cnd_wait_rel_ns(&ctx->ring_cond, &ctx->ring_mutex,
                          10ull * 1000 * 1000);
   }
}

/* Whether the context can take a ring of `ring_id`: no live ring has the
 * id (lookups and DESTROY_RING find rings by id, and would pick one of
 * the two), and fewer than NPT_RING_LIVE_MAX are live.  Rings are added
 * only by CREATE_RING, which is decoded on the context path alone, so the
 * answer holds until this ring is published. */
static bool
npt_ring_can_add(struct npt_context *ctx, uint64_t ring_id)
{
   uint32_t live = 0;
   bool dup = false;
   mtx_lock(&ctx->ring_mutex);
   list_for_each_entry(struct npt_ring, r, &ctx->rings, head) {
      dup |= r->id == ring_id;
      live++;
   }
   mtx_unlock(&ctx->ring_mutex);
   if (dup) {
      npt_log("create_ring: ring %" PRIu64 " is already live", ring_id);
      return false;
   }
   if (live >= NPT_RING_LIVE_MAX) {
      npt_log("create_ring: ring %" PRIu64 " would be past the %u live "
              "rings a context has", ring_id, NPT_RING_LIVE_MAX);
      return false;
   }
   return true;
}

bool
npt_ring_create_from_cmd(struct npt_context *ctx,
                         const struct npt_cmd_create_ring *cmd)
{
   /* Before anything is made or written for the ring.  Refused, the
    * command fails and the context is fatal: CREATE_RING has no reply. */
   if (!npt_ring_can_add(ctx, cmd->ring_id))
      return false;

   struct npt_resource *res = npt_context_get_resource(ctx, cmd->res_id);
   if (!res || res->fd_type != VIRGL_RESOURCE_FD_SHM) {
      npt_log("create_ring: invalid resource %u", cmd->res_id);
      return false;
   }

   struct npt_ring_layout layout = {
      .resource = res,
      .head = NPT_REGION_INIT(cmd->head_offset, sizeof(uint32_t)),
      .tail = NPT_REGION_INIT(cmd->tail_offset, sizeof(uint32_t)),
      .status = NPT_REGION_INIT(cmd->status_offset, sizeof(uint32_t)),
      .buffer = NPT_REGION_INIT(cmd->buffer_offset, cmd->buffer_size),
      .extra = NPT_REGION_INIT(cmd->extra_offset, cmd->extra_size),
   };

   if (!npt_ring_validate_layout(&layout)) {
      npt_log("create_ring: invalid ring layout");
      return false;
   }

   /* Report the host backend's workaround flags into the guest-visible ring
    * blob; the guest reads this word once at init and gates host-backend-
    * specific shader/cap patches on it. Bounds-checked (4 bytes, 4-aligned,
    * within the resource); the guest picks an offset it keeps disjoint from the
    * ring regions it owns. NPT_WA_FLAGS_PRESENT marks the word as written. */
   if (cmd->workaround_offset) {
      if ((cmd->workaround_offset & 3u) ||
          (size_t)cmd->workaround_offset + sizeof(uint32_t) > res->size) {
         npt_log("create_ring: bad workaround_offset %u", cmd->workaround_offset);
         return false;
      }
      struct npt_d3d_library *lib = npt_renderer_get_library();
      uint32_t flags = (lib ? lib->workaround_flags : 0u) | NPT_WA_FLAGS_PRESENT;
      atomic_store_explicit(
         (_Atomic uint32_t *)((uint8_t *)res->u.data + cmd->workaround_offset),
         flags, memory_order_release);
   }

   struct npt_ring *ring = npt_ring_create(&layout, ctx, cmd->idle_timeout);
   if (!ring) {
      npt_log("create_ring: failed to create ring");
      return false;
   }

   ring->id = cmd->ring_id;

   /* The monitor thread goes first: a ring is published only once nothing
    * can fail any more.  Published, it can be found by another ring's
    * thread (WAIT_PEER, a release ordered after it), which holds it from
    * then on; one that failed after that could only be retired, not
    * freed. */
   if (cmd->monitor_report_period_us &&
       !npt_context_ring_monitor_init(ctx, cmd->monitor_report_period_us)) {
      /* Nothing would refresh the ring's heartbeat without a monitor
       * thread, so fail loudly and let the guest tear down rather than
       * leave it spinning its watchdog to a hard abort. */
      npt_log("create_ring: failed to start ring monitor for ring %"
              PRIu64, cmd->ring_id);
      npt_ring_destroy(ring);
      return false;
   }

   /* Arm the ring as monitored and stamp a first heartbeat before
    * publishing it to ctx->rings, under the same lock the monitor thread
    * scans.  The guest watchdog only judges a counter it has seen move
    * off zero, so a ring is covered from creation rather than from the
    * monitor's first tick one report period later. */
   mtx_lock(&ctx->ring_mutex);
   if (cmd->monitor_report_period_us) {
      ring->monitor = true;
      npt_ring_heartbeat(ring);
   }
   if (!list_is_empty(&ctx->rings))
      atomic_store_explicit(&ctx->multi_ring, true, memory_order_release);
   /* An id made again is no longer a destroyed one: what names it waits
    * for this ring, and the list does not grow with an id made and
    * destroyed over and over. */
   for (uint32_t i = 0; i < ctx->destroyed_ring_count; i++) {
      if (ctx->destroyed_ring_ids[i] == ring->id) {
         ctx->destroyed_ring_ids[i] =
            ctx->destroyed_ring_ids[--ctx->destroyed_ring_count];
         break;
      }
   }
   list_addtail(&ring->head, &ctx->rings);
   cnd_broadcast(&ctx->ring_cond);
   mtx_unlock(&ctx->ring_mutex);

   if (cmd->priority_valid) {
      ring->prio_valid = true;
      ring->prio = (int)cmd->priority;
   }

   npt_ring_start(ring);

   npt_log("created ring %" PRIu64 " for context %u (blob res_id=%u)",
           cmd->ring_id, ctx->ctx_id, cmd->res_id);
   return true;
}

bool
npt_ring_destroy_by_id(struct npt_context *ctx, uint64_t ring_id)
{
   struct npt_ring *ring = npt_ring_find_by_id(ctx, ring_id);

   /* Unlike Venus's vkDestroyRingMESA, which stops the ring where it is,
    * what the guest published before the DESTROY_RING is decoded first:
    * the guest publishes the releases of a device going away and does
    * not wait for them (npt_ring_drain bounds it). */
   if (ring)
      npt_ring_drain(ring);

   /* Stop without ring_mutex: the thread may need other locks to
    * exit.  npt_ring_stop returns false on self-destruct — fatal. */
   if (!ring || !npt_ring_stop(ring)) {
      npt_log("destroy_ring: ring %" PRIu64 " not found or self-destruct",
              ring_id);
      return false;
   }

   return npt_ring_retire(ctx, ring);
}

/* The most ring ids a context remembers as destroyed.  A guest makes one
 * ring per device, and a device per context; an id destroyed past this
 * many is a guest making rings to grow the list, which is searched under
 * ring_mutex at every lookup of a ring not yet registered. */
#define NPT_RING_DESTROYED_IDS_MAX 1024u

bool
npt_ring_retire(struct npt_context *ctx, struct npt_ring *ring)
{
   const uint64_t ring_id = ring->id;

   /* Stop broadcast the ring's cond, so peer waiters are on their way
    * out.  Wait for them under ring_mutex -- a waiter pins the ring
    * under it -- so none can arrive between the last check and the
    * destroy. */
   mtx_lock(&ctx->ring_mutex);
   while (atomic_load_explicit(&ring->peer_pins, memory_order_acquire)) {
      mtx_unlock(&ctx->ring_mutex);
      thrd_yield();
      mtx_lock(&ctx->ring_mutex);
   }
   /* Nothing more will ever be decoded here; every deferred release
    * waiting on this ring has what it needs.  Run them outside
    * ring_mutex: a release can reach back into ring-level state. */
   struct list_head settled;
   list_inithead(&settled);
   npt_ring_detach_watches(ring, 0, true, &settled);
   /* Remember the id: a later edge or release naming this ring must not
    * wait for a CREATE_RING that will never come.  An id the list has no
    * room for makes the context fatal, which ends those waits as well. */
   bool remembered = false;
   for (uint32_t i = 0; i < ctx->destroyed_ring_count && !remembered; i++)
      remembered = ctx->destroyed_ring_ids[i] == ring_id;
   if (!remembered && ctx->destroyed_ring_count == ctx->destroyed_ring_cap &&
       ctx->destroyed_ring_cap < NPT_RING_DESTROYED_IDS_MAX) {
      const uint32_t cap = ctx->destroyed_ring_cap ? ctx->destroyed_ring_cap * 2 : 16;
      uint64_t *ids = realloc(ctx->destroyed_ring_ids, cap * sizeof(*ids));
      if (ids) {
         ctx->destroyed_ring_ids = ids;
         ctx->destroyed_ring_cap = cap;
      }
   }
   if (!remembered && ctx->destroyed_ring_count < ctx->destroyed_ring_cap) {
      ctx->destroyed_ring_ids[ctx->destroyed_ring_count++] = ring_id;
      remembered = true;
   }
   if (!remembered) {
      npt_log("destroy_ring: ring %" PRIu64 " is past the %u destroyed ring "
              "ids a context keeps; the context is fatal", ring_id,
              ctx->destroyed_ring_count);
      ctx->cs_fatal_error = true;
   }
   npt_ring_destroy(ring);
   cnd_broadcast(&ctx->ring_cond);
   mtx_unlock(&ctx->ring_mutex);
   npt_ring_settle_list(ctx, &settled);
   return remembered;
}
