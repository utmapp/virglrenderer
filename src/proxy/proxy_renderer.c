/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "proxy_common.h"

#include "virtgpu_drm.h"

#include "proxy_client.h"
#include "server/render_protocol.h"
#include "proxy_renderer.h"
#include "proxy_server.h"

#ifdef ENABLE_VENUS
#include "vkr_renderer.h"
#endif

#ifdef ENABLE_NEPTUNE
#include "npt_caps.h"
#include "npt_renderer.h"
#endif

int
proxy_renderer_init(const struct proxy_renderer_cbs *cbs, uint32_t flags)
{
   assert(flags & VIRGL_RENDERER_NO_VIRGL);

   proxy_renderer.cbs = cbs;
   proxy_renderer.flags = flags;

   proxy_renderer.server = proxy_server_create();
   if (!proxy_renderer.server)
      goto fail;

   proxy_renderer.client =
      proxy_client_create(proxy_renderer.server, proxy_renderer.flags);
   if (!proxy_renderer.client)
      goto fail;

#ifdef ENABLE_NEPTUNE
   /* The first capset fetch runs on the VMM's device thread and waits for
    * the back end to load: have it load now, while the guest boots. */
   if (flags & VIRGL_RENDERER_NEPTUNE)
      proxy_client_neptune_caps_start(proxy_renderer.client);
#endif

   return 0;

fail:
   proxy_renderer_fini();
   return -1;
}

void
proxy_renderer_fini(void)
{
   if (proxy_renderer.client)
      proxy_client_destroy(proxy_renderer.client);

   if (proxy_renderer.server)
      proxy_server_destroy(proxy_renderer.server);

   memset(&proxy_renderer, 0, sizeof(struct proxy_renderer));
}

void
proxy_renderer_reset(void)
{
   proxy_client_reset(proxy_renderer.client);
}

size_t
proxy_get_capset(uint32_t set, void *caps)
{
   switch (set) {
#ifdef ENABLE_VENUS
   case VIRTGPU_DRM_CAPSET_VENUS:
      return vkr_get_capset(caps, proxy_renderer.flags);
#endif
#ifdef ENABLE_NEPTUNE
   case VIRTGPU_DRM_CAPSET_NEPTUNE:
      /* The first time the capset itself is asked for, which a guest does
       * and device realization (the size alone, before there is a server)
       * does not: collect what the back end can do, once.  Its worker was
       * started at init (proxy_renderer_init), so the answer is normally
       * in already and is not waited for.  Waited for here, synchronously
       * on the VMM's thread, rather than published later: the guest's
       * kernel driver takes the D3D caps from its first fetch only, and
       * without them caps the feature level and refuses D3D12.  The price
       * is that a back end still loading with a cold shader cache stalls
       * the VMM, up to the server's 60 s bound, once. */
      if (caps && proxy_renderer.client && !proxy_renderer.neptune_caps_asked) {
         uint8_t list[NPT_CAPS_D3D_MAX];
         static_assert(NPT_CAPS_D3D_MAX == RENDER_NEPTUNE_CAPS_MAX,
                       "the room in the capset is one answer of the server");
         proxy_renderer.neptune_caps_asked = true;
         npt_capset_set_d3d_caps(
            list, proxy_client_neptune_caps(proxy_renderer.client, list,
                                            sizeof(list)));
      }
      return npt_get_capset(caps, proxy_renderer.flags);
#endif
   default:
      break;
   }

   return 0;
}
