/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Neptune initialization and context creation tests.
 * These test the protocol/context layer without requiring real D3D libraries.
 * Uses a simple assert-based test harness to avoid dependency on libcheck.
 */

#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <virglrenderer.h>
#include "virgl_hw.h"
#include "drm/drm-uapi/virtgpu_drm.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"
#include "neptune/npt_caps.h"
#include "neptune_hw.h"
#include <stdbool.h>

static struct virgl_renderer_callbacks test_cbs;
static int cookie;
static int tests_run = 0;
static int tests_failed = 0;
static int tests_skipped = 0;

/* A test returns 1 when it passed, 0 when it failed and -1 when it had
 * nothing to check. */
#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-50s ", #fn);                           \
      fflush(stdout);                                    \
      const int r = fn();                                \
      if (r > 0) {                                       \
         printf("PASS\n");                               \
      } else if (r < 0) {                                \
         printf("SKIP\n");                               \
         tests_skipped++;                                \
      } else {                                           \
         printf("FAIL\n");                               \
         tests_failed++;                                 \
      }                                                  \
   } while (0)

#define EXPECT(cond)                                     \
   do {                                                  \
      if (!(cond)) {                                     \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", \
                 __FILE__, __LINE__, #cond);             \
         return 0;                                       \
      }                                                  \
   } while (0)

static void
setup(void)
{
   test_cbs.version = 1;
   /* Neptune is render-server-only.  RENDER_SERVER_EXEC_PATH is set by
    * meson to the in-tree binary so the test runs out of the build
    * tree without `ninja install`. */
   int r = virgl_renderer_init(&cookie,
      VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_NO_VIRGL |
      VIRGL_RENDERER_RENDER_SERVER, &test_cbs);
   assert(r == 0);
   (void)r;
}

static void
teardown(void)
{
   virgl_renderer_cleanup(&cookie);
}

static int
test_neptune_init_ok(void)
{
   setup();
   /* If we get here, init succeeded */
   teardown();
   return 1;
}

static int
test_neptune_get_capset(void)
{
   setup();

   uint32_t max_ver, max_size;
   virgl_renderer_get_cap_set(VIRTGPU_DRM_CAPSET_NEPTUNE, &max_ver, &max_size);
   EXPECT(max_ver == 0);
   /* The structure and the room for the list of D3D capabilities. */
   EXPECT(max_size == sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX);

   /* The capset is always all of it: a caller's buffer is max_size. */
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
#define caps full.caps
   memset(&full, 0xff, sizeof(full));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);

   /* The list: whole entries, which end where the capset says, with
    * zeroes after.  What is in it is the back end's; where the back end
    * of this build made a D3D11 device its feature level is there. */
   {
      const uint8_t *list = full.bytes + sizeof(caps);
      EXPECT(caps.d3d_caps_size <= NPT_CAPS_D3D_MAX);
      uint32_t walked = 0, entries = 0;
      bool level = false;
      for (const struct npt_capset_d3d_entry *e =
              npt_capset_d3d_next(list, caps.d3d_caps_size, NULL);
           e; e = npt_capset_d3d_next(list, caps.d3d_caps_size, e)) {
         EXPECT(e->api == NPT_CAPSET_D3D_API_D3D11 ||
                e->api == NPT_CAPSET_D3D_API_D3D12);
         if (e->api == NPT_CAPSET_D3D_API_D3D11 &&
             e->feature == NPT_CAPSET_D3D_FEATURE_LEVEL && e->size == 4)
            level = true;
         walked = (uint32_t)((const uint8_t *)e - list) + 8 + ((e->size + 3u) & ~3u);
         entries++;
      }
      EXPECT(walked == caps.d3d_caps_size);
      EXPECT(!entries || level);
      for (uint32_t i = caps.d3d_caps_size; i < NPT_CAPS_D3D_MAX; i++)
         EXPECT(list[i] == 0);
      fprintf(stderr, "  d3d caps: %u bytes, %u entries\n", caps.d3d_caps_size,
              entries);
   }
   /* fill_caps must advertise exactly what the generated protocol
    * headers define -- a mismatch means the capset plumbing is stale. */
   EXPECT(caps.wire_format_version == NPT_PROTOCOL_WIRE_VERSION);

   /* Backend-capability bits derive from NPT_BACKEND: the DXMT set for
    * "dxmt", DXIL alone for d3dmetal (the default).  The D3D12 bit comes
    * from a dlopen probe that varies by host, so it is masked out. */
   const uint32_t dxmt_bits =
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_TBDR |
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_MAP_DEFAULT_BUFFERS |
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_SHADER_CACHE;
   /* Bit 2 is reserved and D3D11_TIR is no Metal backend's. */
   const uint32_t backend_bits = dxmt_bits | (1u << 2) |
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_TIR |
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_EXTENDED_RESOURCE_SHARING |
      VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL;
   EXPECT((caps.caps_flags & backend_bits) ==
          VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_DXIL); /* default = d3dmetal */
   /* Every back end's gate wait takes a D3D11 fence. */
   EXPECT(caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_GATE_D3D11);
   /* And every host takes a ring submission. */
   EXPECT(caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_RING_SUBMIT);

   setenv("NPT_BACKEND", "dxmt", 1);
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   EXPECT((caps.caps_flags & backend_bits) == dxmt_bits);
   unsetenv("NPT_BACKEND");

   /* The D3D11 back end follows NPT_BACKEND and the platform; the D3D12
    * one too where the D3D12 probe finds a library, and is unknown where
    * it does not. */
#if defined(__APPLE__)
   const uint32_t default11 = VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_D3DMETAL;
   const uint32_t default12 = VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_D3DMETAL;
#else
   const uint32_t default11 = VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_DXVK;
   const uint32_t default12 = VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_VKD3D_PROTON;
#endif
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   const bool has_d3d12 =
      caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12;
   EXPECT(caps.backend_d3d11 == default11);
   EXPECT(caps.backend_d3d12 ==
          (has_d3d12 ? default12
                     : VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_UNKNOWN));
   for (unsigned i = 0; i < sizeof(caps.pad) / sizeof(caps.pad[0]); i++)
      EXPECT(caps.pad[i] == 0);

   setenv("NPT_BACKEND", "dxmt", 1);
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   EXPECT(caps.backend_d3d11 == VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_DXMT);
   EXPECT(caps.backend_d3d12 == VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_UNKNOWN);
   /* No D3D12 on DXMT, whatever library is there. */
   EXPECT(!(caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12));
   unsetenv("NPT_BACKEND");

   /* NPT_CAPSET_CAPS overrides the whole caps word, and that word only. */
   setenv("NPT_CAPSET_CAPS", "0x22", 1);
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   EXPECT(caps.caps_flags == 0x22u);
   EXPECT(caps.backend_d3d11 == default11);
   unsetenv("NPT_CAPSET_CAPS");

   teardown();
   return 1;
#undef caps
}

/* The capset carries what the loaded back end answered, in every
 * render server mode: with a stand-in back end (npt_stub_d3d11.c) that
 * makes a device at 11_0, the list has that feature level. */
static int
test_neptune_capset_lists_backend_caps(void)
{
   setenv("NPT_D3D11_LIBRARY_PATH", NPT_STUB_D3D11_PATH, 1);
   setup();
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
   memset(&full, 0, sizeof(full));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   teardown();
   unsetenv("NPT_D3D11_LIBRARY_PATH");

   const uint8_t *list = full.bytes + sizeof(full.caps);
   uint32_t level = 0;
   for (const struct npt_capset_d3d_entry *e =
           npt_capset_d3d_next(list, full.caps.d3d_caps_size, NULL);
        e; e = npt_capset_d3d_next(list, full.caps.d3d_caps_size, e)) {
      if (e->api == NPT_CAPSET_D3D_API_D3D11 &&
          e->feature == NPT_CAPSET_D3D_FEATURE_LEVEL && e->size == 4)
         memcpy(&level, e + 1, sizeof(level));
   }
   fprintf(stderr, "  d3d caps with the stand-in: %u bytes, level 0x%x\n",
           full.caps.d3d_caps_size, level);
   EXPECT(level == 0xb000u);
   return 1;
}

/* The number of D3D12 entries in the capset's list of D3D capabilities,
 * as a guest would read it now. */
static int
capset_d3d12_entries(void)
{
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
   memset(&full, 0, sizeof(full));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   const uint8_t *list = full.bytes + sizeof(full.caps);
   int n = 0;
   for (const struct npt_capset_d3d_entry *e =
           npt_capset_d3d_next(list, full.caps.d3d_caps_size, NULL);
        e; e = npt_capset_d3d_next(list, full.caps.d3d_caps_size, e))
      n += e->api == NPT_CAPSET_D3D_API_D3D12;
   return n;
}

/* A back end the capset offers no D3D12 for publishes no D3D12 answers,
 * whatever D3D12 library is there. */
static int
test_neptune_capset_dxmt_no_d3d12(void)
{
   setenv("NPT_BACKEND", "dxmt", 1);
   setup();
   const int n = capset_d3d12_entries();
   teardown();
   unsetenv("NPT_BACKEND");
   fprintf(stderr, "  d3d12 entries with dxmt: %d\n", n);
   EXPECT(n == 0);
   return 1;
}

/* The workaround flags the capset's list gives for D3D11 as a guest would
 * read them now, ~0 when the list has none (no back end loaded), and
 * whether the list has D3D12 answers. */
static uint32_t
capset_workaround_flags(bool *d3d12)
{
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
   memset(&full, 0, sizeof(full));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   const uint8_t *list = full.bytes + sizeof(full.caps);
   uint32_t flags = ~0u;
   *d3d12 = false;
   for (const struct npt_capset_d3d_entry *e =
           npt_capset_d3d_next(list, full.caps.d3d_caps_size, NULL);
        e; e = npt_capset_d3d_next(list, full.caps.d3d_caps_size, e)) {
      if (e->api == NPT_CAPSET_D3D_API_D3D12)
         *d3d12 = true;
      if (e->api == NPT_CAPSET_D3D_API_D3D11 &&
          e->feature == NPT_CAPSET_D3D_WORKAROUND_FLAGS && e->size == 4)
         memcpy(&flags, e + 1, sizeof(flags));
   }
   return flags;
}

/* What the back end which loaded asks the guest to work around: D3DMetal
 * every bit (0xff); DXMT the coverage patch and the three every back end
 * gets (0x78); DXVK the same, with the conservative-raster label for
 * vkd3d-proton's D3D12 (0xf8).  Which back end loaded is the
 * server slice's, not the capset's to say: on macOS the arm64 server
 * loads DXMT and the x86_64 one D3DMetal, whatever NPT_BACKEND says (the
 * test runs the server of its own build).  Skipped when no back end
 * loads. */
static int
test_neptune_capset_workaround_flags(void)
{
#if defined(__APPLE__)
   static const char *const backends[] = { NULL, "dxmt" };
#else
   static const char *const backends[] = { NULL };
#endif
   int checked = 0;
   for (unsigned i = 0; i < sizeof(backends) / sizeof(backends[0]); i++) {
      if (backends[i])
         setenv("NPT_BACKEND", backends[i], 1);
      else
         unsetenv("NPT_BACKEND");
      setup();
      bool d3d12;
      const uint32_t flags = capset_workaround_flags(&d3d12);
      teardown();
      unsetenv("NPT_BACKEND");
      const char *name = backends[i] ? backends[i] : "the default";
      if (flags == ~0u) {
         fprintf(stderr, "  workaround flags with %s: no back end loaded\n",
                 name);
         continue;
      }
#if defined(__APPLE__) && defined(__x86_64__)
      const uint32_t want = 0xffu; /* D3DMetal */
#elif defined(__APPLE__)
      const uint32_t want = 0x78u; /* DXMT */
#else
      const uint32_t want = d3d12 ? 0xf8u : 0x78u;
#endif
      fprintf(stderr, "  workaround flags with %s: 0x%x (want 0x%x)\n", name,
              flags, want);
      EXPECT(flags == want);
      checked++;
   }
   return checked ? 1 : -1;
}

static int
test_neptune_create_context(void)
{
   setup();

   const char *name = "test-neptune";
   int ret = virgl_renderer_context_create_with_flags(
      1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name);
   EXPECT(ret == 0);

   virgl_renderer_context_destroy(1);
   teardown();
   return 1;
}

/* Re-creating an existing (id, capset) is a no-op (idempotent lookup). */
static int
test_neptune_create_context_duplicate(void)
{
   setup();

   const char *name = "dup";
   int ret = virgl_renderer_context_create_with_flags(
      1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name);
   EXPECT(ret == 0);

   ret = virgl_renderer_context_create_with_flags(
      1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name);
   EXPECT(ret == 0);

   virgl_renderer_context_destroy(1);
   teardown();
   return 1;
}

static int
test_neptune_destroy_unknown_context(void)
{
   setup();

   /* No-op for an id that was never created. */
   virgl_renderer_context_destroy(42);

   teardown();
   return 1;
}

static int
test_neptune_create_multiple_contexts(void)
{
   setup();

   const char *name1 = "test-npt-1";
   const char *name2 = "test-npt-2";

   int ret;
   ret = virgl_renderer_context_create_with_flags(
      1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name1), name1);
   EXPECT(ret == 0);

   ret = virgl_renderer_context_create_with_flags(
      2, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name2), name2);
   EXPECT(ret == 0);

   virgl_renderer_context_destroy(2);
   virgl_renderer_context_destroy(1);
   teardown();
   return 1;
}

static int
test_neptune_context_create_destroy_cycle(void)
{
   setup();

   for (int i = 0; i < 10; i++) {
      const char *name = "cycle-test";
      int ret = virgl_renderer_context_create_with_flags(
         1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name);
      EXPECT(ret == 0);
      virgl_renderer_context_destroy(1);
   }

   teardown();
   return 1;
}

/* The fence table is the client's (virgl_renderer_init): a same-process
 * render server shares it, and its last worker going must leave it. */
static int
test_neptune_fence_table_outlives_workers(void)
{
   setup();
   const char *name = "fence-table";
   EXPECT(virgl_renderer_context_create_with_flags(
      1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name) == 0);
   virgl_renderer_context_destroy(1);
   /* Destroying a context is not answered.  The capset's first fetch is:
    * the server has joined the context's worker before it replies. */
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);
   /* An unknown fence has no fd, rather than a table no longer there. */
   EXPECT(virgl_renderer_get_fence_fd(1) == -1);
   teardown();
   return 1;
}

#if defined(ENABLE_VENUS) && defined(ENABLE_RENDER_SERVER_WORKER_THREAD)
/* Creates a context and waits for its worker to have taken it: the
 * context's first request, which creates the backend context, is not
 * answered, and asking for a blob after it is.  A Neptune context makes
 * the blob; a Venus one need not, as only its answer is waited for. */
static bool
create_context_synced(uint32_t ctx_id, uint32_t capset_id, const char *name)
{
   if (virgl_renderer_context_create_with_flags(ctx_id, capset_id,
                                                strlen(name), name))
      return false;
   struct virgl_renderer_resource_create_blob_args args = {
      .res_handle = 100 + ctx_id,
      .ctx_id = ctx_id,
      .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
      .blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE,
      .size = 4096,
   };
   const bool made = !virgl_renderer_resource_create_blob(&args);
   if (made)
      virgl_renderer_resource_unref(args.res_handle);
   return made || capset_id == VIRTGPU_DRM_CAPSET_VENUS;
}

static int
run_neptune_and_venus(uint32_t first, uint32_t second)
{
   const uint32_t flags = VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_RENDER_SERVER |
                          VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_VENUS;
   test_cbs.version = 1;
   EXPECT(virgl_renderer_init(&cookie, flags, &test_cbs) == 0);
   EXPECT(create_context_synced(1, first, "first"));
   EXPECT(create_context_synced(2, second, "second"));
   virgl_renderer_context_destroy(1);
   EXPECT(create_context_synced(3, first, "again"));
   virgl_renderer_context_destroy(3);
   virgl_renderer_context_destroy(2);
   teardown();
   return 1;
}

/* Thread workers share one render state: a Venus context after a Neptune
 * one, and the other way round, finds its back end initialized, also once
 * the first context is gone.  Each order runs in a child of its own, and
 * before any other test, as a back end left behind by an earlier init
 * would hide a missing one. */
static int
test_neptune_and_venus(void)
{
   const uint32_t orders[2][2] = {
      { VIRTGPU_DRM_CAPSET_NEPTUNE, VIRTGPU_DRM_CAPSET_VENUS },
      { VIRTGPU_DRM_CAPSET_VENUS, VIRTGPU_DRM_CAPSET_NEPTUNE },
   };
   int passed = 1;
   for (unsigned i = 0; i < 2; i++) {
      fflush(NULL);
      const pid_t pid = fork();
      EXPECT(pid >= 0);
      if (!pid)
         _exit(run_neptune_and_venus(orders[i][0], orders[i][1]) > 0 ? 0 : 1);
      int status;
      EXPECT(waitpid(pid, &status, 0) == pid);
      if (!WIFEXITED(status) || WEXITSTATUS(status)) {
         fprintf(stderr, "    %s first: %s %d\n",
                 i ? "venus" : "neptune",
                 WIFSIGNALED(status) ? "signal" : "exit",
                 WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
         passed = 0;
      }
   }
   return passed;
}
#endif

int
main(void)
{
   printf("Neptune init tests:\n");

   /* First, while no back end has been brought up in this process. */
#if defined(ENABLE_VENUS) && defined(ENABLE_RENDER_SERVER_WORKER_THREAD)
   RUN_TEST(test_neptune_and_venus);
#endif
   RUN_TEST(test_neptune_init_ok);
   RUN_TEST(test_neptune_get_capset);
   RUN_TEST(test_neptune_capset_lists_backend_caps);
   RUN_TEST(test_neptune_capset_dxmt_no_d3d12);
   RUN_TEST(test_neptune_capset_workaround_flags);
   RUN_TEST(test_neptune_create_context);
   RUN_TEST(test_neptune_create_context_duplicate);
   RUN_TEST(test_neptune_destroy_unknown_context);
   RUN_TEST(test_neptune_create_multiple_contexts);
   RUN_TEST(test_neptune_context_create_destroy_cycle);
   RUN_TEST(test_neptune_fence_table_outlives_workers);

   printf("\n%d/%d tests passed, %d skipped\n",
          tests_run - tests_failed - tests_skipped, tests_run, tests_skipped);
   return tests_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
