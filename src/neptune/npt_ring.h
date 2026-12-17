/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-context Neptune command ring.
 */

#ifndef NPT_RING_H
#define NPT_RING_H

#include "npt_common.h"
#include "npt_context.h"
#include "npt_cs.h"
#include "npt_profile.h"
#include "neptune-protocol/npt_protocol_transport.h"

/* Bounded by the 32-bit head/tail counter. */
#define NPT_RING_BUFFER_MAX_SIZE (16u * 1024 * 1024)

struct npt_ring_layout {
   const struct npt_resource *resource;

   struct npt_region head;
   struct npt_region tail;
   struct npt_region status;
   struct npt_region buffer;
   struct npt_region extra;
};

static_assert(ATOMIC_INT_LOCK_FREE == 2 && sizeof(atomic_uint) == 4,
              "npt_ring_control requires lock-free 32-bit atomic_uint");

struct npt_ring_control {
   volatile atomic_uint *head;
   const volatile atomic_uint *tail;
   volatile atomic_uint *status;
};

struct npt_ring_buffer {
   uint32_t size;
   uint32_t mask;
   uint32_t cur;
   const uint8_t *data;
};

struct npt_ring_extra {
   size_t offset;
   struct npt_region region;

   size_t cached_offset;
   volatile atomic_uint *cached_data;
};

struct npt_ring {
   uint64_t id;
   struct list_head head;

   const struct npt_resource *resource;
   struct npt_ring_control control;
   struct npt_ring_buffer buffer;
   struct npt_ring_extra extra;

   struct npt_cs_encoder encoder;
   struct npt_cs_decoder decoder;

   /* Copy of the context's dispatch with encoder/decoder rebound to
    * this ring's CS pair.  `data` still points at npt_context. */
   struct npt_dispatch_context dispatch;

   /* What a ring submission's command answers into: its own reply window,
    * or none.  Apart from `encoder`, whose stream the guest set on the ring
    * and may destroy while a submission runs, so that the destroy sees
    * both streams.  Decoded with `decoder`, through `job_dispatch`. */
   struct npt_cs_encoder job_encoder;
   struct npt_dispatch_context job_dispatch;

   struct npt_context *context;

   uint64_t idle_timeout;
   /* Bound of the next idle park: doubles from NPT_RING_PARK_MIN_NS to
    * NPT_RING_PARK_MAX_NS while the ring stays empty, back to the minimum
    * on work or a doorbell.  Ring-thread private. */
   uint64_t park_ns;
   /* Per-ring countdown for npt_feedback_poll (dispatch-thread private). */
   uint32_t feedback_poll_skip;
   void *cmd;

   mtx_t mutex;
   cnd_t cond;
   thrd_t thread;
   atomic_bool started;
   /* This thread runs QOS_CLASS_UTILITY (efficiency cores). */
   bool qos_utility;

   /* Both guarded by ring->mutex: set there by the notify helpers,
    * cleared and re-tested there by the ring thread's idle wait, which
    * is what makes the wake-up unmissable.  Kept apart because they
    * mean different things to that wait -- pending_notify says the
    * guest submitted work, so the thread is back on the hot path;
    * feedback_notify says a feedback entry needs one poll, which the
    * thread does without leaving the idle regime. */
   atomic_bool pending_notify;
   atomic_bool feedback_notify;

   /* Set when CREATE_RING's monitor_report_period_us is nonzero.
    * The per-context monitor thread OR-sets ALIVE on every flagged ring. */
   atomic_bool monitor;

   /* Best-effort: setpriority() may fail silently without CAP_SYS_NICE. */
   bool prio_valid;
   int  prio;

   struct npt_profile_ring profile;

   /* Guarded by npt_profile.rings_mutex. */
   struct list_head profile_head;

   /* Guarded by ring->mutex/cond.  64-bit to avoid wraparound. */
   uint64_t virtqueue_seqno;

   /* Ring threads blocked in npt_ring_wait_peer_seqno on THIS ring's
    * decode position, and the lowest position any of them waits for.
    * The decode loop reads both (relaxed, ring-private line) after every
    * head publish and only takes ring->mutex to broadcast once the head
    * reaches that position, so an unwatched ring pays one load per
    * command and a watched one one broadcast per satisfied wait.  The
    * list is guarded by ring->mutex. */
   atomic_uint peer_waiters;
   atomic_uint peer_wake_at;
   struct list_head peer_waits;
   /* Threads that resolved this ring by id and may still touch it;
    * taken under ctx->ring_mutex, which destroy_by_id waits out. */
   atomic_uint peer_pins;
   /* The ring this ring's thread waits for in WAIT_PEER, and the
    * position it waits for it to reach; NULL when it waits for none.
    * Guarded by ctx->ring_mutex; the target is pinned (peer_pins) for
    * as long as it is set.  npt_ring_wait_peer_seqno follows these to
    * find a wait that closes a cycle. */
   const struct npt_ring *peer_wait_target;
   uint32_t peer_wait_seqno;

   /* Deferred COM_RELEASEs waiting for THIS ring's head to pass a
    * position, sorted by that position (snapshots of the tail are taken
    * in decode order).  The decode loop checks the first entry after
    * every head publish; guarded by watch_mutex.  A ring that goes
    * settles every entry: what it did not decode by then it never will
    * (npt_ring_drain, npt_ring_retire). */
   mtx_t watch_mutex;
   struct list_head watch;
   atomic_bool watch_pending;

   /* Ring submissions (RING_SUBMIT) waiting for the head to reach their
    * position, in the order they arrived; guarded by ring->mutex, which
    * is also what the thread decides to wait under, so one which arrives
    * while the ring is idle is not missed.  job_pending says there is
    * one, and job_due_at is the lowest position at which one can run (the
    * lowest of each timeline's first); both are written under the mutex
    * whenever the list changes, so the decode loop reads them without it
    * and takes it only once a job is due. */
   struct list_head jobs;
   uint32_t job_count;
   atomic_bool job_pending;
   atomic_uint job_due_at;
   /* The thread has left its decode loop and stopped running jobs: none
    * is taken any more, and the head stays where it is.  Set under
    * ring->mutex with a broadcast, for npt_ring_drain. */
   bool jobs_closed;

   /* DESTROY_RING has the thread decode up to the tail the guest published
    * before it (npt_ring_drain); set under ring->mutex.  The waits only the
    * context path can end -- a ring's CREATE_RING, a virtqueue seqno -- do
    * not wait while it is set: that path is in the DESTROY_RING. */
   atomic_bool draining;
   /* A wait of the ring's own ended unmet because the ring was stopped or
    * is draining: the command it was in did not run as written, so the
    * thread decodes nothing more -- not the rest of an executed command
    * stream or a submission's command either -- and a submission it was in
    * retires FATAL.  Ring-thread private. */
   bool cut;
};

/* A ring submission: when the ring's head is at or past `seqno`, the
 * ring's thread runs the command (cmd_size bytes at cmd, none when 0)
 * with the reply window as its reply stream, and gives the timeline entry
 * up.  The resources are pinned by the caller and unpinned when the job
 * is done; cmd_copy is freed. */
struct npt_timeline_entry;
struct npt_ring_job {
   struct list_head head;
   uint32_t seqno;
   uint32_t ring_idx;
   struct npt_timeline_entry *entry;
   const uint8_t *cmd;
   uint32_t cmd_size;
   uint8_t *cmd_copy;
   struct npt_resource *cmd_res;
   struct npt_resource *reply_res;
   uint32_t reply_offset;
   uint32_t reply_size;
};

/* The most ring submissions a ring holds before it has run them. */
#define NPT_RING_MAX_JOBS 1024u

/* Takes the job (and frees it, done or refused).  False when the ring
 * holds too many or is stopping; the job's timeline entry is given up
 * either way. */
bool
npt_ring_submit_job(struct npt_ring *ring, struct npt_ring_job *job);

/* One ring's share of a deferred release: settled once the ring's head
 * passes seqno (npt_context_deferred_release_settle). */
struct npt_ring_watch {
   struct list_head head;
   struct npt_deferred_release *release;
   uint32_t seqno;
};

struct npt_ring_peer_wait {
   struct list_head head;
   uint32_t seqno;
};

/* Caller holds ring->mutex. */
static inline uint64_t
npt_ring_load_virtqueue_seqno(const struct npt_ring *ring)
{
   return ring->virtqueue_seqno;
}

/* Monotonic: never rewinds. */
void
npt_ring_store_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno);

/* On the ring's own thread.  False if the seqno was still not submitted
 * after NPT_RING_VIRTQUEUE_WAIT_NS.  A wait the ring's stop or its drain
 * ends sets ring->cut, and one a fatal context ends returns true: either
 * way the decode loop stops at the command's end. */
bool
npt_ring_wait_virtqueue_seqno(struct npt_ring *ring, uint64_t seqno);

struct npt_ring *
npt_ring_create(const struct npt_ring_layout *layout,
                struct npt_context *ctx,
                uint64_t idle_timeout);

void
npt_ring_destroy(struct npt_ring *ring);

void
npt_ring_start(struct npt_ring *ring);

bool
npt_ring_stop(struct npt_ring *ring);

/* DESTROY_RING, before npt_ring_stop: decode what the guest published on
 * the ring before it, for up to NPT_RING_DRAIN_NS. */
void
npt_ring_drain(struct npt_ring *ring);

/* Guest doorbell: work is in the ring, so the thread leaves the idle
 * regime. */
void
npt_ring_notify(struct npt_ring *ring);

/* A feedback entry owes a poll.  Wakes an idle thread for that one poll
 * without claiming the ring has work, so the idle regime survives. */
void
npt_ring_notify_feedback(struct npt_ring *ring);

/* Wake every waiter on this ring so each re-tests its own predicate.
 * Sets no flag: for state the waiters read directly, such as the
 * context's fatal error. */
void
npt_ring_wake(struct npt_ring *ring);

bool
npt_ring_write_extra(struct npt_ring *ring, size_t offset, uint32_t val);

/* Returns NULL on miss.  The returned pointer is stable for the
 * ring's lifetime; lifetime is bounded by caller serialisation with
 * DESTROY_RING (dispatcher holds ctx->ring_mutex). */
struct npt_ring *
npt_ring_find_by_id(struct npt_context *ctx, uint64_t ring_id);

struct npt_ring *
npt_ring_lookup_wait_locked(struct npt_context *ctx, uint64_t ring_id);

/* Per-command helpers for multi-step lifecycle ops.  Each takes
 * already-decoded args and returns true on success; false on failure
 * with the reason logged. */

bool
npt_ring_create_from_cmd(struct npt_context *ctx,
                         const struct npt_cmd_create_ring *cmd);

bool
npt_ring_destroy_by_id(struct npt_context *ctx, uint64_t ring_id);

/* Free a ring npt_ring_stop has stopped, as DESTROY_RING does: once no
 * peer waits on it any more, with the deferred releases watching it
 * settled and its id remembered.  The caller holds no ring lock.  False
 * when the id could not be remembered (NPT_RING_DESTROYED_IDS_MAX): the
 * context is then fatal. */
bool
npt_ring_retire(struct npt_context *ctx, struct npt_ring *ring);

static inline uint32_t
npt_ring_load_head(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->control.head, memory_order_acquire);
}

static inline uint32_t
npt_ring_load_tail(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->control.tail, memory_order_acquire);
}

/* Whether `seqno` is at or below the position the guest has published on
 * `ring` (its tail).  The guest names another ring's position -- in a
 * WAIT_PEER, an ordered COM_RELEASE or a RING_WAIT_SEQNO -- only once it
 * has published it there, and publishes it (a fenced tail store) before
 * it writes the command naming it, so the host reads at least that tail
 * by the time it decodes the command.  A position past it is one the ring
 * may never reach. */
static inline bool
npt_ring_seqno_published(const struct npt_ring *ring, uint32_t seqno)
{
   return npt_seqno_ge(npt_ring_load_tail(ring), seqno);
}

/* The ring whose thread is decoding `dispatch` (a copy of the context
 * dispatch rebound to that ring's decoder: `dispatch` or `job_dispatch`). */
static inline struct npt_ring *
npt_ring_from_dispatch(struct npt_dispatch_context *dispatch)
{
   return (struct npt_ring *)((uint8_t *)dispatch->decoder -
                              offsetof(struct npt_ring, decoder));
}

/* The ring whose decode thread this is, or NULL on the context
 * (virtqueue) thread and everything else.  Waits that may take
 * arbitrarily long -- a peer ring's decode position, an object another
 * ring has yet to register -- are allowed only on a ring thread: the
 * context thread runs inside QEMU's synchronous control-queue handling,
 * and blocking it stalls every vCPU of the guest.  Such waits also end
 * when the ring is stopped, so a DESTROY_RING can join it. */
struct npt_ring *
npt_ring_current(void);

/* Block the calling ring thread until ring target_id's decode position
 * reaches seqno.  Returns once satisfied, once the target stops or is
 * gone (it decodes nothing more: what it did not reach never runs, so the
 * edge is met), or once the context goes fatal.  The target is resolved
 * and pinned against destruction under ctx->ring_mutex. */
void
npt_ring_wait_peer_seqno(struct npt_context *ctx, struct npt_ring *self,
                         uint64_t target_id, uint32_t seqno);

/* Register a deferred-release watch on `ring` (caller holds
 * ctx->ring_mutex, which keeps the ring alive). */
void
npt_ring_watch_add(struct npt_ring *ring, struct npt_ring_watch *watch);

/* Settle the watches `head` has reached; called by the decode loop. */
void
npt_ring_settle_watches(struct npt_ring *ring, uint32_t head);

/* Settle every watch of a ring npt_ring_stop has stopped: nothing more is
 * decoded there.  The caller holds no ring lock. */
void
npt_ring_settle_all_watches(struct npt_ring *ring);

static inline void
npt_ring_set_status_bits(struct npt_ring *ring, uint32_t mask)
{
   atomic_fetch_or_explicit(ring->control.status, mask, memory_order_seq_cst);
}

/* One monitor tick: set ALIVE and advance the heartbeat counter.  The add
 * starts above the flag bits, so it never touches them; the counter wraps
 * harmlessly, the guest only compares it for change. */
static inline void
npt_ring_heartbeat(struct npt_ring *ring)
{
   atomic_fetch_or_explicit(ring->control.status, NPT_RING_STATUS_ALIVE_BIT,
                            memory_order_seq_cst);
   atomic_fetch_add_explicit(ring->control.status, NPT_RING_STATUS_HEARTBEAT_ONE,
                             memory_order_seq_cst);
}

#endif /* NPT_RING_H */
