/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Neptune initialization and context creation tests.
 * These test the protocol/context layer without requiring real D3D libraries.
 * Uses a simple test harness of its own to avoid dependency on libcheck.
 */

#include "config.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <virglrenderer.h>
#include "virgl_hw.h"
#include "drm/drm-uapi/virtgpu_drm.h"
#include "neptune/neptune-protocol/npt_protocol_defs.h"
#include "neptune/neptune-protocol/npt_protocol_transport.h"
#include "neptune/npt_caps.h"
#include "neptune_hw.h"

static struct virgl_renderer_callbacks test_cbs;
static int cookie;
static int tests_run = 0;
static int tests_failed = 0;
static int tests_skipped = 0;

/* Return 1 for pass, 0 for failure and -1 to skip. */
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
         teardown();                                     \
         unsetenv("NPT_BACKEND");                        \
         unsetenv("NPT_CAPSET_CAPS");                    \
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

/* RUN_TEST calls this as well after a case that failed and returned early. */
static void
teardown(void)
{
   virgl_renderer_cleanup(&cookie);
}

/* Return whether the renderer and the render server started. */
static bool
setup(void)
{
   test_cbs.version = 1;
   /* Neptune is render-server-only.  RENDER_SERVER_EXEC_PATH is set by
    * meson to the in-tree binary so the test runs out of the build
    * tree without `ninja install`. */
   if (virgl_renderer_init(&cookie,
          VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_NO_VIRGL |
          VIRGL_RENDERER_RENDER_SERVER, &test_cbs) != 0)
      return false;

   /* virgl_renderer_init does not wait for a reply from the server.
    * Creating a context does. */
   const char *name = "setup";
   if (virgl_renderer_context_create_with_flags(
          1, VIRTGPU_DRM_CAPSET_NEPTUNE, strlen(name), name) != 0) {
      teardown();
      return false;
   }
   virgl_renderer_context_destroy(1);
   return true;
}

static int
test_neptune_init_ok(void)
{
   EXPECT(setup());
   teardown();
   return 1;
}

static int
test_neptune_get_capset(void)
{
   EXPECT(setup());

   uint32_t max_ver, max_size;
   virgl_renderer_get_cap_set(VIRTGPU_DRM_CAPSET_NEPTUNE, &max_ver, &max_size);
   EXPECT(max_ver == 0);
   /* Reserve space for the header and the full feature list. */
   EXPECT(max_size == sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX);

   /* The caller reserves max_size bytes for the entire capset. */
   union {
      struct virgl_renderer_capset_neptune caps;
      uint8_t bytes[sizeof(struct virgl_renderer_capset_neptune) + NPT_CAPS_D3D_MAX];
   } full;
#define caps full.caps
   memset(&full, 0xff, sizeof(full));
   virgl_renderer_fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &full);

   /* Verify complete records up to the advertised length and zero padding
    * beyond it. */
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
   /* Bit 2 is reserved. Neither Metal backend exposes D3D11_TIR. */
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

   /* Select D3D11 by platform and NPT_BACKEND. Report the corresponding D3D12
    * backend only if its library loads. */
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
   /* DXMT does not provide D3D12. */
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

/* Count D3D12 records using the guest iterator. */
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

/* Backends without advertised D3D12 support must omit D3D12 records. */
static int
test_neptune_capset_dxmt_no_d3d12(void)
{
   setenv("NPT_BACKEND", "dxmt", 1);
   const bool started = setup();
   const int n = started ? capset_d3d12_entries() : 0;
   if (started)
      teardown();
   unsetenv("NPT_BACKEND");
   EXPECT(started);
   fprintf(stderr, "  d3d12 entries with dxmt: %d\n", n);
   EXPECT(n == 0);
   return 1;
}

/* Read the D3D11 workaround flags and check for D3D12 entries. Return ~0u if
 * no backend supplied flags. */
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

/* Match the backend's workaround flags. D3DMetal enables all bits. DXVK with
 * vkd3d-proton adds conservative rasterization to the common DXMT mask. On
 * macOS the server architecture selects DXMT on arm64 and D3DMetal on x86_64.
 * Skip only when no backend loads. */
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
      const bool started = setup();
      bool d3d12 = false;
      const uint32_t flags = started ? capset_workaround_flags(&d3d12) : 0;
      if (started)
         teardown();
      unsetenv("NPT_BACKEND");
      EXPECT(started);
      const char *name = backends[i] ? backends[i] : "the default";
      if (flags == ~0u) {
         fprintf(stderr, "  workaround flags with %s: no backend loaded\n",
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
   EXPECT(setup());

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
   EXPECT(setup());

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
   EXPECT(setup());

   /* No-op for an id that was never created. */
   virgl_renderer_context_destroy(42);

   teardown();
   return 1;
}

static int
test_neptune_create_multiple_contexts(void)
{
   EXPECT(setup());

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
   EXPECT(setup());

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

int
main(void)
{
   printf("Neptune init tests:\n");

   RUN_TEST(test_neptune_init_ok);
   RUN_TEST(test_neptune_get_capset);
   RUN_TEST(test_neptune_capset_dxmt_no_d3d12);
   RUN_TEST(test_neptune_capset_workaround_flags);
   RUN_TEST(test_neptune_create_context);
   RUN_TEST(test_neptune_create_context_duplicate);
   RUN_TEST(test_neptune_destroy_unknown_context);
   RUN_TEST(test_neptune_create_multiple_contexts);
   RUN_TEST(test_neptune_context_create_destroy_cycle);

   printf("\n%d/%d tests passed, %d skipped\n",
          tests_run - tests_failed - tests_skipped, tests_run, tests_skipped);
   return tests_failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
