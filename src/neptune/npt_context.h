/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-renderer-context Neptune state.
 */

#ifndef NPT_CONTEXT_H
#define NPT_CONTEXT_H

#include "npt_common.h"
#include "npt_cs.h"
#include "npt_descriptor.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_renderer.h"
#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include "virgl_resource.h"

/* Workers per context for npt_context_create_async.  A pipeline compile
 * is CPU-bound in the backend, and an app that creates pipelines from
 * several threads expects them to compile side by side. */
#define NPT_ASYNC_CREATE_THREADS 4

struct npt_queue;

/* Server-created resource (a shared texture's dmabuf export) that the
 * guest later claims via create_blob. */
struct npt_pending_blob {
   uint64_t blob_id;
   enum virgl_resource_fd_type fd_type;
   int fd;
   uint64_t size;
   /* enum virgl_formats the exporting context created the texture with,
    * or 0 if unknown.  See virgl_resource::export_format. */
   uint32_t virgl_format;
};

/* Sync Map/Unmap bookkeeping.  Keyed by (resource_id, subresource):
 * the map pool packs many resources' slots into ONE shm blob, so state
 * cannot live on the blob — two overlapping sync maps of pool
 * neighbours would clobber each other's mapped_data and mismatch their
 * unmaps.  Kept in a per-context table (all map/unmap for a context
 * run on its ring thread; no locking needed). */
struct npt_sync_map_entry {
   uint64_t resource_id;
   uint32_t subresource;
   uint32_t access_flags;  /* NPT_MAP_ACCESS_* — decides copy direction */
   void    *mapped_data;   /* host pointer returned by D3D11/12 Map */
   uint32_t mapped_size;
   bool     persistent;    /* D3D12 persistent map: no Unmap expected */
   /* The Map landed on a guest shmem bound to the buffer: the guest
    * wrote it in place, so UNMAP copies nothing. */
   bool     external;
};

struct npt_resource {
   uint32_t res_id;

   enum virgl_resource_fd_type fd_type;
   bool iov_owned; /* data borrowed from IOV: don't munmap */

   /* A struct, not a union: an imported shm resource keeps BOTH its
    * mapping (ring/feedback/transfer windows read data) and its fd
    * (on hosts where shared textures ride shm, SHARED_OPEN_RES hands
    * the fd back to the D3D library).  fd is -1 when absent (e.g.
    * iov-backed guest storage). */
   struct {
      int fd;          /* dma_buf / opaque / shm export */
      uint8_t *data;   /* shm mapping */
   } u;

   size_t size;

   /* fd is a GPU dmabuf rather than a memfd; u.data maps it. */
   bool dmabuf_backed;

   /* Users of u.data that outlive a resource_mutex section: live
    * ID3D12Heap imports aliasing it, an import in progress, and a
    * MAP/UNMAP copying through it.  DESTROY_RESOURCE is a virtio control
    * command, not ordered against ring commands, so it can arrive while
    * any of these runs.  While nonzero the mapping must NOT be munmapped:
    * destroy marks the entry `zombie` instead and the last unpin
    * completes the free.  Both fields are guarded by resource_mutex. */
   uint32_t pin_count;
   bool zombie;
};

/* Maximum CPU-signaled D3D11 fences tracked per context. */
#define NPT_FENCE11_MAX 64

/* Track the context decoder and one decoder per ring thread. */
#define NPT_CONTEXT_DECODERS_MAX 32
#define NPT_FENCE11_HELD_MAX 8
#define NPT_FENCE11_RETRY_NS (250ull * 1000 * 1000)

/* Keep a host reference to each CPU-signaled D3D11 fence. Track the highest
 * successful signal in raised and the highest decoded wait in waited. Each
 * pending wait has its own deadline measured from decode time.
 *
 * On S_FALSE, retry the target in short_of at retry_ns. A forgotten fence has
 * no guest registration but still needs a pending signal. */
struct npt_fence11 {
   void *fence;
   void *identity;
   uint64_t raised;
   uint64_t waited;
   uint64_t short_of;
   uint64_t retry_ns;
   bool forgotten;
   uint32_t held_count;
   struct {
      uint64_t value;
      uint64_t since_ns;
   } held[NPT_FENCE11_HELD_MAX];
};

struct npt_context {
   uint32_t ctx_id;

   /* Caller-supplied tag for log lines (typically the guest process
    * name).  May be NULL. */
   char *debug_name;

   /* True when this context runs on a virgl_render_server worker
    * thread; false in the default worker-process mode. */
   bool on_worker_thread;

   npt_renderer_retire_fence_callback_type retire_fence;

   mtx_t ring_mutex;
   struct list_head rings;
   /* Broadcast under ring_mutex whenever a ring joins or leaves `rings`,
    * so a decoder that needs a ring the guest has named but the context
    * path has not registered yet can wait for it. */
   cnd_t ring_cond;
   /* Ids of rings removed by DESTROY_RING, under ring_mutex: a named ring
    * that is neither listed nor here is one the guest created and the
    * context path is still about to register. */
   uint64_t *destroyed_ring_ids;
   uint32_t destroyed_ring_count;
   uint32_t destroyed_ring_cap;
   /* Set under ring_mutex, with ring_cond broadcast, before the context's
    * rings stop: no ring lookup waits any more. */
   bool rings_closing;
   /* Set once a second ring registers: the guest runs a multi-ring model. */
   atomic_bool multi_ring;
   /* Suppress repeated blit failures on this context. */
   atomic_bool ext_blt_refusal_logged;

   /* CPU-signaled D3D11 fences protected by fence11_mutex. */
   mtx_t fence11_mutex;
   cnd_t fence11_cond;
   struct npt_fence11 fence11[NPT_FENCE11_MAX];
   uint32_t fence11_count;
   atomic_uint fence11_count_seen; /* fence11_count, read without the lock */
   bool fence11_closed;
   bool fence11_timer_started;
   thrd_t fence11_timer;
   uint64_t fence11_hold_max_ns;
   bool fence11_hold_logged;
   bool fence11_refusal_logged;
   atomic_bool fence11_fail_logged;

   /* Watchdog-reporter thread, lazily started by CREATE_RING.  OR-sets
    * NPT_RING_STATUS_ALIVE_BIT on every monitored ring at a period
    * equal to the smallest monitor_report_period_us requested across
    * all rings. */
   struct {
      mtx_t mutex;
      cnd_t cond;
      thrd_t thread;
      atomic_bool started;
      atomic_uint report_period_us;
   } ring_monitor;

   /* Single-waiter park lot: block until ring->id reaches a target
    * seqno.  Ring thread signals on progress and on fatal teardown.
    *
    * .id is atomic so the per-command on_ring_seqno_update can fast-
    * path via lockless load when no waiter is installed (the steady-
    * state case).  Writes to .id always happen under the mutex; the
    * atomic just lets the producer poll without contending for it. */
   struct {
      mtx_t mutex;
      cnd_t cond;
      _Atomic uint64_t id;
      uint32_t seqno;
   } wait_ring;

   mtx_t resource_mutex;
   struct hash_table *resource_table;

   /* Active sync maps, keyed (resource_id, subresource); see
    * npt_sync_map_entry.  Touched only from the ring thread. */
   struct {
      struct npt_sync_map_entry *entries;
      uint32_t count;
      uint32_t cap;
   } sync_maps;

   /* Object handle table.  Maps the guest-minted object_id to the host
    * COM pointer and npt_object_type, so handle lookup can reject ids
    * the guest never obtained from Create* / QI.  identity_table maps
    * a host object (its IUnknown) to every id registered for it, so a
    * canonical getter answers an id the guest already holds.  Both
    * drained by COM_RELEASE and context_destroy. */
   mtx_t object_mutex;
   struct hash_table *object_table;
   struct hash_table *identity_table;
   /* Ring threads blocked in a lookup on an id another ring has yet to
    * register; registration broadcasts when nonzero.  Both under
    * object_mutex. */
   cnd_t object_cond;
   uint32_t object_waiters;
   /* Creates that run off the ring thread (npt_context_create_async):
    * the jobs no thread has picked up yet, oldest first, and the
    * workers that run them, started on first use.  All under
    * object_mutex. */
   struct {
      struct list_head queue;
      cnd_t cond;
      thrd_t threads[NPT_ASYNC_CREATE_THREADS];
      uint32_t thread_count;
      bool stop;
   } async_create;

   /* COM_RELEASEs decoded while another ring still had published-but-
    * undecoded bytes; each waits, through a watch on every such ring,
    * for those rings to pass the decode positions snapshotted at decode
    * time, and runs on the ring thread that settles its last watch. */
   mtx_t deferred_mutex;
   struct list_head deferred_releases;
   /* Defer final releases until all commands active at removal have
    * completed. */
   struct list_head retires;
   atomic_bool retire_pending;
   struct npt_cs_decoder *decoders[NPT_CONTEXT_DECODERS_MAX];
   uint32_t decoder_count;
   /* One generation per decoder lookup-cache slot (npt_cs.h), bumped
    * (release) when an id hashing to that slot leaves the table or
    * changes type; a cache entry is valid only while its slot's
    * generation still equals the one it was filled under (acquire).
    * Per slot so that one id leaving the table invalidates one entry
    * per decoder, not every decoder's whole cache.  Registration of a
    * NEW id never bumps: a cache can only hold ids that were present,
    * and a fresh id is a miss until first looked up. */
   _Atomic uint64_t object_gen[NPT_CS_LOOKUP_CACHE_SIZE];

   mtx_t pending_blob_mutex;
   struct hash_table *pending_blob_table;  /* blob_id -> npt_pending_blob */

   /* CPU descriptor address ranges owned by this context. */
   struct npt_descriptor_heaps descriptor_heaps;

   /* Shmem-imported D3D12 heaps: heap guest id -> backing SHM
    * npt_resource, consulted on COM_RELEASE to drop that resource's
    * import pin. */
   mtx_t heap_import_mutex;
   struct hash_table *heap_import_table;

   /* Indexed by guest-supplied ring_idx; entry 0 is unused (ring_idx
    * 0 means "retire on CPU timeline").  Lazily populated when the
    * first fence on a given ring_idx arrives.
    *
    * Partition:
    *   0                          : CPU timeline
    *   [1, NPT_EVENT_RING_BASE)   : reserved
    *   [NPT_EVENT_RING_BASE, end) : Win32 event proxies */
   mtx_t sync_queues_mutex;
   struct npt_queue *sync_queues[NPT_MAX_TIMELINES];

   /* Pending entries in arrival order for timelines below
    * NPT_EVENT_RING_BASE. */
   mtx_t timeline_mutex;
   struct list_head timelines[NPT_EVENT_RING_BASE];
   uint32_t timeline_entries[NPT_EVENT_RING_BASE];

   /* Per-ring gate events for D3D12 monitored-fence gates, kept alive
    * until context teardown so the host D3D library's asynchronous
    * completion fires always land on a live object of the right ring.
    * Guarded by event_mutex. */
   struct npt_event_fd gate_ring[64];

   /* Win32 event HANDLE emulation: each proxy owns an eventfd handed
    * to the host D3D library as the HANDLE.  event_pending_arms
    * carries (ring_idx, dup_fd) triples; the next matching
    * submit_fence pops one and feeds dup_fd to the sync-queue worker. */
   mtx_t                 event_mutex;
   struct hash_table    *event_proxies;
   struct list_head      event_pending_arms;
   /* Fences that arrived before their ARM_EVENT_FENCE was decoded: the
    * Windows KMD delivers the fence on the virtio control queue while
    * the ARM sits in the npt event ring, so either can win.  Parked here
    * under event_mutex and paired when the ARM lands -- retiring on the
    * miss would complete the guest's wait before the GPU work ran, and
    * leave the arm to mispair with the ring's next fence. */
   struct list_head      event_pending_fences;

   /* Per-object shmem slots (queries, fences, ...) the dispatch
    * thread writes when host state advances, so the guest reads
    * results locally instead of round-tripping.  See npt_feedback. */
   struct npt_feedback_state feedback;

   bool cs_fatal_error;
   struct npt_cs_encoder encoder;
   struct npt_cs_decoder decoder;

   /* dispatch.data = ctx; override functions recover the outer
    * struct via npt_context_from_dispatch. */
   struct npt_dispatch_context dispatch;

   struct list_head head;
};

struct npt_context *
npt_context_create(uint32_t ctx_id,
                   npt_renderer_retire_fence_callback_type retire_fence,
                   size_t debug_len,
                   const char *debug_name);

void
npt_context_destroy(struct npt_context *ctx);

bool
npt_context_submit_cmd(struct npt_context *ctx, const void *buffer, size_t size);

/* Enter before a command or batch and leave after it. Nested calls share the
 * outer interval. */
void
npt_context_decoder_enter(struct npt_cs_decoder *dec);
void
npt_context_decoder_leave(struct npt_context *ctx, struct npt_cs_decoder *dec);

/* Register the context decoder and each ring decoder for the entire command
 * processing lifetime. Object retirement waits for these decoders. Return
 * false at NPT_CONTEXT_DECODERS_MAX. */
bool
npt_context_decoder_register(struct npt_context *ctx,
                             struct npt_cs_decoder *dec);
void
npt_context_decoder_unregister(struct npt_context *ctx,
                               struct npt_cs_decoder *dec);

/* Peek one command header, route to transport dispatch (group 0) or
 * the generated protocol dispatcher otherwise.  Shared by context and
 * ring submit_cmd loops.  Returns false on group-0 with no handler
 * (decoder left fatal); otherwise true (caller checks get_fatal). */
bool
npt_context_dispatch_one_command(struct npt_context *ctx,
                                 struct npt_dispatch_context *dispatch,
                                 struct npt_cs_decoder *dec,
                                 struct npt_cs_encoder *enc);

/* ring_idx 0 retires immediately on the CPU timeline; event rings
 * (>= NPT_EVENT_RING_BASE) wait on the pending ARM_EVENT_FENCE's
 * proxy eventfd via a per-ring npt_queue worker. */
bool
npt_context_submit_fence(struct npt_context *ctx,
                         uint32_t ring_idx,
                         uint64_t fence_id);

/* Route a paired (arm wait fd, fence) to the ring's sync queue, taking
 * ownership of the fd. */
struct npt_event_paired;
bool
npt_context_pair_event_fence(struct npt_context *ctx,
                             uint32_t ring_idx, uint64_t fence_id,
                             const struct npt_event_paired *paired);

bool
npt_context_create_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            uint64_t blob_id,
                            uint64_t blob_size,
                            uint32_t blob_flags,
                            struct virgl_context_blob *out_blob);

bool
npt_context_import_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            enum virgl_resource_fd_type fd_type,
                            int fd,
                            uint64_t size);

void
npt_context_destroy_resource(struct npt_context *ctx, uint32_t res_id);

/* Free a resource already detached from resource_table, completing a
 * munmap that was deferred while it was pinned. */
void
npt_context_free_detached_resource(struct npt_resource *res);

/* Look up an SHM resource with a mapping and pin it inside one
 * resource_mutex section, so a concurrent destroy cannot free it between
 * the lookup and the pin.  NULL if absent or not mapped SHM.  Balanced by
 * npt_context_unpin_resource. */
struct npt_resource *
npt_context_pin_shm_resource(struct npt_context *ctx, uint32_t res_id);

/* A ring submission's place on its timeline (ring_idx in
 * [1, NPT_EVENT_RING_BASE)), taken when the submission is decoded; NULL
 * when it cannot be had.  The next fence of the timeline is retired only
 * once it is done. */
struct npt_timeline_entry;
struct npt_timeline_entry *
npt_context_timeline_add(struct npt_context *ctx, uint32_t ring_idx);

/* Retire eligible fences after execution or cancellation. */
void
npt_context_timeline_done(struct npt_context *ctx, uint32_t ring_idx,
                          struct npt_timeline_entry *entry);

/* Drop one pin, completing the free of a resource destroyed while
 * pinned. */
void
npt_context_unpin_resource(struct npt_context *ctx, struct npt_resource *res);

static inline struct npt_resource *
npt_context_get_resource(struct npt_context *ctx, uint32_t res_id)
{
   mtx_lock(&ctx->resource_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->resource_table, &res_id);
   mtx_unlock(&ctx->resource_mutex);

   return likely(entry) ? entry->data : NULL;
}

/* Takes ownership of the fd. */
bool
npt_context_register_pending_blob(struct npt_context *ctx,
                                  uint64_t blob_id,
                                  enum virgl_resource_fd_type fd_type,
                                  int fd,
                                  uint64_t size,
                                  uint32_t virgl_format);

struct npt_cmd_com_release_wait;

/* COM_RELEASE.  Runs the release now when every ring named in `wait`
 * has already decoded past its position; otherwise defers it until they
 * have, so a use of the object still in flight on another ring is
 * decoded before the host object goes.  The positions come from the
 * guest (see struct npt_cmd_com_release). */
void
npt_context_release_object_ordered(struct npt_context *ctx,
                                   uint64_t guest_id,
                                   const struct npt_cmd_com_release_wait *wait,
                                   uint32_t count);

/* One of a deferred release's watches was settled; runs the release
 * once the last one is. */
struct npt_deferred_release;
void
npt_context_deferred_release_settle(struct npt_context *ctx,
                                    struct npt_deferred_release *d);

/* Wake any wait_ring waiter on \p ring_id whose target seqno is
 * reached.  Called after each dispatched command. */
void
npt_context_on_ring_seqno_update(struct npt_context *ctx,
                                 uint64_t ring_id,
                                 uint32_t ring_seqno);

/* Tell every ring thread of this context that a feedback poll is owed,
 * so an entry armed off the ring thread can never be left unpolled.
 * Must NOT be called holding the feedback state lock (it takes
 * ring->mutex, which the poll path nests the other way round). */
void
npt_context_notify_rings_feedback(struct npt_context *ctx);

/* Mark every ring fatal, wake ring waiters and retire event fences whose arm
 * commands can no longer run. */
void
npt_context_on_ring_fatal(struct npt_context *ctx);

/* Publish FATAL on all rings before reporting completion to the guest. */
void
npt_context_set_rings_fatal(struct npt_context *ctx);

/* Idempotent.  Tightens the reporting rate when called with a shorter
 * period than the current one.  Returns false if the thread can't start. */
bool
npt_context_ring_monitor_init(struct npt_context *ctx,
                              uint32_t report_period_us);

/* Block until ring->id advances past ring_seqno or the context goes
 * fatal.  Returns false on cnd_wait failure; true on normal progress
 * AND on fatal-observed exit. */
struct npt_ring;
bool
npt_context_wait_ring_seqno(struct npt_context *ctx,
                            struct npt_ring *ring,
                            uint32_t ring_seqno);

/* Idle-path probe.  True (and writes *out_seqno) when the context is
 * currently waiting on ring_id; used by the ring thread to detect a
 * driver-supplied seqno the ring can never reach. */
bool
npt_context_get_wait_ring_seqno(struct npt_context *ctx,
                                uint64_t ring_id,
                                uint32_t *out_seqno);

static inline struct npt_context *
npt_context_from_dispatch(struct npt_dispatch_context *dispatch)
{
   return dispatch->data;
}

/* Object handle table.  Without it a compromised guest could pass an
 * arbitrary uint64_t and have the host deref it as a COM pointer. */

/* Register a new object under the id the guest minted for it (a
 * Create's output).  Safe with obj == NULL or type == 0.  Re-register
 * with the same type is a no-op; type upgrade (parent -> child) is
 * allowed; unrelated types log and keep the existing entry. */
void
npt_context_register_object(struct npt_context *ctx,
                            uint64_t id,
                            void *obj,
                            npt_object_type type);

struct npt_wire_object_ref;

/* Register the object a canonical method returned (a getter or
 * QueryInterface whose result may be an object this context already
 * knows).  When the object is already registered under an id whose type
 * is in `type`'s interface family, or derives from `type`, that id is
 * answered -- the most derived such id, the primary on a tie -- and
 * counted as one more registration of it, the guest-minted `id`
 * staying unused; otherwise `obj` is registered under `id` as another
 * view of the object.  `ref` receives the id the slot is registered
 * under, the object's primary id and that id's type; zero for a NULL
 * obj.  The host-library ref `obj` carries is kept either way, and one
 * COM_RELEASE of the answered id drops it. */
void
npt_context_register_canonical_object(struct npt_context *ctx,
                                      uint64_t id,
                                      void *obj,
                                      npt_object_type type,
                                      struct npt_wire_object_ref *ref);

/* A Create whose host call failed leaves its guest-minted id with no
 * object.  Record that, so a ring waiting for the id to appear is
 * answered (with a miss) instead of waiting out its timeout; the
 * guest's eventual COM_RELEASE of the id drops the record. */
void
npt_context_register_failed_object(struct npt_context *ctx, uint64_t id);

void
npt_context_unregister_object(struct npt_context *ctx, uint64_t id);

/* Use IUnknown to compare COM identity across interfaces. */
void *
npt_context_object_identity(void *obj);

/* A Create the ring thread hands to a worker.  The job owns copies of
 * everything its arguments point at; `run` makes the object (NULL on
 * failure) and `destroy` frees the job, run or not. */
struct npt_async_create {
   struct list_head head;
   uint64_t guest_id;
   npt_object_type type;
   /* Picked up by a worker or a waiting lookup.  Under object_mutex. */
   bool started;
   void *(*run)(struct npt_async_create *job);
   void (*destroy)(struct npt_async_create *job);
};

/* Register job->guest_id as pending and queue the job.  Until it has
 * run, a lookup of the id waits for it -- or runs it on the spot when no
 * worker has started it -- so later commands see the object exactly as
 * if the Create had run inline.  False (job untouched) when the id is
 * already registered or no worker can start; the caller then creates
 * inline. */
bool
npt_context_create_async(struct npt_context *ctx,
                         struct npt_async_create *job);

/* Whether the registered object is compatible with `want`, with none of
 * npt_context_lookup_object's miss diagnostics: an id of another type is
 * an expected answer here, not a violation. */
bool
npt_context_object_is(struct npt_context *ctx, uint64_t id,
                      npt_object_type want);

/* A failed asynchronous Create can leave the guest holding an ID without a
 * host object. */
bool
npt_context_object_failed(struct npt_context *ctx, uint64_t id);

/* npt_context_try_lookup_object without a decoder: the object `id` names,
 * for a raw call into the vtable of `want`, or NULL with nothing recorded
 * or logged. */
void *
npt_context_lookup_object_as(struct npt_context *ctx, uint64_t id,
                             npt_object_type want);

/* Try the requested interfaces in order and return the matching index in
 * *which. A single lookup waits for a pending Create at most once. */
void *
npt_context_lookup_object_as_any(struct npt_context *ctx, uint64_t id,
                                 const npt_object_type *want, unsigned n,
                                 unsigned *which);

/* Return an interface pointer suitable for calls through the expected vtable.
 */
void *
npt_context_lookup_object(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t id,
                          npt_object_type expected);

/* The same, with a miss (no such id, or one of another type) left to the
 * caller: NULL and the decoder as it was. */
void *
npt_context_try_lookup_object(struct npt_context *ctx,
                              struct npt_cs_decoder *dec,
                              uint64_t id,
                              npt_object_type expected);

/* npt_context_lookup_object for an id which may name any of `n`
 * interfaces: the pointer for the first of `expected` the object can be
 * called as, and its index in *which.  One lookup, so an id whose create
 * is pending is waited for once whatever `n`. */
void *
npt_context_lookup_object_any(struct npt_context *ctx,
                              struct npt_cs_decoder *dec,
                              uint64_t id,
                              const npt_object_type *expected,
                              unsigned n,
                              unsigned *which);

/* COM_RELEASE coordination: drop one registration of the id and the
 * host-library ref it holds via IUnknown::Release; on the last one also
 * drop the feedback entry (if any) and unmap the object_table entry
 * first.  Stray RELEASE on an unregistered id is silent. */
void
npt_context_release_object(struct npt_context *ctx, uint64_t guest_id);

/* Return a referenced interface and its COM identity in *identity. Resolve
 * other IDs for the same object and wait for a pending Create if necessary.
 * The caller releases the result with npt_com_release. Return NULL if no
 * compatible interface exists. */
void *
npt_context_hold_object_as(struct npt_context *ctx, uint64_t id,
                           npt_object_type want, void **identity);

/* Check whether the guest still holds any registration for this COM identity.
 */
bool
npt_context_identity_registered(struct npt_context *ctx, void *identity);

/* Signal a D3D11 fence from the CPU or probe support with value zero. Return
 * NPT_E_NOTIMPL for unavailable signaling, NPT_E_OUTOFMEMORY at the tracking
 * limit, NPT_E_INVALIDARG for a non-fence ID and NPT_E_FAIL on backend
 * failure. */
HRESULT
npt_fence11_signal(struct npt_context *ctx, uint64_t fence_id, uint64_t value);

/* Record the wait before calling the backend so the timeout covers a blocking
 * Wait. */
void
npt_fence11_note_wait(struct npt_context *ctx, void *fence, uint64_t value);
void
npt_fence11_after_wait(struct npt_context *ctx, void *fence, uint64_t value);

/* On the last guest release, signal the highest pending wait and retain the
 * fence until that signal completes. Leave it alone if the guest registered
 * the same identity again. */
void
npt_fence11_forget(struct npt_context *ctx, void *identity);

/* Retry incomplete signals and release expired waits. */
uint64_t
npt_fence11_check(struct npt_context *ctx, uint64_t now_ns, void **drop,
                  uint32_t *ndrop);

/* Backend-specific maximum wait before releasing queued work. */
uint64_t
npt_fence11_hold_max_ns(void);

/* At context failure or shutdown, stop accepting fences and signal all
 * pending waits before stopping the rings. Stop the timer and drop references
 * once all rings are gone. */
bool
npt_fence11_init(struct npt_context *ctx);
void
npt_fence11_close(struct npt_context *ctx);
void
npt_fence11_fini(struct npt_context *ctx);

/* COM_QUERY_INTERFACE: resolve src_guest_id, call QI for riid, and on
 * success register the returned interface canonically (see
 * npt_context_register_canonical_object), new_guest_id being the id it
 * takes when the object is new to this context; `ref` names the id it
 * is registered under.  Returns the host HRESULT (or NPT_E_NOINTERFACE
 * if src_guest_id is not registered). */
HRESULT
npt_context_query_interface(struct npt_context *ctx,
                            uint64_t src_guest_id,
                            const GUID *riid,
                            uint64_t new_guest_id,
                            struct npt_wire_object_ref *ref);

#endif /* NPT_CONTEXT_H */
