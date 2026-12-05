# SDL3's GPU API makes every texture itself: there is no way to give it an
# image whose memory lives elsewhere. The headset (Android) wants the eyes'
# pictures in AHardwareBuffers, so that the OpenXR layer's GLES context reads
# what Vulkan drew without the CPU copying it (WakerQuest does the same with
# Aurora/Dawn's shared texture memory). This patches SDL_gpu_vulkan.c (in
# place, once: it looks for its marker) so that SDL_CreateGPUTexture takes
# the pointer property "SDL.gpu.texture.create.android.hardware_buffer" (an
# AHardwareBuffer*): the VkImage is then created for that buffer and bound to
# its memory (VK_ANDROID_external_memory_android_hardware_buffer, which the
# device must have been created with: SDL_GPUVulkanOptions), and freed with
# the texture; it is never cycled. Without the property nothing changes, and
# on other platforms the patch adds nothing but a field.
#
# Input: SDL3_VULKAN_SOURCE (the path of SDL_gpu_vulkan.c).

file(READ "${SDL3_VULKAN_SOURCE}" source)

# Each replacement's text must be there exactly once; else nothing is written.
set(opengp_ahb_failed FALSE)
function(opengp_ahb_replace old new what)
  string(FIND "${source}" "${old}" first)
  string(FIND "${source}" "${old}" last REVERSE)
  if(first EQUAL -1 OR NOT first EQUAL last)
    message(WARNING "SDL3 AHardwareBuffer patch: ${what} not found once; not applied")
    set(opengp_ahb_failed TRUE PARENT_SCOPE)
    return()
  endif()
  string(REPLACE "${old}" "${new}" replaced "${source}")
  set(source "${replaced}" PARENT_SCOPE)
endfunction()

# 1. SDL 3.4.16 checks SDL_GPUVulkanOptions' device_extension_names against
# the GPU's but never enables them: the device is made with SDL's own
# extensions only. They are added to the device's (once each). Its own
# marker: OPENGP_DEVICE_EXTENSIONS.
string(FIND "${source}" "OPENGP_DEVICE_EXTENSIONS" already)
if(already EQUAL -1)
  set(extensions_old "    CreateDeviceExtensionArray(&renderer->supports, deviceExtensions);
")
  opengp_ahb_replace("    deviceExtensions = SDL_stack_alloc(
        const char *,
        deviceCreateInfo.enabledExtensionCount);
${extensions_old}" "    deviceExtensions = SDL_stack_alloc(
        const char *,
        deviceCreateInfo.enabledExtensionCount + features->additionalDeviceExtensionCount);
${extensions_old}    /* OPENGP_DEVICE_EXTENSIONS (cmake/sdl3_ahb.cmake): SDL_GPUVulkanOptions' device extensions, enabled */
    for (Uint32 opengpIdx = 0; opengpIdx < features->additionalDeviceExtensionCount; opengpIdx++) {
        const char *opengpName = features->additionalDeviceExtensionNames[opengpIdx];
        bool opengpHave = false;
        for (Uint32 opengpOld = 0; opengpOld < deviceCreateInfo.enabledExtensionCount; opengpOld++) {
            if (SDL_strcmp(deviceExtensions[opengpOld], opengpName) == 0) {
                opengpHave = true;
                break;
            }
        }
        if (!opengpHave) {
            deviceExtensions[deviceCreateInfo.enabledExtensionCount++] = opengpName;
        }
    }
" "the device's extension list")
  if(opengp_ahb_failed)
    return()
  endif()
  file(WRITE "${SDL3_VULKAN_SOURCE}" "${source}")
  message(STATUS "SDL3: Vulkan device extensions patch applied")
endif()

# 2. The textures on AHardwareBuffers. Marker: OPENGP_AHB_PROPERTY.
string(FIND "${source}" "OPENGP_AHB_PROPERTY" already)
if(NOT already EQUAL -1)
  return()
endif()

# The Android types (vulkan.h only has them with VK_USE_PLATFORM_ANDROID_KHR).
set(include_old "#include \"../../video/khronos/vulkan/vulkan.h\"
")
set(include_new "${include_old}#ifdef SDL_PLATFORM_ANDROID
#include <android/hardware_buffer.h>
#include \"../../video/khronos/vulkan/vulkan_android.h\"
#endif
")
opengp_ahb_replace("${include_old}" "${include_new}" "the Vulkan include")
if(opengp_ahb_failed)
  return()
endif()

# The memory of an imported image (not the allocator's).
set(field_old "    VkImageView fullView; // used for samplers and storage reads
")
opengp_ahb_replace("${field_old}" "${field_old}    VkDeviceMemory opengpExternalMemory; // OPENGP_AHB: an AHardwareBuffer's, freed with the image
" "VulkanTexture's fields")
if(opengp_ahb_failed)
  return()
endif()

set(helper [=[
/* OPENGP_AHB (cmake/sdl3_ahb.cmake): the texture's image on an AHardwareBuffer's memory. */
#define OPENGP_AHB_PROPERTY "SDL.gpu.texture.create.android.hardware_buffer"
#ifdef SDL_PLATFORM_ANDROID
static bool OPENGP_CreateAHBImage(
    VulkanRenderer *renderer,
    const SDL_GPUTextureCreateInfo *createinfo,
    VkImageCreateInfo *imageCreateInfo,
    VulkanTexture *texture)
{
    AHardwareBuffer *buffer = (AHardwareBuffer *)SDL_GetPointerProperty(createinfo->props, OPENGP_AHB_PROPERTY, NULL);
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getProperties =
        (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)renderer->vkGetDeviceProcAddr(
            renderer->logicalDevice, "vkGetAndroidHardwareBufferPropertiesANDROID");
    VkAndroidHardwareBufferFormatPropertiesANDROID formatProperties;
    VkAndroidHardwareBufferPropertiesANDROID properties;
    VkExternalMemoryImageCreateInfo external;
    VkImportAndroidHardwareBufferInfoANDROID import;
    VkMemoryDedicatedAllocateInfo dedicated;
    VkMemoryAllocateInfo allocate;
    VkResult result;
    Uint32 type = 0;

    if (!buffer || !getProperties) {
        SDL_SetError("AHardwareBuffer import: VK_ANDROID_external_memory_android_hardware_buffer is not enabled");
        return false;
    }
    SDL_zero(formatProperties);
    formatProperties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    SDL_zero(properties);
    properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    properties.pNext = &formatProperties;
    result = getProperties(renderer->logicalDevice, buffer, &properties);
    if (result != VK_SUCCESS || properties.memoryTypeBits == 0) {
        SDL_SetError("AHardwareBuffer import: vkGetAndroidHardwareBufferPropertiesANDROID failed (%d)", (int)result);
        return false;
    }
    if (formatProperties.format != imageCreateInfo->format) {
        SDL_SetError("AHardwareBuffer import: the buffer's format (%d) is not the texture's (%d)",
                     (int)formatProperties.format, (int)imageCreateInfo->format);
        return false;
    }

    SDL_zero(external);
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.pNext = imageCreateInfo->pNext;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    imageCreateInfo->pNext = &external;
    result = renderer->vkCreateImage(renderer->logicalDevice, imageCreateInfo, NULL, &texture->image);
    imageCreateInfo->pNext = external.pNext;
    if (result != VK_SUCCESS) {
        texture->image = VK_NULL_HANDLE;
        SDL_SetError("AHardwareBuffer import: vkCreateImage failed (%d)", (int)result);
        return false;
    }

    while (!(properties.memoryTypeBits & (1u << type))) {
        type += 1;
    }
    SDL_zero(import);
    import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    import.buffer = buffer;
    SDL_zero(dedicated);
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.pNext = &import;
    dedicated.image = texture->image;
    SDL_zero(allocate);
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.pNext = &dedicated;
    allocate.allocationSize = properties.allocationSize;
    allocate.memoryTypeIndex = type;
    result = renderer->vkAllocateMemory(renderer->logicalDevice, &allocate, NULL, &texture->opengpExternalMemory);
    if (result != VK_SUCCESS) {
        texture->opengpExternalMemory = VK_NULL_HANDLE;
        SDL_SetError("AHardwareBuffer import: vkAllocateMemory failed (%d)", (int)result);
        return false;
    }
    result = renderer->vkBindImageMemory(renderer->logicalDevice, texture->image, texture->opengpExternalMemory, 0);
    if (result != VK_SUCCESS) {
        SDL_SetError("AHardwareBuffer import: vkBindImageMemory failed (%d)", (int)result);
        return false;
    }
    return true;
}
#endif

]=])
set(create_anchor "static VulkanTexture *VULKAN_INTERNAL_CreateTexture(
    VulkanRenderer *renderer,
    const SDL_GPUTextureCreateInfo *createinfo)
{")
opengp_ahb_replace("${create_anchor}" "${helper}${create_anchor}" "VULKAN_INTERNAL_CreateTexture")
if(opengp_ahb_failed)
  return()
endif()

# The image: the buffer's, or made and bound by SDL's allocator as before.
set(image_old "    vulkanResult = renderer->vkCreateImage(
        renderer->logicalDevice,
        &imageCreateInfo,
        NULL,
        &texture->image);
")
set(image_new "#ifdef SDL_PLATFORM_ANDROID
    if (SDL_GetPointerProperty(createinfo->props, OPENGP_AHB_PROPERTY, NULL)) {
        if (!OPENGP_CreateAHBImage(renderer, createinfo, &imageCreateInfo, texture)) {
            VULKAN_INTERNAL_DestroyTexture(renderer, texture);
            return NULL;
        }
    } else
#endif
    {
${image_old}")
opengp_ahb_replace("${image_old}" "${image_new}" "the texture's vkCreateImage")
if(opengp_ahb_failed)
  return()
endif()
set(bound_old "    texture->usedRegion->vulkanTexture = texture; // lol
")
opengp_ahb_replace("${bound_old}" "${bound_old}    }
" "the texture's memory binding")
if(opengp_ahb_failed)
  return()
endif()

# Freed after the image.
set(destroy_old "    if (texture->usedRegion) {
        VULKAN_INTERNAL_RemoveMemoryUsedRegion(
            renderer,
            texture->usedRegion);
    }
")
opengp_ahb_replace("${destroy_old}" "    if (texture->opengpExternalMemory) {
        renderer->vkFreeMemory(renderer->logicalDevice, texture->opengpExternalMemory, NULL);
    }

${destroy_old}" "VULKAN_INTERNAL_DestroyTexture's memory release")
if(opengp_ahb_failed)
  return()
endif()

# Never cycled: the image is the buffer's.
opengp_ahb_replace("    container->canBeCycled = true;
" "    container->canBeCycled = !SDL_HasProperty(createinfo->props, OPENGP_AHB_PROPERTY);
" "the texture container's cycling")
if(opengp_ahb_failed)
  return()
endif()

file(WRITE "${SDL3_VULKAN_SOURCE}" "${source}")
message(STATUS "SDL3: Vulkan AHardwareBuffer texture patch applied")
