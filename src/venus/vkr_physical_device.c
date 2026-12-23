/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_physical_device.h"

#include "venus-protocol/vn_protocol_renderer_device.h"

#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_instance.h"

#ifdef HAVE_LINUX_UDMABUF_H
#include <fcntl.h>

static int udmabuf_dev_fd = -1;

static void
vkr_udmabuf_init_once(void)
{
   udmabuf_dev_fd = open("/dev/udmabuf", O_RDWR);
   if (udmabuf_dev_fd < 0) {
      vkr_log("failed to open udmabuf device: %s", strerror(errno));
   }
}

static inline int
vkr_physical_device_get_udmabuf_dev_fd(void)
{
   static once_flag udmabuf_once_flag = ONCE_FLAG_INIT;
   call_once(&udmabuf_once_flag, vkr_udmabuf_init_once);
   return udmabuf_dev_fd;
}

#else /* HAVE_LINUX_UDMABUF_H */

static inline int
vkr_physical_device_get_udmabuf_dev_fd(void)
{
   return -1;
}

#endif /* HAVE_LINUX_UDMABUF_H */

#ifdef ENABLE_GBM_ALLOCATION
#include <gbm.h>
#ifdef MINIGBM
#include <minigbm/minigbm_helpers.h>
#else
#include "../vrend/vrend_winsys_gbm.h"
#endif /* MINIGBM */

static struct gbm_device *vkr_gbm_dev;

static void
vkr_gbm_device_init_once(void)
{
#ifdef MINIGBM
   UNUSED int gbm_fd;
   vkr_gbm_dev = minigbm_create_default_device(&gbm_fd);
#else
   struct virgl_gbm *gbm = virgl_gbm_init(-1);
   vkr_gbm_dev = gbm->device;
#endif /* MINIGBM */
   if (!vkr_gbm_dev) {
      vkr_log("vkr_gbm_device_init_once failed");
      exit(-1);
   }
}

static inline void *
vkr_physical_device_get_gbm_device(void)
{
   static once_flag gbm_once_flag = ONCE_FLAG_INIT;
   call_once(&gbm_once_flag, vkr_gbm_device_init_once);
   return (void *)vkr_gbm_dev;
}

#else

static inline void *
vkr_physical_device_get_gbm_device(void)
{
   return NULL;
}

#endif /* ENABLE_GBM_ALLOCATION */

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev)
{
   list_for_each_entry_safe (struct vkr_device, dev, &physical_dev->devices, base.track_head)
      vkr_device_destroy(ctx, dev, false);

   free(physical_dev->extensions);
   free(physical_dev->queue_family_properties);

   vkr_context_remove_object(ctx, &physical_dev->base);
}

static VkResult
vkr_instance_enumerate_physical_devices(struct vkr_instance *instance)
{
   if (instance->physical_device_count)
      return VK_SUCCESS;

   struct vn_instance_proc_table *vk = &instance->proc_table;
   uint32_t count;
   VkResult result =
      vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, NULL);
   if (result != VK_SUCCESS)
      return result;

   VkPhysicalDevice *handles = calloc(count, sizeof(*handles));
   struct vkr_physical_device **physical_devs = calloc(count, sizeof(*physical_devs));
   if (!handles || !physical_devs) {
      free(physical_devs);
      free(handles);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   result = vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, handles);
   if (result != VK_SUCCESS) {
      free(physical_devs);
      free(handles);
      return result;
   }

   instance->physical_device_count = count;
   instance->physical_device_handles = handles;
   instance->physical_devices = physical_devs;

   return VK_SUCCESS;
}

static struct vkr_physical_device *
vkr_instance_lookup_physical_device(struct vkr_instance *instance,
                                    VkPhysicalDevice handle)
{
   for (uint32_t i = 0; i < instance->physical_device_count; i++) {
      /* VkPhysicalDevice handles are fine to contain duplicates. Client side always
       * returns unique handles upon the first enumeration call (either physical deivces
       * or groups). The other enumeration call later can return duplicate handles based
       * on this lookup, which is fine since still matching the Vulkan driver.
       */
      if (instance->physical_device_handles[i] == handle)
         return instance->physical_devices[i];
   }
   return NULL;
}

static void
vkr_physical_device_init_id_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   physical_dev->id_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
   VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &physical_dev->id_properties
   };
   vk->GetPhysicalDeviceProperties2(handle, &props2);
}

/* When dma_buf is emulated, all host visible memory of the guest is shm which is
 * imported as host memory.  An image without a linear layout might not support
 * that: KosmicKrisp places such an image in an MTLHeap, and there is none behind
 * a host pointer.  It then needs a memory type which is not host visible, and a
 * host with unified memory might have no such type.  Give the guest one.
 */
static void
vkr_physical_device_init_device_memory_type(struct vkr_physical_device *physical_dev)
{
   VkPhysicalDeviceMemoryProperties *props = &physical_dev->memory_properties;

   if (!physical_dev->is_dma_buf_emulated || props->memoryTypeCount >= VK_MAX_MEMORY_TYPES)
      return;

   uint32_t device_index = UINT32_MAX;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      const VkMemoryPropertyFlags flags = props->memoryTypes[i].propertyFlags;
      if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
         return;
      if (device_index == UINT32_MAX && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
         device_index = i;
   }
   if (device_index == UINT32_MAX)
      return;

   /* The new type comes first: a type must precede those whose flags are a
    * superset of its own.
    */
   const uint32_t heap_index = props->memoryTypes[device_index].heapIndex;
   memmove(&props->memoryTypes[1], &props->memoryTypes[0],
           sizeof(props->memoryTypes[0]) * props->memoryTypeCount);
   props->memoryTypes[0] = (VkMemoryType){
      .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      .heapIndex = heap_index,
   };
   props->memoryTypeCount++;

   physical_dev->has_device_memory_type = true;
   physical_dev->device_memory_type_index = device_index;
}

static void
vkr_physical_device_init_memory_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   vk->GetPhysicalDeviceMemoryProperties(handle, &physical_dev->memory_properties);
   vkr_physical_device_init_device_memory_type(physical_dev);

   /* XXX When a VkMemoryType has VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, we
    * assume any VkDeviceMemory with the memory type can be made external and
    * be exportable.  That is incorrect but is what we have to live with with
    * the existing external memory extensions.
    *
    * The main reason is that the external memory extensions require us to use
    * vkGetPhysicalDeviceExternalBufferProperties or
    * vkGetPhysicalDeviceImageFormatProperties2 to determine if we can
    * allocate an exportable external VkDeviceMemory.  But we normally do not
    * have the info to make the queries during vkAllocateMemory.
    *
    * We only have VkMemoryAllocateInfo during vkAllocateMemory.  The only
    * useful info in the struct is the memory type.  What we need is thus an
    * extension that tells us that, given a memory type, if all VkDeviceMemory
    * with the memory type is exportable.  If we had the extension, we could
    * filter out VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT here if a memory type is
    * not always exportable.
    */

   /* XXX is_dma_buf_fd_export_supported and is_opaque_fd_export_supported
    * needs to be filled with a new extension which supports query fd export
    * against the raw memory types. Currently, we workaround by checking
    * external buffer properties before force-enabling either dma_buf or opaque
    * fd path of device memory allocation.
    */
   physical_dev->is_dma_buf_fd_export_supported = false;
   physical_dev->is_opaque_fd_export_supported = false;

   VkPhysicalDeviceExternalBufferInfo info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
   };
   VkExternalBufferProperties props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES,
   };

   if (physical_dev->EXT_external_memory_dma_buf) {
      info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      vk->GetPhysicalDeviceExternalBufferProperties(handle, &info, &props);
      physical_dev->is_dma_buf_fd_export_supported =
         (props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
         (props.externalMemoryProperties.exportFromImportedHandleTypes &
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
   }

   if (physical_dev->KHR_external_memory_fd) {
      info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
      vk->GetPhysicalDeviceExternalBufferProperties(handle, &info, &props);
      physical_dev->is_opaque_fd_export_supported =
         (props.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
         (props.externalMemoryProperties.exportFromImportedHandleTypes &
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
   }

   /* fallback to gbm allocation with dma-buf import */
   if (!physical_dev->is_dma_buf_fd_export_supported &&
       !physical_dev->is_opaque_fd_export_supported &&
       physical_dev->EXT_external_memory_dma_buf)
      physical_dev->gbm_device = vkr_physical_device_get_gbm_device();

   physical_dev->udmabuf_dev_fd = -1;
   if (VKR_DEBUG(UDMABUF)) {
      if (physical_dev->EXT_external_memory_dma_buf)
         physical_dev->udmabuf_dev_fd = vkr_physical_device_get_udmabuf_dev_fd();
      else
         vkr_log("missing VK_EXT_external_memory_dma_buf for udmabuf import!");
   } else if (VKR_DEBUG(GBM)) {
      if (physical_dev->EXT_external_memory_dma_buf)
         physical_dev->gbm_device = vkr_physical_device_get_gbm_device();
      else
         vkr_log("missing VK_EXT_external_memory_dma_buf for gbm import!");
   }
}

static void
vkr_physical_device_init_extensions(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkExtensionProperties *exts;
   uint32_t count;
   VkResult result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, NULL);
   if (result != VK_SUCCESS)
      return;

   exts = malloc(sizeof(*exts) * count);
   if (!exts)
      return;

   result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, exts);
   if (result != VK_SUCCESS) {
      free(exts);
      return;
   }

   uint32_t advertised_count = 0;
   for (uint32_t i = 0; i < count; i++) {
      VkExtensionProperties *props = &exts[i];

      if (!strcmp(props->extensionName, "VK_KHR_external_memory_fd"))
         physical_dev->KHR_external_memory_fd = true;
      else if (!strcmp(props->extensionName, "VK_EXT_external_memory_dma_buf"))
         physical_dev->EXT_external_memory_dma_buf = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_fence_fd"))
         physical_dev->KHR_external_fence_fd = true;
      else if (!strcmp(props->extensionName, "VK_EXT_image_drm_format_modifier"))
         physical_dev->EXT_image_drm_format_modifier = true;
      else if (!strcmp(props->extensionName, "VK_EXT_queue_family_foreign"))
         physical_dev->EXT_queue_family_foreign = true;
      else if (!strcmp(props->extensionName, "VK_EXT_external_memory_host"))
         physical_dev->EXT_external_memory_host = true;
      else if (!strcmp(props->extensionName, "VK_KHR_portability_subset"))
         physical_dev->KHR_portability_subset = true;

      const uint32_t spec_ver = vkr_extension_get_spec_version(props->extensionName);
      if (spec_ver) {
         if (props->specVersion > spec_ver)
            props->specVersion = spec_ver;
         exts[advertised_count++] = exts[i];
      }
   }

   /* Advertise the extensions we emulate on top of a host that lacks them.
    *
    * A host that cannot export memory as an fd, such as macOS, can still
    * import host memory. Device memory is then backed by POSIX shm imported
    * through VK_EXT_external_memory_host and handed to the guest as an fd, so
    * the guest driver can use it exactly as it would a dma_buf, but the host
    * Vulkan implementation must never see a dma_buf handle type.
    */
   VkExtensionProperties prop;
   uint32_t emulated_count = 0;
   physical_dev->is_dma_buf_emulated = !physical_dev->EXT_external_memory_dma_buf &&
                                       !physical_dev->KHR_external_memory_fd &&
                                       physical_dev->EXT_external_memory_host;
   emulated_count += 2 * physical_dev->is_dma_buf_emulated;
   emulated_count += !physical_dev->EXT_image_drm_format_modifier;
   emulated_count += !physical_dev->EXT_queue_family_foreign;
   exts = realloc(exts, sizeof(*exts) * (advertised_count + emulated_count));
   if (physical_dev->is_dma_buf_emulated) {
      strcpy(prop.extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
      prop.specVersion = vkr_extension_get_spec_version(prop.extensionName);
      exts[advertised_count++] = prop;
      strcpy(prop.extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
      prop.specVersion = vkr_extension_get_spec_version(prop.extensionName);
      exts[advertised_count++] = prop;
   }
   if (!physical_dev->EXT_image_drm_format_modifier) {
      strcpy(prop.extensionName, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
      prop.specVersion = vkr_extension_get_spec_version(prop.extensionName);
      exts[advertised_count++] = prop;
   }
   if (!physical_dev->EXT_queue_family_foreign) {
      /* FIXME: we don't actually emulate this yet as MoltenVK ignores queue family transfers... */
      strcpy(prop.extensionName, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
      prop.specVersion = vkr_extension_get_spec_version(prop.extensionName);
      exts[advertised_count++] = prop;
   }

   if (physical_dev->KHR_external_fence_fd) {
      const VkPhysicalDeviceExternalFenceInfo fence_info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      VkExternalFenceProperties fence_props = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES,
      };
      vk->GetPhysicalDeviceExternalFenceProperties(handle, &fence_info, &fence_props);

      if (!(fence_props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT))
         physical_dev->KHR_external_fence_fd = false;
   }

   physical_dev->extensions = realloc(exts, sizeof(*exts) * advertised_count);
   physical_dev->extension_count = advertised_count;
}

static void
vkr_physical_device_init_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   vk->GetPhysicalDeviceProperties(handle, &physical_dev->properties);

   VkPhysicalDeviceProperties *props = &physical_dev->properties;
   props->apiVersion = vkr_api_version_cap_minor(props->apiVersion, VKR_MAX_API_VERSION);
}

static inline void
vkr_physical_device_init_proc_table(struct vkr_physical_device *physical_dev,
                                    struct vkr_instance *instance)
{
   vn_util_init_physical_device_proc_table(
      instance->base.handle.instance, instance->get_proc_addr, &physical_dev->proc_table);
}

static void
vkr_physical_device_init_queue_family_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkQueueFamilyProperties *props;
   uint32_t count;
   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, NULL);

   props = malloc(sizeof(*props) * count);
   if (!props)
      return;

   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, props);

   physical_dev->queue_family_property_count = count;
   physical_dev->queue_family_properties = props;
}

/* DRM_FORMAT_MOD_LINEAR is emulated by an image with VK_IMAGE_TILING_LINEAR, so
 * it supports what the host supports for such an image.  A format with several
 * planes is left out: the guest addresses the memory planes of an image with a
 * modifier, and the image which stands in for it has none.
 *
 * An Apple GPU can also render to a linear image of any format it can render to,
 * but the host might not report that.  MoltenVK reads the capability before it is
 * initialized, and KosmicKrisp leaves it out because its input attachments
 * cannot be linear.  A guest compositor can demand the linear modifier, and no
 * swapchain could be created without this feature.
 */
static VkFormatFeatureFlags
vkr_physical_device_get_linear_modifier_features(
   const struct vkr_physical_device *physical_dev, const VkFormatProperties *props)
{
   const uint32_t apple_vendor_id = 0x106b;
   VkFormatFeatureFlags features = props->linearTilingFeatures;

   if (features & VK_FORMAT_FEATURE_DISJOINT_BIT)
      return 0;

   if (features && physical_dev->properties.vendorID == apple_vendor_id)
      features |= props->optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;

   return features;
}

static void
vkr_physical_device_emulate_drm_props(VkDrmFormatModifierPropertiesListEXT *drm_props_list,
                                      VkFormatFeatureFlags features)
{
   drm_props_list->drmFormatModifierCount = features ? 1 : 0;
   if (features && drm_props_list->pDrmFormatModifierProperties) {
      drm_props_list->pDrmFormatModifierProperties[0] = (VkDrmFormatModifierPropertiesEXT){
         .drmFormatModifier = DRM_FORMAT_MOD_LINEAR,
         .drmFormatModifierPlaneCount = 1,
         .drmFormatModifierTilingFeatures = features,
      };
   }
}

static void
vkr_physical_device_emulate_drm_props2(
   VkDrmFormatModifierPropertiesList2EXT *drm_props_list, VkFormatFeatureFlags features)
{
   drm_props_list->drmFormatModifierCount = features ? 1 : 0;
   if (features && drm_props_list->pDrmFormatModifierProperties) {
      drm_props_list->pDrmFormatModifierProperties[0] = (VkDrmFormatModifierProperties2EXT){
         .drmFormatModifier = DRM_FORMAT_MOD_LINEAR,
         .drmFormatModifierPlaneCount = 1,
         .drmFormatModifierTilingFeatures = features,
      };
   }
}

/* The guest gets the output structs back even when the query fails or the host
 * ignores one of them, and they are not initialized when they are decoded.
 */
static void
vkr_physical_device_clear_format_properties(VkFormatProperties2 *props)
{
   memset(&props->formatProperties, 0, sizeof(props->formatProperties));

   VkFormatProperties3 *props3 =
      vkr_find_struct(props->pNext, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
   if (props3) {
      props3->linearTilingFeatures = 0;
      props3->optimalTilingFeatures = 0;
      props3->bufferFeatures = 0;
   }

   VkSubpassResolvePerformanceQueryEXT *resolve = vkr_find_struct(
      props->pNext, VK_STRUCTURE_TYPE_SUBPASS_RESOLVE_PERFORMANCE_QUERY_EXT);
   if (resolve)
      resolve->optimal = VK_FALSE;

   VkDrmFormatModifierPropertiesListEXT *list = vkr_find_struct(
      props->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
   if (list && list->pDrmFormatModifierProperties) {
      memset(list->pDrmFormatModifierProperties, 0,
             sizeof(*list->pDrmFormatModifierProperties) * list->drmFormatModifierCount);
   }

   VkDrmFormatModifierPropertiesList2EXT *list2 = vkr_find_struct(
      props->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT);
   if (list2 && list2->pDrmFormatModifierProperties) {
      memset(list2->pDrmFormatModifierProperties, 0,
             sizeof(*list2->pDrmFormatModifierProperties) *
                list2->drmFormatModifierCount);
   }
}

/* See vkr_physical_device_clear_format_properties. */
static void
vkr_physical_device_clear_image_format_properties(VkImageFormatProperties2 *props)
{
   memset(&props->imageFormatProperties, 0, sizeof(props->imageFormatProperties));

   VkExternalImageFormatProperties *external =
      vkr_find_struct(props->pNext, VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
   if (external) {
      memset(&external->externalMemoryProperties, 0,
             sizeof(external->externalMemoryProperties));
   }

   VkSamplerYcbcrConversionImageFormatProperties *ycbcr = vkr_find_struct(
      props->pNext, VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES);
   if (ycbcr)
      ycbcr->combinedImageSamplerDescriptorCount = 0;

   VkFilterCubicImageViewImageFormatPropertiesEXT *cubic = vkr_find_struct(
      props->pNext,
      VK_STRUCTURE_TYPE_FILTER_CUBIC_IMAGE_VIEW_IMAGE_FORMAT_PROPERTIES_EXT);
   if (cubic) {
      cubic->filterCubic = VK_FALSE;
      cubic->filterCubicMinmax = VK_FALSE;
   }

   VkHostImageCopyDevicePerformanceQuery *host_copy = vkr_find_struct(
      props->pNext, VK_STRUCTURE_TYPE_HOST_IMAGE_COPY_DEVICE_PERFORMANCE_QUERY);
   if (host_copy) {
      host_copy->optimalDeviceAccess = VK_FALSE;
      host_copy->identicalMemoryLayout = VK_FALSE;
   }
}

static void
vkr_dispatch_vkEnumeratePhysicalDevices(struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkEnumeratePhysicalDevices *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   uint32_t count = instance->physical_device_count;
   if (!args->pPhysicalDevices) {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
      return;
   }

   if (count > *args->pPhysicalDeviceCount) {
      count = *args->pPhysicalDeviceCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
   }

   uint32_t i;
   for (i = 0; i < count; i++) {
      struct vkr_physical_device *physical_dev = instance->physical_devices[i];
      const vkr_object_id id = vkr_cs_handle_load_id(
         (const void **)&args->pPhysicalDevices[i], VK_OBJECT_TYPE_PHYSICAL_DEVICE);

      if (physical_dev) {
         if (physical_dev->base.id != id) {
            vkr_context_set_fatal(ctx);
            break;
         }
         continue;
      }

      if (!vkr_context_validate_object_id(ctx, id))
         break;

      physical_dev =
         vkr_object_alloc(sizeof(*physical_dev), VK_OBJECT_TYPE_PHYSICAL_DEVICE, id);
      if (!physical_dev) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         break;
      }

      physical_dev->base.handle.physical_device = instance->physical_device_handles[i];

      vkr_physical_device_init_proc_table(physical_dev, instance);
      vkr_physical_device_init_properties(physical_dev);
      physical_dev->api_version =
         MIN2(physical_dev->properties.apiVersion, instance->api_version);
      vkr_physical_device_init_extensions(physical_dev);
      vkr_physical_device_init_memory_properties(physical_dev);
      vkr_physical_device_init_id_properties(physical_dev);
      vkr_physical_device_init_queue_family_properties(physical_dev);

      list_inithead(&physical_dev->devices);

      instance->physical_devices[i] = physical_dev;

      vkr_context_add_object(ctx, &physical_dev->base);
   }
   /* remove all physical devices on errors */
   if (i < count) {
      for (i = 0; i < instance->physical_device_count; i++) {
         struct vkr_physical_device *physical_dev = instance->physical_devices[i];
         if (!physical_dev)
            break;
         free(physical_dev->extensions);
         free(physical_dev->queue_family_properties);
         vkr_context_remove_object(ctx, &physical_dev->base);
         instance->physical_devices[i] = NULL;
      }
   }
}

static void
vkr_dispatch_vkEnumeratePhysicalDeviceGroups(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumeratePhysicalDeviceGroups *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   VkPhysicalDeviceGroupProperties *orig_props = args->pPhysicalDeviceGroupProperties;
   if (orig_props) {
      args->pPhysicalDeviceGroupProperties =
         calloc(*args->pPhysicalDeviceGroupCount, sizeof(*orig_props));
      if (!args->pPhysicalDeviceGroupProperties) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }

      for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
         args->pPhysicalDeviceGroupProperties[i].sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
      }
   }

   struct vn_instance_proc_table *vk = &instance->proc_table;
   vn_replace_vkEnumeratePhysicalDeviceGroups_args_handle(args);
   args->ret =
      vk->EnumeratePhysicalDeviceGroups(args->instance, args->pPhysicalDeviceGroupCount,
                                        args->pPhysicalDeviceGroupProperties);
   if (args->ret != VK_SUCCESS)
      return;

   if (!orig_props)
      return;

   /* TODO avoid requiring venus driver to call vkEnumeratePhysicalDevices first */
   /* replace VkPhysicalDevice handles by object ids */
   for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
      const VkPhysicalDeviceGroupProperties *props =
         &args->pPhysicalDeviceGroupProperties[i];
      VkPhysicalDeviceGroupProperties *out = &orig_props[i];

      out->physicalDeviceCount = props->physicalDeviceCount;
      out->subsetAllocation = props->subsetAllocation;
      for (uint32_t j = 0; j < props->physicalDeviceCount; j++) {
         const struct vkr_physical_device *physical_dev =
            vkr_instance_lookup_physical_device(instance, props->physicalDevices[j]);
         if (!physical_dev) {
            vkr_log("venus driver is required to call vkEnumeratePhysicalDevices first");
            args->ret = VK_ERROR_INITIALIZATION_FAILED;
            if (orig_props)
               free(args->pPhysicalDeviceGroupProperties);
            return;
         }

         vkr_cs_handle_store_id((void **)&out->physicalDevices[j], physical_dev->base.id,
                                VK_OBJECT_TYPE_PHYSICAL_DEVICE);
      }
   }

   free(args->pPhysicalDeviceGroupProperties);
   args->pPhysicalDeviceGroupProperties = orig_props;
}

static void
vkr_dispatch_vkEnumerateDeviceExtensionProperties(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumerateDeviceExtensionProperties *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   if (args->pLayerName) {
      vkr_context_set_fatal(ctx);
      return;
   }

   if (!args->pProperties) {
      *args->pPropertyCount = physical_dev->extension_count;
      args->ret = VK_SUCCESS;
      return;
   }

   uint32_t count = physical_dev->extension_count;
   if (count > *args->pPropertyCount) {
      count = *args->pPropertyCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPropertyCount = count;
      args->ret = VK_SUCCESS;
   }

   memcpy(args->pProperties, physical_dev->extensions,
          sizeof(*args->pProperties) * count);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures_args_handle(args);
   vk->GetPhysicalDeviceFeatures(args->physicalDevice, args->pFeatures);
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);

   *args->pProperties = physical_dev->properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties(args->physicalDevice,
                                              args->pQueueFamilyPropertyCount,
                                              args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   *args->pMemoryProperties = physical_dev->memory_properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties(args->physicalDevice, args->format,
                                         args->pFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceImageFormatProperties_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->tiling, args->usage,
      args->flags, args->pImageFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->samples, args->usage,
      args->tiling, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures2_args_handle(args);
   vk->GetPhysicalDeviceFeatures2(args->physicalDevice, args->pFeatures);
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceProperties2_args_handle(args);
   vk->GetPhysicalDeviceProperties2(args->physicalDevice, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties2_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties2(args->physicalDevice,
                                               args->pQueueFamilyPropertyCount,
                                               args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   if (args->pMemoryProperties->pNext == NULL) {
      /* The client is querying only VkPhysicalDeviceMemoryProperties, which is
       * invariant. Return the cached properties.
       */
      args->pMemoryProperties->memoryProperties = physical_dev->memory_properties;
   } else {
      vn_replace_vkGetPhysicalDeviceMemoryProperties2_args_handle(args);
      vk->GetPhysicalDeviceMemoryProperties2(args->physicalDevice,
                                             args->pMemoryProperties);
      args->pMemoryProperties->memoryProperties = physical_dev->memory_properties;
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vkr_physical_device_clear_format_properties(args->pFormatProperties);

   vn_replace_vkGetPhysicalDeviceFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties2(args->physicalDevice, args->format,
                                          args->pFormatProperties);

   /* emulate support for drm format modifiers */
   if (!physical_dev->EXT_image_drm_format_modifier) {
      const VkFormatFeatureFlags features =
         vkr_physical_device_get_linear_modifier_features(
            physical_dev, &args->pFormatProperties->formatProperties);

      VkDrmFormatModifierPropertiesListEXT *list =
         vkr_find_struct(args->pFormatProperties->pNext,
                         VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
      if (list)
         vkr_physical_device_emulate_drm_props(list, features);

      VkDrmFormatModifierPropertiesList2EXT *list2 =
         vkr_find_struct(args->pFormatProperties->pNext,
                         VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT);
      if (list2)
         vkr_physical_device_emulate_drm_props2(list2, features);
   }
}

/* Report a non-external host allocation to the guest as a dma_buf.  The fd the
 * guest ends up with is a shm fd owned by virglrenderer rather than anything
 * the host Vulkan implementation exported, so the capability is ours to state.
 */
static void
vkr_emulate_dma_buf_memory_properties(VkExternalMemoryProperties *props)
{
   props->externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
   props->exportFromImportedHandleTypes = 0;
   props->compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vkr_physical_device_clear_image_format_properties(args->pImageFormatProperties);

   /* filter unsupported drm format modifiers */
   if (!physical_dev->EXT_image_drm_format_modifier) {
      VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo =
         (VkPhysicalDeviceImageFormatInfo2 *)args->pImageFormatInfo;
      VkBaseInStructure *prev_struct =
         vkr_find_prev_struct(pImageFormatInfo, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
      if (prev_struct) {
         const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *drm_format_mod =
            (const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *)prev_struct->pNext;
         if (drm_format_mod->drmFormatModifier == DRM_FORMAT_MOD_LINEAR) {
            /* Remove the struct from the list */
            prev_struct->pNext = drm_format_mod->pNext;
            vkr_log("emulating DRM_FORMAT_MOD_LINEAR with VK_IMAGE_TILING_LINEAR");
            pImageFormatInfo->tiling = VK_IMAGE_TILING_LINEAR;

            /* don't ask the host for what it does not report */
            VkFormatProperties format_props;
            vk->GetPhysicalDeviceFormatProperties(
               physical_dev->base.handle.physical_device, pImageFormatInfo->format,
               &format_props);
            const VkFormatFeatureFlags features =
               vkr_physical_device_get_linear_modifier_features(physical_dev,
                                                                &format_props);
            if (!features) {
               args->ret = VK_ERROR_FORMAT_NOT_SUPPORTED;
               return;
            }
            if (features & ~format_props.linearTilingFeatures) {
               pImageFormatInfo->usage &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
            }
         } else {
            vkr_log("only DRM_FORMAT_MOD_LINEAR is supported");
            args->ret = VK_ERROR_FORMAT_NOT_SUPPORTED;
            return;
         }
      }
   }

   /* The host knows nothing about dma_buf, and the memory it would be asked
    * about is plain shm-backed memory with no Vulkan-level external handle.
    * Ask about a non-external image and report the answer as dma_buf.
    */
   VkPhysicalDeviceExternalImageFormatInfo *ext_info = NULL;
   if (physical_dev->is_dma_buf_emulated) {
      ext_info = vkr_find_struct(args->pImageFormatInfo,
                                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
      if (ext_info &&
          ext_info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
         /* exported memory is imported host memory */
         if (physical_dev->has_device_memory_type &&
             args->pImageFormatInfo->tiling != VK_IMAGE_TILING_LINEAR) {
            args->ret = VK_ERROR_FORMAT_NOT_SUPPORTED;
            return;
         }
         ext_info->handleType = 0;
      } else {
         ext_info = NULL;
      }
   }

   vn_replace_vkGetPhysicalDeviceImageFormatProperties2_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties2(
      args->physicalDevice, args->pImageFormatInfo, args->pImageFormatProperties);

   if (ext_info) {
      ext_info->handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

      VkExternalImageFormatProperties *img_props =
         vkr_find_struct(args->pImageFormatProperties->pNext,
                         VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
      if (img_props && args->ret == VK_SUCCESS)
         vkr_emulate_dma_buf_memory_properties(&img_props->externalMemoryProperties);
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties2(
      args->physicalDevice, args->pFormatInfo, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalBufferProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   /* See vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2. */
   VkPhysicalDeviceExternalBufferInfo *info =
      (VkPhysicalDeviceExternalBufferInfo *)args->pExternalBufferInfo;
   const bool emulate =
      physical_dev->is_dma_buf_emulated &&
      info->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   if (emulate)
      info->handleType = 0;

   vn_replace_vkGetPhysicalDeviceExternalBufferProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalBufferProperties(
      args->physicalDevice, args->pExternalBufferInfo, args->pExternalBufferProperties);

   if (emulate) {
      info->handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      vkr_emulate_dma_buf_memory_properties(
         &args->pExternalBufferProperties->externalMemoryProperties);
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalSemaphoreProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceExternalSemaphoreProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalSemaphoreProperties(args->physicalDevice,
                                                    args->pExternalSemaphoreInfo,
                                                    args->pExternalSemaphoreProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalFenceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceExternalFenceProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalFenceProperties(
      args->physicalDevice, args->pExternalFenceInfo, args->pExternalFenceProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCalibrateableTimeDomainsKHR(
      args->physicalDevice, args->pTimeDomainCount, args->pTimeDomains);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCooperativeMatrixPropertiesKHR(
      args->physicalDevice, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceFragmentShadingRatesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFragmentShadingRatesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceFragmentShadingRatesKHR(
      args->physicalDevice, args->pFragmentShadingRateCount, args->pFragmentShadingRates);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceMultisamplePropertiesEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceMultisamplePropertiesEXT_args_handle(args);
   vk->GetPhysicalDeviceMultisamplePropertiesEXT(args->physicalDevice, args->samples,
                                                 args->pMultisampleProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceDescriptorSizeEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceDescriptorSizeEXT_args_handle(args);
   args->ret =
      vk->GetPhysicalDeviceDescriptorSizeEXT(args->physicalDevice, args->descriptorType);
}

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkEnumeratePhysicalDevices =
      vkr_dispatch_vkEnumeratePhysicalDevices;
   dispatch->dispatch_vkEnumeratePhysicalDeviceGroups =
      vkr_dispatch_vkEnumeratePhysicalDeviceGroups;
   dispatch->dispatch_vkEnumerateDeviceExtensionProperties =
      vkr_dispatch_vkEnumerateDeviceExtensionProperties;
   dispatch->dispatch_vkEnumerateDeviceLayerProperties = NULL;

   dispatch->dispatch_vkGetPhysicalDeviceFeatures =
      vkr_dispatch_vkGetPhysicalDeviceFeatures;
   dispatch->dispatch_vkGetPhysicalDeviceProperties =
      vkr_dispatch_vkGetPhysicalDeviceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFeatures2 =
      vkr_dispatch_vkGetPhysicalDeviceFeatures2;
   dispatch->dispatch_vkGetPhysicalDeviceProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceExternalBufferProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties;
   dispatch->dispatch_vkGetMemoryFdKHR = NULL;
   dispatch->dispatch_vkGetMemoryFdPropertiesKHR = NULL;
   dispatch->dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties;
   dispatch->dispatch_vkGetPhysicalDeviceExternalFenceProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR =
      vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR;

   /* VK_KHR_cooperative_matrix */
   dispatch->dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR =
      vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR;

   /* VK_KHR_fragment_shading_rate */
   dispatch->dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR =
      vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR;

   /* VK_EXT_sample_locations */
   dispatch->dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT =
      vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT;

   /* VK_EXT_descriptor_heap */
   dispatch->dispatch_vkGetPhysicalDeviceDescriptorSizeEXT =
      vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT;
}
