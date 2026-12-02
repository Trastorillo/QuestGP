# SDL3's Vulkan backend creates its pipelines without a pipeline cache
# ("TODO: enable pipeline caching"): the renderer's ~700 specialised TEV
# pipelines were compiled again at every start (on the Quest, three threads
# at full speed for three minutes, the game at half its rate meanwhile).
# This patches SDL_gpu_vulkan.c (in place, once: it looks for its marker) so
# graphics pipelines go through one VkPipelineCache kept in the file named by
# the environment variable OPENGP_VULKAN_PIPELINE_CACHE (the renderer sets it;
# without it nothing changes): read when the first pipeline is made after it
# is set, written now and then as pipelines are added (and when the device is
# destroyed). The driver ignores a file from another driver or GPU.
#
# Input: SDL3_VULKAN_SOURCE (the path of SDL_gpu_vulkan.c).

file(READ "${SDL3_VULKAN_SOURCE}" source)
string(FIND "${source}" "OPENGP_PIPELINE_CACHE" already)
if(NOT already EQUAL -1)
  return()
endif()

set(create_old "    // TODO: enable pipeline caching
    vulkanResult = renderer->vkCreateGraphicsPipelines(
        renderer->logicalDevice,
        VK_NULL_HANDLE,")
set(create_new "    vulkanResult = renderer->vkCreateGraphicsPipelines(
        renderer->logicalDevice,
        OPENGP_PipelineCache(renderer),")
string(FIND "${source}" "${create_old}" at)
if(at EQUAL -1)
  message(WARNING "SDL3 pipeline cache patch: vkCreateGraphicsPipelines call not found; not applied")
  return()
endif()
string(REPLACE "${create_old}" "${create_new}" source "${source}")

set(after_create "        &graphicsPipeline->pipeline);
")
string(FIND "${source}" "${after_create}" at)
if(at EQUAL -1)
  message(WARNING "SDL3 pipeline cache patch: pipeline creation end not found; not applied")
  return()
endif()
string(REPLACE "${after_create}" "${after_create}    OPENGP_PipelineAdded(renderer);
" source "${source}")

set(destroy_old "static void VULKAN_DestroyDevice(
    SDL_GPUDevice *device)
{")
set(helpers [=[
/* OPENGP_PIPELINE_CACHE: the graphics pipelines through one VkPipelineCache
   kept in the file $OPENGP_VULKAN_PIPELINE_CACHE (cmake/sdl3_pipeline_cache.cmake). */
static SDL_SpinLock opengp_cache_lock;
static VkPipelineCache opengp_cache = VK_NULL_HANDLE;
static int opengp_cache_added = 0;
static Uint64 opengp_cache_saved_at = 0;

static void OPENGP_SavePipelineCache(VulkanRenderer *renderer)
{
    const char *path = SDL_getenv("OPENGP_VULKAN_PIPELINE_CACHE");
    size_t size = 0;
    void *data;
    char tmp[1024];
    if (!path || !*path || opengp_cache == VK_NULL_HANDLE) {
        return;
    }
    if (renderer->vkGetPipelineCacheData(renderer->logicalDevice, opengp_cache, &size, NULL) != VK_SUCCESS || size == 0) {
        return;
    }
    data = SDL_malloc(size);
    if (!data) {
        return;
    }
    if (renderer->vkGetPipelineCacheData(renderer->logicalDevice, opengp_cache, &size, data) == VK_SUCCESS) {
        SDL_snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        if (SDL_SaveFile(tmp, data, size) && SDL_RenamePath(tmp, path)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_GPU, "pipeline cache: %u KB saved", (unsigned)(size / 1024));
        }
    }
    SDL_free(data);
}

static VkPipelineCache OPENGP_PipelineCache(VulkanRenderer *renderer)
{
    VkPipelineCache cache;
    SDL_LockSpinlock(&opengp_cache_lock);
    if (opengp_cache == VK_NULL_HANDLE) {
        const char *path = SDL_getenv("OPENGP_VULKAN_PIPELINE_CACHE");
        if (path && *path) {
            size_t size = 0;
            void *data = SDL_LoadFile(path, &size);
            VkPipelineCacheCreateInfo info;
            SDL_zero(info);
            info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
            info.initialDataSize = data ? size : 0;
            info.pInitialData = data;
            if (renderer->vkCreatePipelineCache(renderer->logicalDevice, &info, NULL, &opengp_cache) != VK_SUCCESS) {
                info.initialDataSize = 0;
                info.pInitialData = NULL;
                if (renderer->vkCreatePipelineCache(renderer->logicalDevice, &info, NULL, &opengp_cache) != VK_SUCCESS) {
                    opengp_cache = VK_NULL_HANDLE;
                }
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_GPU, "pipeline cache: %s, %u KB read", path, (unsigned)(data ? size / 1024 : 0));
            SDL_free(data);
            opengp_cache_saved_at = SDL_GetTicks();
        }
    }
    cache = opengp_cache;
    SDL_UnlockSpinlock(&opengp_cache_lock);
    return cache;
}

/* Saved after new pipelines, at most every 10 seconds (the file is large). */
static void OPENGP_PipelineAdded(VulkanRenderer *renderer)
{
    bool save = false;
    SDL_LockSpinlock(&opengp_cache_lock);
    if (opengp_cache != VK_NULL_HANDLE) {
        opengp_cache_added += 1;
        if (SDL_GetTicks() - opengp_cache_saved_at >= 10000) {
            save = true;
            opengp_cache_added = 0;
            opengp_cache_saved_at = SDL_GetTicks();
        }
    }
    SDL_UnlockSpinlock(&opengp_cache_lock);
    if (save) {
        OPENGP_SavePipelineCache(renderer);
    }
}

static void OPENGP_DestroyPipelineCache(VulkanRenderer *renderer)
{
    if (opengp_cache != VK_NULL_HANDLE) {
        if (opengp_cache_added > 0) {
            OPENGP_SavePipelineCache(renderer);
        }
        renderer->vkDestroyPipelineCache(renderer->logicalDevice, opengp_cache, NULL);
        opengp_cache = VK_NULL_HANDLE;
    }
}

]=])
string(FIND "${source}" "${destroy_old}" at)
if(at EQUAL -1)
  message(WARNING "SDL3 pipeline cache patch: VULKAN_DestroyDevice not found; not applied")
  return()
endif()
string(REPLACE "${destroy_old}" "${helpers}${destroy_old}" source "${source}")

set(device_old "    renderer->vkDestroyDevice(renderer->logicalDevice, NULL);")
string(REPLACE "${device_old}" "    OPENGP_DestroyPipelineCache(renderer);
${device_old}" source "${source}")

# The helpers are used before their definition (the creation comes first in
# the file): their prototypes right after VulkanRenderer's typedef.
set(proto_anchor "typedef struct VulkanRenderer VulkanRenderer;
")
string(FIND "${source}" "${proto_anchor}" at)
if(at EQUAL -1)
  message(WARNING "SDL3 pipeline cache patch: no place for the prototypes; not applied")
  return()
endif()
string(REPLACE "${proto_anchor}" "${proto_anchor}static VkPipelineCache OPENGP_PipelineCache(VulkanRenderer *renderer);
static void OPENGP_PipelineAdded(VulkanRenderer *renderer);
" source "${source}")

file(WRITE "${SDL3_VULKAN_SOURCE}" "${source}")
message(STATUS "SDL3: Vulkan pipeline cache patch applied")
