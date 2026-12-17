/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Transport (group 0) command numbers and structs.  Group 0 is not
 * covered by the protocol generator; the wire format reuses
 * npt_command_header and bodies are cast-directly C structs.
 *
 * Hand-written and shipped verbatim beside the generated headers, so the
 * guest and the host compile the same definitions.
 *
 * cmd_type layout for group 0: bits 23:16 = subgroup id, bits 15:0 =
 * method id within the subgroup. */

#ifndef NPT_PROTOCOL_TRANSPORT_H
#define NPT_PROTOCOL_TRANSPORT_H

#include "npt_protocol_defs.h"

#define NPT_TRANSPORT_GROUP 0u

/* Subgroup ids -- bits 23:16 of cmd_type. */
#define NPT_TRANSPORT_SUBGROUP_CORE     0u  /* reply-stream setup           */
#define NPT_TRANSPORT_SUBGROUP_RING     1u  /* ring lifecycle + sync        */
#define NPT_TRANSPORT_SUBGROUP_COM      2u  /* IUnknown lifetime + QI       */
#define NPT_TRANSPORT_SUBGROUP_RESOURCE 3u  /* Map/Unmap/Update/cmd-stream  */
#define NPT_TRANSPORT_SUBGROUP_SHARED   4u  /* shared / presentable textures*/
#define NPT_TRANSPORT_SUBGROUP_EVENT    5u  /* Win32 event bridge           */
#define NPT_TRANSPORT_SUBGROUP_FEEDBACK 6u  /* shmem feedback (query, fence)*/

#define NPT_TRANSPORT_CMD_TYPE(subgroup, method) \
   NPT_CMD_TYPE_TOPLEVEL(NPT_TRANSPORT_GROUP, \
      (((uint32_t)(subgroup) & 0xFFu) << 16) | \
      ((uint32_t)(method) & 0xFFFFu))

static inline uint32_t
npt_transport_subgroup(const struct npt_command_header *hdr)
{
   return (hdr->cmd_type >> 16) & 0xFFu;
}

static inline uint32_t
npt_transport_method(const struct npt_command_header *hdr)
{
   return hdr->cmd_type & 0xFFFFu;
}

/* ====================================================================== */
/* CORE                                                                   */
/* ====================================================================== */

#define NPT_TRANSPORT_CORE_SET_REPLY_STREAM 0u

struct npt_cmd_set_reply_stream {
   struct npt_command_header header;
   uint32_t res_id;
   uint32_t offset;
   uint32_t size;
   uint32_t pad;
};

/* ====================================================================== */
/* RING                                                                   */
/* ====================================================================== */

#define NPT_TRANSPORT_RING_CREATE          0u
#define NPT_TRANSPORT_RING_DESTROY         1u
#define NPT_TRANSPORT_RING_NOTIFY          2u
#define NPT_TRANSPORT_RING_WRITE_EXTRA     3u
#define NPT_TRANSPORT_RING_WAIT_SEQNO      4u
#define NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO 5u
#define NPT_TRANSPORT_RING_WAIT_VQ_SEQNO   6u
#define NPT_TRANSPORT_RING_WAIT_PEER       7u
#define NPT_TRANSPORT_RING_SUBMIT          8u

/* Virtio timelines (ring_idx values) every Neptune context is created
 * with.  0 is the CPU timeline; Win32 event fences use the upper half,
 * from NPT_EVENT_RING_BASE.  Both ends size their per-timeline state from
 * these, so they cannot disagree on the split. */
#define NPT_MAX_TIMELINES   64u
#define NPT_EVENT_RING_BASE (NPT_MAX_TIMELINES / 2)

/* Ring status bits (host writes, guest reads).  ALIVE is OR-set by
 * the ring-monitor thread on opted-in rings; the guest watchdog
 * clears and re-checks to detect a wedged host. */
#define NPT_RING_STATUS_IDLE_BIT  (1u << 0)
#define NPT_RING_STATUS_FATAL_BIT (1u << 1)
#define NPT_RING_STATUS_ALIVE_BIT (1u << 2)
/* Bits 8..31 hold a heartbeat counter.  The host ticks it once when it
 * creates a ring with a monitor and the ring-monitor thread ticks it on
 * every report period after that, so the guest can tell a host worker
 * that is gone from one that has not reported yet: a counter that stands
 * still for several periods, zero included, is a dead worker.  Watching
 * the counter needs no read-modify-write on write-combining memory,
 * which faults under ARM and the x86 translators. */
#define NPT_RING_STATUS_HEARTBEAT_SHIFT 8u
#define NPT_RING_STATUS_HEARTBEAT_ONE   (1u << NPT_RING_STATUS_HEARTBEAT_SHIFT)

/* The host back end's workaround flags (NPT_WA_*), which the host writes
 * into the ring blob at npt_cmd_create_ring.workaround_offset and
 * publishes with its capset (NPT_CAPSET_D3D_WORKAROUND_FLAGS).  Each bit
 * names something the guest does on top of plain translation, only when
 * the bit is set, because the loaded back end is not fully compatible
 * there.  A workaround is only something a perfectly compatible host
 * could leave clear and still get a correct result: a patch the guest
 * needs for correctness on every host is not one, and is done
 * unconditionally.  The host decides which bits its back ends get.  The
 * two ends move in lockstep, so a bit's meaning changes with both, with
 * no compatibility path.
 *
 * Bits 6 and 7 change what the guest reports rather than what it
 * translates.  LIFT_MSAA_FAMILY: the render-target members of a typeless
 * family report the family's highest multisample quality, where the back
 * end's own answers split the family (Metal has no multisampled integer
 * target).  CONSERVATIVE_RASTER_TIER1_LABEL: a D3D12 device offered at
 * 12_1 reports conservative rasterization tier 1 where the back end has
 * none; a pipeline which enables it then fails at create.
 *
 * NPT_WA_FLAGS_PRESENT is not a workaround bit: it marks the ring's word
 * as written by the host, and is not part of the flags the back end
 * reports. */
#define NPT_WA_FLAGS_PRESENT                     (1u << 31) /* host wrote the word */
#define NPT_WA_WIDEN_SCALAR_VS_INPUT_MASK        (1u << 0)  /* scalar .x IA VS input -> .xy */
#define NPT_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT  (1u << 1)  /* VS ISGN comp type from bound format */
#define NPT_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT  (1u << 2)  /* dcl_input_ps noperspective -> linear */
#define NPT_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR  (1u << 3)  /* PS vCoverage = the forced count's mask */
#define NPT_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS    (1u << 4)  /* sample mask ignored with no target bound */
#define NPT_WA_STREAM_OUTPUT_GAPS                (1u << 5)  /* SO decl gaps refused; SO without a GS dropped */
#define NPT_WA_LIFT_MSAA_FAMILY                  (1u << 6)  /* typeless family's targets: the family's best MSAA quality */
#define NPT_WA_CONSERVATIVE_RASTER_TIER1_LABEL   (1u << 7)  /* D3D12 conservative raster tier 1, for the 12_1 label */

struct npt_cmd_create_ring {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t res_id;
   uint32_t head_offset;
   uint32_t tail_offset;
   uint32_t status_offset;
   uint32_t buffer_offset;
   uint32_t buffer_size;
   uint32_t extra_offset;
   uint32_t extra_size;
   uint64_t idle_timeout;
   /* 0 = no monitor; nonzero starts (or tightens) a per-context
    * thread that OR-sets ALIVE every period_us. */
   uint32_t monitor_report_period_us;
   /* 0 = inherited priority; nonzero asks for setpriority()
    * (best-effort, may fail without CAP_SYS_NICE). */
   uint32_t priority_valid;
   int32_t  priority;
   /* Guest-chosen byte offset within the ring blob at which the host writes the
    * workaround-flags word (NPT_WA_*, ORed with NPT_WA_FLAGS_PRESENT); 0 = the
    * guest does not want them. */
   uint32_t workaround_offset;
};

struct npt_cmd_destroy_ring {
   struct npt_command_header header;
   uint64_t ring_id;
};

struct npt_cmd_notify_ring {
   struct npt_command_header header;
   uint64_t ring_id;
};

struct npt_cmd_write_ring_extra {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t offset;
   uint32_t value;
};

/* Slow-path ring-seqno wait, after the guest's shmem-head spin
 * check misses.  Must dispatch from context, not the ring itself
 * (host rejects ring-origin to prevent self-wait deadlock). */
struct npt_cmd_wait_ring_seqno {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t pad;
};

/* Ring -> ring ordering edge.  Ring-origin only: the decoding ring
 * blocks until ring_id's published decode position (its head) reaches
 * seqno, then continues.  The guest emits it only for a seqno that was
 * already published on ring_id (its tail) when the edge was written,
 * which is what keeps every such wait satisfiable and the edge graph
 * acyclic: an edge can only point at bytes that were written before
 * it.  ring_id == the decoding ring is a guest bug (self-wait). */
struct npt_cmd_wait_peer_ring {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t pad;
};

/* Context → ring ordering primitive.  A submit_cmd-originated
 * command and a ring-originated command run on different host
 * threads, so "C_ring observes C_submit's effect" needs explicit
 * synchronisation:
 *
 *   After C_submit (context):
 *      seqno = ++counter;
 *      submit_cmd(SUBMIT_VQ_SEQNO{ring, seqno});
 *   Before C_ring (ring):
 *      ring_submit(WAIT_VQ_SEQNO{ring, seqno});
 *      ring_submit(C_ring);
 *
 * SUBMIT is context-only, WAIT is ring-only. */
struct npt_cmd_submit_virtqueue_seqno {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t pad;
};

struct npt_cmd_wait_virtqueue_seqno {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t pad;
};

/* A submission of a ring's stream, with a completion the guest's kernel
 * can wait for.  Context-only: it arrives with a fence on timeline
 * `ring_idx`, as a command of the guest's kernel driver does.
 *
 * It wakes the ring.  When the ring's head is at or past `seqno` -- the
 * host has run everything the guest had recorded when it submitted -- the
 * ring's own thread runs the command which comes with it, if there is
 * one, with the reply window as its reply stream, and then retires the
 * next fence of `ring_idx`.  So a command submitted this way runs in the
 * ring's order, on the ring's thread, and the submission is complete when
 * the command has run; one without a command is complete when the ring
 * has got as far as `seqno`.
 *
 * The command: `cmd_size` bytes which follow this structure when
 * `res_id` is 0, or `cmd_size` bytes at `cmd_offset` of resource `res_id`
 * otherwise; none when `cmd_size` is 0.  The reply window: `reply_size`
 * bytes at `reply_offset` of `reply_res_id`, none when `reply_size` is 0.
 *
 * A fence of a timeline covers every submission which arrived before it
 * on that timeline, however many: it is retired once they are all
 * complete.  The fences of a timeline are retired strictly in the order
 * they arrive: a host may merge fences, and a later one retired first
 * would complete an earlier one with it.  The timelines a guest's driver
 * uses are the two below; a submission's command is decoded where the
 * ring's own stream is, so it cannot itself execute a command stream from
 * a resource.  A submission the host cannot take -- its ring is stopped,
 * or holds as many as the host keeps -- makes the context fatal, as a
 * malformed one does: its command does not run and its window is not
 * written.  A host says it takes the command in its capset
 * (VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_RING_SUBMIT). */
#define NPT_RING_TIMELINE_SYNC  1u  /* complete: the command has run        */
#define NPT_RING_TIMELINE_ASYNC 2u  /* complete: the ring got to the position */

struct npt_cmd_submit_ring {
   struct npt_command_header header;
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t ring_idx;
   uint32_t res_id;
   uint32_t cmd_offset;
   uint32_t cmd_size;
   uint32_t reply_res_id;
   uint32_t reply_offset;
   uint32_t reply_size;
};

/* The most bytes of command a submission carries inline (res_id 0); a
 * larger command goes in a resource.  A host refuses an inline one above
 * it as malformed. */
#define NPT_RING_SUBMIT_INLINE_MAX 4096u

/* ====================================================================== */
/* COM                                                                    */
/* ====================================================================== */

#define NPT_TRANSPORT_COM_RELEASE         0u
#define NPT_TRANSPORT_COM_QUERY_INTERFACE 1u

/* Sent when the guest wrapper refcount hits zero.  object_id lives in
 * header.object_id.  The payload names, for every OTHER ring of the
 * device, the position that ring had published when the release was
 * sent: uses of the object still undecoded on those rings sit at or
 * below it, and the host runs the release only once each ring has
 * decoded past its entry.  The guest supplies these because it reads
 * its own ring tails exactly, whereas the host sees them through its
 * cache with a lag.  Entries for a ring the host no longer has are
 * satisfied.  count is derived from cmd_size. */
struct npt_cmd_com_release_wait {
   uint64_t ring_id;
   uint32_t seqno;
   uint32_t pad;
};

struct npt_cmd_com_release {
   struct npt_command_header header;
   /* Followed by (cmd_size - sizeof(header)) / sizeof(struct
    * npt_cmd_com_release_wait) entries. */
};

/* Synchronous: the caller branches on E_NOINTERFACE to decide
 * whether the wrapper stays live.  Guest pre-allocates `guest_id`;
 * on success the host registers the returned interface under it. */
struct npt_cmd_com_query_interface {
   struct npt_command_header header;
   /* header.object_id = source object's guest id */
   GUID iid;
   uint64_t guest_id;
};

struct npt_cmd_com_query_interface_reply {
   struct npt_reply_header header;
   /* The id the interface is registered under (guest_id when the
    * object was new to this context, else the id already held for it),
    * the object's primary registration and its type; zero unless
    * cmd_return is S_OK. */
   struct npt_wire_object_ref ref;
};

/* ====================================================================== */
/* RESOURCE                                                               */
/* ====================================================================== */

#define NPT_TRANSPORT_RESOURCE_UPDATE                0u
#define NPT_TRANSPORT_RESOURCE_MAP                   1u
#define NPT_TRANSPORT_RESOURCE_UNMAP                 2u
#define NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM    3u
#define NPT_TRANSPORT_RESOURCE_CREATE_HEAP_FROM_SHMEM 4u
#define NPT_TRANSPORT_RESOURCE_BIND_D3D11_BUFFER_SHMEM 5u
/* map_resource_reply.external_cookie when the Map landed on host memory. */
#define NPT_EXTERNAL_COOKIE_NONE 0xffffffffu

/* UpdateSubresource(1) wire path; also serves D3D11_SUBRESOURCE_DATA
 * pSysMem.  D3D12 WriteToSubresource has identical shape (same box
 * semantics, pitch fields, and payload trailer).  D3D12 dispatcher
 * calls ID3D12Resource::WriteToSubresource directly; D3D11 recovers
 * the device via ID3D11DeviceChild::GetDevice on the resource and
 * the immediate context via ID3D11Device::GetImmediateContext. */
struct npt_cmd_resource_update {
   struct npt_command_header header;
   /* header.object_id = host ID3D11Resource (D3D11) /
    *                    host ID3D12Resource (D3D12) */
   uint32_t subresource;
   uint32_t row_pitch;
   uint32_t depth_pitch;
   uint32_t byte_size;
   /* has_box == 0 ⇒ whole subresource, box_* ignored.  Buffer boxes:
    * top/front=0, bottom/back=1, (left,right) as byte offsets.
    * Texture boxes: standard six-dim. */
   uint32_t has_box;
   uint32_t box_left;
   uint32_t box_top;
   uint32_t box_front;
   uint32_t box_right;
   uint32_t box_bottom;
   uint32_t box_back;
   /* Explicit so the body has no implicit padding before context_id:
    * the host decodes the body apart from the header. */
   uint32_t pad;
   /* 0 = the device's immediate context.  Otherwise the host id of the
    * deferred ID3D11DeviceContext the update is recorded on, so it takes
    * effect when that context's command list executes.  D3D12 sends 0. */
   uint64_t context_id;
   /* followed by `byte_size` bytes of payload */
};

/* API-agnostic; the host dispatch translates to D3D11_MAP / D3D12. */
#define NPT_MAP_ACCESS_READ          0x1u
#define NPT_MAP_ACCESS_WRITE         0x2u
#define NPT_MAP_ACCESS_DISCARD       0x4u
#define NPT_MAP_ACCESS_NO_OVERWRITE  0x8u
#define NPT_MAP_ACCESS_PERSISTENT    0x10u /* D3D12: persistent map */
#define NPT_MAP_ACCESS_NO_GPU_SYNC   0x20u /* D3D12 */

/* Synchronous: the host Map can block on GPU sync; the guest
 * spin-waits on the ring head for the reply.
 * D3D11: context_id = ID3D11DeviceContext*, resource_id = ID3D11Resource*.
 * D3D12: context_id = 0, resource_id = ID3D12Resource*; read_range
 *        carries the D3D12_RANGE (0,0 = full resource). */
/* D3D12 range encoding: (begin == end == NPT_MAP_RANGE_NULL) means a
 * NULL D3D12_RANGE pointer ("may read / wrote everything"); anything
 * else is a literal {Begin, End} pair ({0,0} = empty range). */
#define NPT_MAP_RANGE_NULL (~0ull)

struct npt_cmd_map_resource {
   struct npt_command_header header;
   uint64_t context_id;       /* D3D11: ID3D11DeviceContext*; D3D12: 0 */
   uint64_t resource_id;
   uint32_t subresource;
   uint32_t access_flags;
   uint32_t api_map_flags;    /* D3D11_MAP_FLAG bitmask; D3D12: 0 */
   uint32_t shmem_res_id;
   uint64_t read_range_begin; /* D3D12: pReadRange->Begin (D3D11: ignored) */
   uint64_t read_range_end;
   /* Subresource byte count.  Host clamps memcpy to MIN(byte_size,
    * shmem size) to bound over-reads.  0 = use shmem size. */
   uint64_t byte_size;
   /* Texture-only extent of the mapped subresource in ROWS OF MEMORY
    * (block rows for the compressed formats, luma + chroma rows for
    * the planar ones) and depth slices.  When both are nonzero the
    * host sizes the mapped region as
    *   DepthPitch * (mip_depth - 1) + RowPitch * mip_rows
    * from the pitches D3D returned, clamped to byte_size and to the
    * shmem.  Required because the guest cannot know the backend's
    * pitches before the Map.  Buffer callers leave both 0. */
   uint32_t mip_rows;
   uint32_t mip_depth;
   /* Byte offset of the guest's slot window inside the shmem blob.
    * The map pool sub-allocates many resources from one blob, so a
    * READ prefill must land at the slot, not the blob base (a copy at
    * the base hands the caller garbage AND clobbers whichever
    * resource owns offset 0). */
   uint32_t shmem_offset;
   uint32_t pad;
};

struct npt_cmd_map_resource_reply {
   struct npt_reply_header header;
   /* header.cmd_return = HRESULT from Map */
   uint32_t row_pitch;
   uint32_t depth_pitch;
   uint32_t mapped_size;      /* 0 for persistent */
   /* D3D11: cookie of the guest shmem the Map landed on (bound with
    * RESOURCE_BIND_D3D11_BUFFER_SHMEM), so the guest writes it directly
    * and the UNMAP copies nothing; NPT_EXTERNAL_COOKIE_NONE otherwise. */
   uint32_t external_cookie;
};

/* Synchronous: guest must not submit Draws reading this resource until
 * the host has finished copying and unmapped. */
struct npt_cmd_unmap_resource {
   struct npt_command_header header;
   uint64_t context_id;         /* D3D11: ID3D11DeviceContext*; D3D12: 0 */
   uint64_t resource_id;
   uint32_t subresource;
   uint32_t shmem_res_id;
   uint64_t written_range_begin; /* D3D12 (D3D11: ignored) */
   uint64_t written_range_end;
   uint64_t byte_size;
   /* Nonzero = rename-ring path: host runs a fresh Map + memcpy +
    * Unmap here with no prior MAP_RESOURCE.  Zero = paired with a
    * prior MAP_RESOURCE. */
   uint32_t access_flags;
   /* Byte offset within shmem_res_id; single-region callers leave 0. */
   uint32_t shmem_offset;
};

struct npt_cmd_unmap_resource_reply {
   struct npt_reply_header header;
   /* header.cmd_return = 0 on success */
};

/* Indirect submission: the guest parks an oversized command in a
 * SHM blob and writes only this reference into the ring.
 * Fire-and-forget. */
struct npt_cmd_execute_command_stream {
   struct npt_command_header header;
   uint32_t res_id;
   uint32_t offset;
   uint32_t size;
   uint32_t pad;
};

/* Synchronous.  D3D12 persistently-mapped heap path: import the guest
 * SHM blob window [shmem_offset, shmem_offset + size) as an ID3D12Heap
 * registered under mint_heap_id.  shmem_offset must be page-aligned;
 * size is 64 KiB-aligned by the guest allocator.  heap_type/heap_flags
 * are the app's original values and informational here -- the guest
 * answers GetDesc / GetHeapProperties locally.  Reply: cmd_return =
 * HRESULT. */
struct npt_cmd_create_heap_from_shmem {
   struct npt_command_header header;
   /* header.object_id = guest device id */
   uint64_t mint_heap_id;
   uint32_t shmem_res_id;
   uint32_t shmem_offset;
   uint64_t size;
   uint32_t heap_type;    /* D3D12_HEAP_TYPE (app's) */
   uint32_t heap_flags;   /* D3D12_HEAP_FLAGS (app's) */
};

/* Synchronous.  Make a guest SHM blob the storage of one rename
 * allocation of a DYNAMIC ID3D11Buffer (header.object_id), tagged with
 * cookie; a later Map(WRITE_DISCARD) may rename onto it, and its reply
 * then carries the cookie.  byte_size is the buffer's ByteWidth; the blob
 * must cover it and be a multiple of the host page size.  The backend
 * keeps its own reference to the blob's memory, so the virtio resource
 * may be destroyed before the buffer.  Reply: cmd_return = HRESULT;
 * E_NOTIMPL from a backend without the capability. */
struct npt_cmd_bind_d3d11_buffer_shmem {
   struct npt_command_header header;
   /* header.object_id = guest ID3D11Buffer id */
   uint32_t shmem_res_id;
   uint32_t cookie;
   uint64_t byte_size;
   uint32_t reserved;     /* 0 */
   uint32_t pad;
};

struct npt_cmd_bind_d3d11_buffer_shmem_reply {
   struct npt_reply_header header;
};

struct npt_cmd_create_heap_from_shmem_reply {
   struct npt_reply_header header; /* header.cmd_return = HRESULT */
};

/* ====================================================================== */
/* SHARED                                                                 */
/* ====================================================================== */

/* Shared / presentable textures follow the Venus blob model: the
 * exporter's host texture is exported as a dmabuf and staged as a
 * pending blob under blob_id; the guest KMD claims it with
 * RESOURCE_CREATE_BLOB(HOST3D, blob_id), which binds a VM-global
 * virtio res_id to the dmabuf.  Cross-process consumers reach the
 * same storage by res_id: the guest KMD attaches the resource to the
 * consumer's context (the proxy forwards the fd into that worker) and
 * OPEN_RES imports it on the consumer's device.  fds never cross the
 * wire; texture metadata rides the WDDM allocation private data. */

#define NPT_TRANSPORT_SHARED_EXPORT_BLOB 0u
#define NPT_TRANSPORT_SHARED_OPEN_RES    1u

#define NPT_BLOB_EXPORT_MAX_PLANES 4

/* dmabuf-level export description, written by the host into the
 * exporter's shmem window and round-tripped (via guest-side WDDM
 * private data) into OPEN_RES.  No fd: the fd travels as the blob
 * resource itself. */
struct npt_blob_export_info {
   uint64_t modifier;         /* DRM format modifier of the export */
   uint64_t allocation_size;  /* exporter's memory object size */
   uint32_t plane_count;
   uint32_t texture_layout;   /* D3D11_TEXTURE_LAYOUT */
   struct {
      uint64_t offset;
      uint64_t pitch;
   } planes[NPT_BLOB_EXPORT_MAX_PLANES];
};

/* Synchronous.  Export the shared host texture in header.object_id as
 * a dmabuf and stage it as this context's pending blob under blob_id.
 * The host writes npt_blob_export_info at (data_res_id, data_off).
 * Must complete before the guest KMD's RESOURCE_CREATE_BLOB claims
 * blob_id (the guest orders this by waiting for the reply before
 * creating the WDDM allocation).  Reply: cmd_return = HRESULT. */
struct npt_cmd_shared_export_blob {
   struct npt_command_header header;
   uint64_t blob_id;
   uint32_t data_res_id;
   uint32_t data_off;
};

struct npt_cmd_shared_export_blob_reply {
   struct npt_reply_header header; /* header.cmd_return = HRESULT */
};

/* Synchronous.  Import the shared texture backed by virtio resource
 * res_id on the consumer device in header.object_id and register the
 * imported texture under mint_object_id.  The D3D11 description and
 * export info round-tripped through the exporter's WDDM allocation
 * private data.  The host waits (bounded) for res_id to arrive via
 * the proxy's attach-forwarding, which the guest KMD triggered when
 * the consumer opened the allocation.  Reply: cmd_return = HRESULT. */
struct npt_cmd_shared_open_res {
   struct npt_command_header header;
   uint64_t mint_object_id;
   uint32_t res_id;
   /* D3D11_TEXTURE2D_DESC of the exporter's texture. */
   uint32_t width;
   uint32_t height;
   uint32_t mip_levels;
   uint32_t array_size;
   uint32_t format;           /* DXGI_FORMAT */
   uint32_t sample_count;
   uint32_t usage;            /* D3D11_USAGE */
   uint32_t bind_flags;
   uint32_t cpu_access_flags;
   uint32_t misc_flags;
   /* Explicit pad: 11 uint32 fields follow the uint64 mint_object_id,
    * so export_info (uint64-first) needs 4 bytes to stay 8-aligned
    * without compiler-inserted padding. */
   uint32_t pad;
   struct npt_blob_export_info export_info;
};

struct npt_cmd_shared_open_res_reply {
   struct npt_reply_header header; /* header.cmd_return = HRESULT */
};

/* ====================================================================== */
/* EVENT                                                                  */
/* ====================================================================== */

#define NPT_TRANSPORT_EVENT_REGISTER  0u
#define NPT_TRANSPORT_EVENT_ARM_FENCE 1u
#define NPT_TRANSPORT_EVENT_RELEASE   2u
#define NPT_TRANSPORT_EVENT_GATE_WAIT 3u
#define NPT_TRANSPORT_EVENT_FENCE11_SIGNAL 4u

/* Token = (uintptr_t) of the guest-side HANDLE. */
struct npt_cmd_register_event {
   struct npt_command_header header;
   uint64_t event_token;
};

/* Synchronous: tells the host the next submit_fence on ring_idx
 * should use this token's proxy eventfd as its sync source.  Sync
 * so the guest knows the pending-arm is installed before the
 * matching command submission. */
struct npt_cmd_arm_event_fence {
   struct npt_command_header header;
   uint64_t event_token;
   uint32_t ring_idx;
   uint32_t pad;
};

struct npt_cmd_arm_event_fence_reply {
   struct npt_reply_header header;
};

struct npt_cmd_release_event {
   struct npt_command_header header;
   uint64_t event_token;
};

/* Synchronous: monitored-fence gate wait (D3D12 DDI path).  The host
 * arms SetEventOnCompletion(fence, value) onto ring_idx's gate event and
 * installs the pending arm; the next submit_fence on ring_idx retires
 * only once the fence truly reaches value, re-checked on every wakeup.
 *
 * The gate event is per-ring and persistent rather than per-arm because
 * the host D3D library fires completions asynchronously against a handle
 * it captured at arm time: a single-use event closed at retirement would
 * hand its identity to whatever opens next.  The wakeup object has to
 * outlive any one arm, so correctness comes from the value check and
 * never from which event fired -- which also makes another gate's fire
 * landing here harmless. */
struct npt_cmd_gate_wait {
   struct npt_command_header header;
   uint64_t fence_id; /* npt object id of the (drain) fence */
   uint64_t value;
   uint32_t ring_idx;
   uint32_t pad;
};

struct npt_cmd_gate_wait_reply {
   struct npt_reply_header header;
};

/* Raises the ID3D11Fence header.object_id to `value` from the CPU, as
 * ID3D12Fence::Signal raises a D3D12 fence: what an
 * ID3D11DeviceContext4::Wait holds for that value goes on.  D3D11 has no
 * CPU signal; this is how a guest lets a device's GPU work run behind
 * something only its kernel orders, by carrying the command in a submission
 * the kernel lets through no earlier: a gate's start commands, or a
 * submission of its own, which the host answers as soon as it has run it.
 *
 * A raise is context-only: from a ring it would take effect in the
 * stream's order, not the kernel's, and the context goes fatal.  Value 0
 * raises nothing and may come from a ring: it asks.  With
 * NPT_CMD_FLAG_REPLY the guest learns whether the host can raise the
 * fence: S_OK, or E_NOTIMPL for a back end without a CPU signal for its
 * D3D11 fences.  A guest asks once, before it puts a Wait on the fence,
 * and puts none on a host which cannot.
 *
 * An id that is not an ID3D11Fence makes the context fatal.  A fence
 * never goes down: a value at or below the fence's own does nothing.  The
 * host keeps a bounded number of such fences per context; past that the
 * ask is answered E_OUTOFMEMORY (not fatal) and a raise of a fence it did
 * not keep does nothing.  The guest does not also Signal such a fence on
 * a context.
 *
 * No GPU work stays held behind a fence the guest stops raising: when the
 * guest releases its last reference to it, when the context's rings go
 * fatal and before the context goes, the host raises it to the highest
 * value a Wait on it named (never further: the fence may be shared), and
 * it lets go of work a Wait has held longer than the back end keeps work
 * waiting (Metal ends it with an error), with a log. */
struct npt_cmd_fence11_signal {
   struct npt_command_header header;
   uint64_t value;
};

struct npt_cmd_fence11_signal_reply {
   struct npt_reply_header header; /* header.cmd_return = HRESULT */
};

/* ====================================================================== */
/* FEEDBACK                                                               */
/* ====================================================================== */

#define NPT_TRANSPORT_FEEDBACK_REGISTER_QUERY   0u
#define NPT_TRANSPORT_FEEDBACK_UNREGISTER_QUERY 1u
#define NPT_TRANSPORT_FEEDBACK_REGISTER_FENCE   2u

/* D3D11 query feedback.  Each query/predicate/counter has a 128-byte
 * shmem slot the host writes when a Begin/End cycle's result is
 * ready, so the guest's GetData reads locally instead of
 * round-tripping.
 *
 * No dedicated wire ops: guest's Begin override stamps the slot
 * version and clears the flag locally; host's End dispatch hook
 * tags the entry pending; host's idle-loop polls GetData(NO_FLUSH)
 * and on S_OK writes result + flag=1.  Guest's GetData S_FALSEs on
 * version mismatch or flag==0. */
#define NPT_QUERY_FEEDBACK_SLOT_SIZE     128u
#define NPT_QUERY_FEEDBACK_SLOT_RESULT   120u
#define NPT_QUERY_FEEDBACK_FLAG_READY    1u

struct npt_query_feedback_slot {
   /* Packed (version << 32 | flag): one 64-bit atomic so the guest
    * observes both fields consistently.  version is monotonic per
    * Begin; flag = NPT_QUERY_FEEDBACK_FLAG_READY. */
   _Atomic uint64_t state;
   uint8_t result[NPT_QUERY_FEEDBACK_SLOT_RESULT];
};

struct npt_cmd_register_query_feedback {
   struct npt_command_header header;
   /* header.object_id = guest query id */
   uint32_t fb_res_id;
   uint32_t fb_offset;
   uint32_t query_data_size;
   uint32_t pad;
};

struct npt_cmd_unregister_query_feedback {
   struct npt_command_header header;
   /* header.object_id = guest query id */
};

struct npt_cmd_query_begin {
   struct npt_command_header header;
   uint64_t ctx_id;          /* host ID3D11DeviceContext id */
   uint64_t query_id;        /* host ID3D11Asynchronous id */
   uint32_t version;
   uint32_t pad;
};

struct npt_cmd_query_end {
   struct npt_command_header header;
   uint64_t ctx_id;
   uint64_t query_id;
};

/* Fence feedback (D3D11 + D3D12).  Each registered fence gets a slot the
 * host publishes the latest observed completed value into, so the guest
 * reads it with an acquire load instead of a wire round trip.  The store
 * is a plain snapshot rather than a monotonic CAS because a D3D12 fence
 * may legally be rewound; a monotonic reader treats the slot as a lower
 * bound.  A slot still holding its seeded initial value means no Signal
 * has been observed yet.
 *
 * Unregistration piggybacks on COM_RELEASE and runs BEFORE the
 * IUnknown::Release, so the poll never touches a freed pointer. */
#define NPT_FENCE_FEEDBACK_SLOT_SIZE  16u

#define NPT_FENCE_FEEDBACK_API_D3D11  11u
#define NPT_FENCE_FEEDBACK_API_D3D12  12u

struct npt_d3d11_fence_feedback_slot {
   _Atomic uint64_t completed_value;
   uint64_t pad;
};

struct npt_cmd_register_fence_feedback {
   struct npt_command_header header;
   /* header.object_id = guest fence id */
   uint32_t fb_res_id;
   uint32_t fb_offset;
   /* NPT_FENCE_FEEDBACK_API_* -- selects the GetCompletedValue vtable
    * the host poll calls. */
   uint32_t fence_api;
   uint32_t pad;
};

/* ---- D3D capabilities a host publishes with its capset ----------------
 *
 * What a host's back end answers to the capability queries of each API,
 * taken once by the host and published after the fixed part of the
 * Neptune capset, so a guest driver can answer its own capability queries
 * before it has a device.  This is not a command: nothing of it goes over
 * a ring.
 *
 * The list is a run of entries, each a header and `size` bytes, the next
 * one starting at the next multiple of four.  An entry is the answer to
 * one query: `feature` is the API's own number for it (D3D11_FEATURE,
 * D3D12_FEATURE) and the bytes are the API's structure for it, as the
 * back end filled it.  A reader takes an entry only when `size` is the
 * size it has for that structure, and treats any other as absent; a
 * feature the back end refused has no entry.  The numbers from
 * NPT_CAPSET_D3D_PRIVATE on are not the API's: each is one uint32_t. */
#define NPT_CAPSET_D3D_API_D3D11 11u
#define NPT_CAPSET_D3D_API_D3D12 12u

#define NPT_CAPSET_D3D_PRIVATE                0x8000u
/* The feature level the back end's device reached (D3D_FEATURE_LEVEL). */
#define NPT_CAPSET_D3D_FEATURE_LEVEL          (NPT_CAPSET_D3D_PRIVATE + 0u)
/* D3D12: the queue types which take the global realtime priority, a bit
 * per D3D12_COMMAND_LIST_TYPE. */
#define NPT_CAPSET_D3D_REALTIME_QUEUE_TYPES   (NPT_CAPSET_D3D_PRIVATE + 1u)
/* D3D12: the highest shader model the back end takes (D3D_SHADER_MODEL). */
#define NPT_CAPSET_D3D_HIGHEST_SHADER_MODEL   (NPT_CAPSET_D3D_PRIVATE + 2u)
/* D3D12: nonzero when the back end creates a row-major texture on a
 * CPU-visible heap. */
#define NPT_CAPSET_D3D_ROW_MAJOR_ON_CPU_HEAP  (NPT_CAPSET_D3D_PRIVATE + 3u)
/* The back end's workaround flags: the NPT_WA_* bits, without
 * NPT_WA_FLAGS_PRESENT, for a guest which has no ring yet. */
#define NPT_CAPSET_D3D_WORKAROUND_FLAGS       (NPT_CAPSET_D3D_PRIVATE + 4u)

struct npt_capset_d3d_entry {
   uint16_t api;      /* NPT_CAPSET_D3D_API_* */
   uint16_t feature;
   uint32_t size;     /* of the bytes which follow, without the padding */
};

/* The entry after `e` in a list of `end - (const uint8_t *)list` bytes,
 * or NULL when `e` is the last whole one.  `e` NULL gives the first. */
static inline const struct npt_capset_d3d_entry *
npt_capset_d3d_next(const void *list, uint32_t list_size,
                    const struct npt_capset_d3d_entry *e)
{
   const uint8_t *const base = (const uint8_t *)list;
   uint64_t off = 0;
   if (e) {
      off = (uint64_t)((const uint8_t *)e - base) + sizeof(*e) +
            (((uint64_t)e->size + 3u) & ~(uint64_t)3u);
   }
   if (off + sizeof(*e) > list_size)
      return NULL;
   const struct npt_capset_d3d_entry *next =
      (const struct npt_capset_d3d_entry *)(base + off);
   if ((uint64_t)next->size > list_size - off - sizeof(*e))
      return NULL;
   return next;
}

/* The bytes of entry `e`. */
static inline const void *
npt_capset_d3d_data(const struct npt_capset_d3d_entry *e)
{
   return e + 1;
}

#endif /* NPT_PROTOCOL_TRANSPORT_H */
