/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_PHYSICAL_DEVICE_H
#define VKR_PHYSICAL_DEVICE_H

#include "vkr_common.h"

#include "venus-protocol/vn_protocol_renderer_util.h"

struct vkr_physical_device {
   struct vkr_object base;

   struct vn_physical_device_proc_table proc_table;

   VkPhysicalDeviceProperties properties;
   uint32_t api_version;

   VkExtensionProperties *extensions;
   uint32_t extension_count;

   bool KHR_external_memory_fd;
   bool EXT_external_memory_dma_buf;
   bool KHR_portability_subset;
   bool EXT_image_drm_format_modifier;
   bool EXT_queue_family_foreign;

   bool KHR_external_fence_fd;

   bool EXT_external_memory_host;

   /* what the guest sees: see has_device_memory_type */
   VkPhysicalDeviceMemoryProperties memory_properties;
   VkPhysicalDeviceIDProperties id_properties;
   bool is_dma_buf_fd_export_supported;
   bool is_opaque_fd_export_supported;
   bool is_dma_buf_emulated;

   /* Memory type 0 of the guest is one the host does not have, for memory the
    * guest cannot map.  It stands for device_memory_type_index of the host,
    * and type i + 1 of the guest is type i of the host.
    */
   bool has_device_memory_type;
   uint32_t device_memory_type_index;

   void *gbm_device;
   int udmabuf_dev_fd;

   VkQueueFamilyProperties *queue_family_properties;
   uint32_t queue_family_property_count;

   struct list_head devices;
};
VKR_DEFINE_OBJECT_CAST(physical_device, VK_OBJECT_TYPE_PHYSICAL_DEVICE, VkPhysicalDevice)

static inline uint32_t
vkr_physical_device_get_host_memory_type_index(
   const struct vkr_physical_device *physical_dev, uint32_t guest_index)
{
   if (!physical_dev->has_device_memory_type)
      return guest_index;

   return guest_index ? guest_index - 1 : physical_dev->device_memory_type_index;
}

/* The memory types of the guest for the memory types of the host a resource can
 * be bound to.  The guest's host visible types are imported host memory, which
 * is_linear tells whether the resource can be bound to.
 */
static inline uint32_t
vkr_physical_device_get_guest_memory_type_bits(
   const struct vkr_physical_device *physical_dev, uint32_t host_bits, bool is_linear)
{
   if (!physical_dev->has_device_memory_type)
      return host_bits;

   const uint32_t device_bit = (host_bits >> physical_dev->device_memory_type_index) & 1;
   return (is_linear ? host_bits << 1 : 0) | device_bit;
}

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx);

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev);

#endif /* VKR_PHYSICAL_DEVICE_H */
