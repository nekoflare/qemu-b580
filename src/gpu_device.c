// Vulkan, for shaders and nothing else: its loader is opened when somebody
// says --gpu, so that the card is built and runs without it. (Without its
// headers it's built without all this.) What it needs is Vulkan 1.3 with
// addresses of buffers and integers of 8 to 64 bits, and memory of the CPU's
// that's given to the GPU where it is (VK_EXT_external_memory_host).
//
// The device's a guest here: a queue for computing alone where there's one,
// at a low priority, so that the desktop's own drawing comes first.
#define _GNU_SOURCE
#include "gpu_device.h"
#include "gpu_cache.h"
#include "guc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if __has_include(<vulkan/vulkan_core.h>)
#include <dlfcn.h>
#include <time.h>
#include <vulkan/vulkan_core.h>

/** How long something may take before it counts as lost. (The kernel's driver gives up earlier, and says so.) */
enum { FLIGHTS = 4, PATIENCE_S = 20, PUSH_MOST = 176 };
_Static_assert(sizeof(struct gpu_push) <= PUSH_MOST, "push constants don't fit");
#define FUNCTIONS(f)                                                                                                                 \
  f(DestroyDevice) f(GetDeviceQueue) f(CreateBuffer) f(DestroyBuffer) f(GetBufferMemoryRequirements) f(AllocateMemory) f(FreeMemory) \
  f(BindBufferMemory) f(MapMemory) f(GetBufferDeviceAddress) f(CreateShaderModule) f(DestroyShaderModule) f(CreatePipelineLayout)    \
  f(DestroyPipelineLayout) f(CreateComputePipelines) f(DestroyPipeline) f(CreateCommandPool) f(DestroyCommandPool)                   \
  f(CreatePipelineCache) f(DestroyPipelineCache) f(GetPipelineCacheData)                                                             \
  f(AllocateCommandBuffers) f(BeginCommandBuffer) f(EndCommandBuffer) f(ResetCommandBuffer) f(CmdPipelineBarrier) f(CmdCopyBuffer)   \
  f(CmdBindPipeline) f(CmdPushConstants) f(CmdDispatch) f(CreateSemaphore) f(DestroySemaphore) f(WaitSemaphores) f(QueueSubmit)      \
  f(CreateQueryPool) f(DestroyQueryPool) f(CmdResetQueryPool) f(CmdWriteTimestamp) f(GetQueryPoolResults) f(DeviceWaitIdle)          \
  f(GetMemoryHostPointerPropertiesEXT)

/** $GPU_TIMES: how long each dispatch takes, by its pipeline. */
enum { MARKS_MOST = 512, NAMES_MOST = 1024 };
struct marks {
  VkQueryPool pool;
  /** What each time of a submission is of: a pipeline, or NULL: copies. */
  const void *of[FLIGHTS][MARKS_MOST];
  u32 n[FLIGHTS];
  struct {
    const void *what;
    char name[64];
    u64 ns, times, groups;
  } names[NAMES_MOST];
  _Atomic u32 names_n;
};
struct gpu_device {
  /** llvmpipe's: another one of the same, for compiling (warm_up()). */
  struct gpu_device *other;
  bool is_other;
  void *library;
  PFN_vkGetInstanceProcAddr get;
  VkInstance instance;
  VkDebugUtilsMessengerEXT messenger;
  VkPhysicalDevice physical;
  VkDevice device;
#define F(name) PFN_vk##name name;
  FUNCTIONS(F)
#undef F
  char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
  bool cpu;
  struct gpu_can can;
  VkPhysicalDeviceMemoryProperties memory;
  double tick;
  VkQueue queue;
  VkPipelineLayout layout;
  VkCommandPool pool;
  /** What's been submitted: command buffers in turn, and the last number. */
  VkCommandBuffer flights[FLIGHTS];
  VkSemaphore done;
  VkQueryPool times;
  struct marks *marks;
  u64 number;
  bool together, began;
  const char *_Atomic lost;
  _Atomic u32 mistakes;
  /** What the driver is, for what's kept of it on disk. */
  struct maker {
    u32 vendor, device, version, push;
    u8 uuid[VK_UUID_SIZE];
  } maker;
  /** Pipelines: how many were on disk, how many weren't, and how long those took, in ns. */
  _Atomic u32 kept, compiled;
  _Atomic u64 compiling;
};

static u64 clock_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
static bool fine(struct gpu_device *d, VkResult r, const char *what) {
  if (r == VK_SUCCESS) return true;
  if (r == VK_ERROR_DEVICE_LOST || r == VK_TIMEOUT) d->lost = what;
  return false;
}
static VkBool32 told(VkDebugUtilsMessageSeverityFlagBitsEXT how, VkDebugUtilsMessageTypeFlagsEXT kinds, const VkDebugUtilsMessengerCallbackDataEXT *m,
                     void *arg) {
  struct gpu_device *d = arg;
  fprintf(stderr, "Vulkan: %s\n", m->pMessage);
  if (how & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) d->mistakes++;
  return VK_FALSE;
}

/** Whether all of these are among what's there. */
static bool has(const VkExtensionProperties *all, u32 n, const char *name) {
  for (u32 i = 0; i < n; i++)
    if (strcmp(all[i].extensionName, name) == 0) return true;
  return false;
}
static PFN_vkVoidFunction of(struct gpu_device *d, const char *name) { return d->get(d->instance, name); }

static bool instance(struct gpu_device *d, char *why, size_t n) {
  d->library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (d->library == NULL) {
    snprintf(why, n, "Vulkan's loader isn't there (libvulkan.so.1)");
    return false;
  }
  d->get = (PFN_vkGetInstanceProcAddr)dlsym(d->library, "vkGetInstanceProcAddr");
  const PFN_vkCreateInstance create = d->get == NULL ? NULL : (PFN_vkCreateInstance)d->get(NULL, "vkCreateInstance");
  if (create == NULL) {
    snprintf(why, n, "Vulkan's loader has no vkCreateInstance");
    return false;
  }
  const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "b580", .apiVersion = VK_API_VERSION_1_3};
  const VkDebugUtilsMessengerCreateInfoEXT debug = {
      .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
      .pfnUserCallback = told,
      .pUserData = d};
  static const char *const layer[] = {"VK_LAYER_KHRONOS_validation"}, *const extension[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
  const bool looked = getenv("GPU_VALIDATE") != NULL;
  const VkInstanceCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstanceCreateInfo strict = plain;
  strict.pNext = &debug;
  strict.enabledLayerCount = strict.enabledExtensionCount = 1;
  strict.ppEnabledLayerNames = layer;
  strict.ppEnabledExtensionNames = extension;
  VkResult r = looked ? create(&strict, NULL, &d->instance) : VK_INCOMPLETE;
  if (looked && r != VK_SUCCESS) fprintf(stderr, "Vulkan's validation layer isn't there: it goes without\n");
  const bool strictly = r == VK_SUCCESS;
  if (!strictly) r = create(&plain, NULL, &d->instance);
  if (r != VK_SUCCESS) {
    snprintf(why, n, "Vulkan doesn't start (%d)", r);
    d->instance = NULL;
    return false;
  }
  if (strictly) {
    const PFN_vkCreateDebugUtilsMessengerEXT messenger = (PFN_vkCreateDebugUtilsMessengerEXT)of(d, "vkCreateDebugUtilsMessengerEXT");
    if (messenger != NULL) messenger(d->instance, &debug, NULL, &d->messenger);
  }
  return true;
}

/** Everything that's asked of a device, and what it's asked for if it can. One struct behind another, as Vulkan has it. */
struct features {
  VkPhysicalDeviceFeatures2 base;
  VkPhysicalDeviceVulkan11Features v11;
  VkPhysicalDeviceVulkan12Features v12;
  VkPhysicalDeviceVulkan13Features v13;
  VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atomics;
  VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT more_atomics;
  VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR layout;
#ifdef VK_KHR_shader_fma
  VkPhysicalDeviceShaderFmaFeaturesKHR fma;
#endif
};
static void chain(struct features *f, const VkExtensionProperties *e, u32 n) {
  memset(f, 0, sizeof *f);
  f->base.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  f->base.pNext = &f->v11;
  f->v11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  f->v11.pNext = &f->v12;
  f->v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  f->v12.pNext = &f->v13;
  f->v13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  void **next = &f->v13.pNext;
  if (has(e, n, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME)) {
    f->atomics.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
    *next = &f->atomics;
    next = &f->atomics.pNext;
  }
  if (has(e, n, VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME)) {
    f->more_atomics.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT;
    *next = &f->more_atomics;
    next = &f->more_atomics.pNext;
  }
  if (has(e, n, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME)) {
    f->layout.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR;
    *next = &f->layout;
    next = &f->layout.pNext;
  }
#ifdef VK_KHR_shader_fma
  if (has(e, n, VK_KHR_SHADER_FMA_EXTENSION_NAME)) {
    f->fma.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR;
    *next = &f->fma;
  }
#endif
}
/** Leaves of what the device can do what's used here. NULL, or what it lacks. */
static const char *wanted(struct features *f, struct gpu_can *can) {
  const struct features h = *f;
#define NEED(where, what) \
  if (!h.where.what) return #what; \
  f->where.what = VK_TRUE
#define LIKE(where, what) f->where.what = h.where.what
  // (Only the flags are cleared, not how one struct leads to the next.)
#define CLEAR(s) memset((u8 *)&(s) + sizeof(VkBaseOutStructure), 0, sizeof(s) - sizeof(VkBaseOutStructure))
  CLEAR(f->base);
  CLEAR(f->v11);
  CLEAR(f->v12);
  CLEAR(f->v13);
  CLEAR(f->atomics);
  CLEAR(f->more_atomics);
  CLEAR(f->layout);
  NEED(base, features.shaderInt16);
  NEED(base, features.shaderInt64);
  NEED(v11, storageBuffer16BitAccess);
  NEED(v12, storageBuffer8BitAccess);
  NEED(v12, shaderInt8);
  NEED(v12, shaderFloat16);
  NEED(v12, bufferDeviceAddress);
  NEED(v12, timelineSemaphore);
  NEED(v13, subgroupSizeControl);
  LIKE(v13, computeFullSubgroups);
  LIKE(v13, maintenance4);
  LIKE(base, features.shaderFloat64);
  LIKE(v12, shaderBufferInt64Atomics);
  LIKE(v12, shaderSharedInt64Atomics);
  LIKE(v12, shaderSubgroupExtendedTypes);
  LIKE(v12, vulkanMemoryModel);
  LIKE(v12, vulkanMemoryModelDeviceScope);
  LIKE(atomics, shaderBufferFloat32AtomicAdd);
  LIKE(more_atomics, shaderBufferFloat32AtomicMinMax);
  LIKE(layout, workgroupMemoryExplicitLayout);
  LIKE(layout, workgroupMemoryExplicitLayout8BitAccess);
  LIKE(layout, workgroupMemoryExplicitLayout16BitAccess);
#undef NEED
#undef LIKE
#undef CLEAR
  if (!h.v13.computeFullSubgroups) can->subgroup_least = can->subgroup_most = 0;
  can->float64 = h.base.features.shaderFloat64;
  can->atomics64 = h.v12.shaderBufferInt64Atomics;
  can->shared_atomics64 = h.v12.shaderSharedInt64Atomics;
  can->float_add = h.atomics.shaderBufferFloat32AtomicAdd;
  can->float_min_max = h.more_atomics.shaderBufferFloat32AtomicMinMax;
  can->shared_bytes = h.layout.workgroupMemoryExplicitLayout && h.layout.workgroupMemoryExplicitLayout8BitAccess &&
                      h.layout.workgroupMemoryExplicitLayout16BitAccess;
#ifdef VK_KHR_shader_fma
  can->fma16 = h.fma.shaderFmaFloat16;
  can->fma32 = h.fma.shaderFmaFloat32;
  can->fma64 = h.fma.shaderFmaFloat64;
#endif
  return NULL;
}
static void floats(struct gpu_can *can, const VkPhysicalDeviceFloatControlsProperties *f) {
  can->flushes32 = f->shaderDenormFlushToZeroFloat32;
  can->keeps32 = f->shaderDenormPreserveFloat32;
  can->to_zero32 = f->shaderRoundingModeRTZFloat32;
  can->to_even32 = f->shaderRoundingModeRTEFloat32;
  can->exact32 = f->shaderSignedZeroInfNanPreserveFloat32;
  can->flushes16 = f->shaderDenormFlushToZeroFloat16;
  can->keeps16 = f->shaderDenormPreserveFloat16;
  can->to_zero16 = f->shaderRoundingModeRTZFloat16;
  can->to_even16 = f->shaderRoundingModeRTEFloat16;
  can->exact16 = f->shaderSignedZeroInfNanPreserveFloat16;
  can->flushes64 = f->shaderDenormFlushToZeroFloat64;
  can->keeps64 = f->shaderDenormPreserveFloat64;
  can->to_zero64 = f->shaderRoundingModeRTZFloat64;
  can->to_even64 = f->shaderRoundingModeRTEFloat64;
  can->exact64 = f->shaderSignedZeroInfNanPreserveFloat64;
  can->apart_denormals = f->denormBehaviorIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
  can->apart_rounding = f->roundingModeIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
}

/** Whether a name has that in it, whatever's capital. */
static bool named(const char *name, const char *part) { return strcasestr(name, part) != NULL; }

static bool device(struct gpu_device *d, const char *name, char *why, size_t n) {
  const PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)of(d, "vkEnumeratePhysicalDevices");
  const PFN_vkGetPhysicalDeviceProperties2 properties = (PFN_vkGetPhysicalDeviceProperties2)of(d, "vkGetPhysicalDeviceProperties2");
  const PFN_vkGetPhysicalDeviceFeatures2 features = (PFN_vkGetPhysicalDeviceFeatures2)of(d, "vkGetPhysicalDeviceFeatures2");
  const PFN_vkGetPhysicalDeviceMemoryProperties memory = (PFN_vkGetPhysicalDeviceMemoryProperties)of(d, "vkGetPhysicalDeviceMemoryProperties");
  const PFN_vkGetPhysicalDeviceQueueFamilyProperties families =
      (PFN_vkGetPhysicalDeviceQueueFamilyProperties)of(d, "vkGetPhysicalDeviceQueueFamilyProperties");
  const PFN_vkEnumerateDeviceExtensionProperties extensions = (PFN_vkEnumerateDeviceExtensionProperties)of(d, "vkEnumerateDeviceExtensionProperties");
  const PFN_vkCreateDevice create = (PFN_vkCreateDevice)of(d, "vkCreateDevice");
  const PFN_vkGetDeviceProcAddr get = (PFN_vkGetDeviceProcAddr)of(d, "vkGetDeviceProcAddr");
  VkPhysicalDevice all[16];
  u32 many = COUNT(all);
  const VkResult r = enumerate(d->instance, &many, all);
  if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || many == 0) {
    snprintf(why, n, "Vulkan has no GPU");
    return false;
  }
  int best = 0;
  for (u32 i = 0; i < many; i++) {
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties(all[i], &p);
    const VkPhysicalDeviceType type = p.properties.deviceType;
    int good = type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : type == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
    // (The CPU as a GPU is of use for a test, and only then.)
    if (name != NULL) good = named(p.properties.deviceName, name) ? 1 : 0;
    if (good <= best) continue;
    best = good;
    d->physical = all[i];
  }
  if (best == 0) {
    snprintf(why, n, name != NULL ? "Vulkan has no GPU of the name %s" : "Vulkan has no GPU%s", name != NULL ? name : "");
    return false;
  }

  VkPhysicalDeviceSubgroupSizeControlProperties sizes = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
  VkPhysicalDeviceFloatControlsProperties float_controls = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES, .pNext = &sizes};
  VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &float_controls};
  properties(d->physical, &p);
  snprintf(d->name, sizeof d->name, "%s", p.properties.deviceName);
  d->cpu = p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
  d->tick = (double)p.properties.limits.timestampPeriod;
  d->maker = (struct maker){p.properties.vendorID, p.properties.deviceID, p.properties.driverVersion, PUSH_MOST, {0}};
  memcpy(d->maker.uuid, p.properties.pipelineCacheUUID, VK_UUID_SIZE);
  if (p.properties.apiVersion < VK_API_VERSION_1_3) {
    snprintf(why, n, "%s has no Vulkan 1.3", d->name);
    return false;
  }
  if (p.properties.limits.maxPushConstantsSize < PUSH_MOST) {
    snprintf(why, n, "%s has room for %u bytes of push constants, and %u are needed", d->name, p.properties.limits.maxPushConstantsSize, PUSH_MOST);
    return false;
  }
  struct gpu_can *can = &d->can;
  can->cpu = d->cpu;
  can->invocations = p.properties.limits.maxComputeWorkGroupInvocations;
  if (p.properties.limits.maxComputeWorkGroupSize[0] < can->invocations) can->invocations = p.properties.limits.maxComputeWorkGroupSize[0];
  can->shared = p.properties.limits.maxComputeSharedMemorySize;
  can->subgroup_least = sizes.minSubgroupSize;
  can->subgroup_most = sizes.maxSubgroupSize;
  floats(can, &float_controls);

  u32 count = 0;
  extensions(d->physical, NULL, &count, NULL);
  VkExtensionProperties *there = calloc(count + 1, sizeof *there);
  if (there == NULL) bug("no memory");
  extensions(d->physical, NULL, &count, there);
  struct features f;
  chain(&f, there, count);
  features(d->physical, &f.base);
  const char *lacks = has(there, count, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) ? wanted(&f, can) : VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
  if (lacks != NULL) {
    snprintf(why, n, "%s lacks %s", d->name, lacks);
    free(there);
    return false;
  }
  static const char *const LIKED[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
                                      VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME,
#ifdef VK_KHR_shader_fma
                                      VK_KHR_SHADER_FMA_EXTENSION_NAME,
#endif
                                      VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME};
  const char *asked[COUNT(LIKED)];
  u32 asked_n = 0;
  for (u32 i = 0; i < COUNT(LIKED); i++)
    if (has(there, count, LIKED[i])) asked[asked_n++] = LIKED[i];
  const bool priorities = has(there, count, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
  free(there);

  // One that computes and doesn't draw, if there's one: the desktop's work is in the other's.
  VkQueueFamilyProperties family[16];
  u32 families_n = COUNT(family), queue = ONES;
  families(d->physical, &families_n, family);
  for (u32 i = 0; i < families_n; i++) {
    if (!(family[i].queueFlags & VK_QUEUE_COMPUTE_BIT) || family[i].timestampValidBits == 0) continue;
    if (queue == ONES || (!(family[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (family[queue].queueFlags & VK_QUEUE_GRAPHICS_BIT))) queue = i;
  }
  if (queue == ONES) {
    snprintf(why, n, "%s has no queue to compute with", d->name);
    return false;
  }
  const float one = 1;
  const VkDeviceQueueGlobalPriorityCreateInfoKHR low = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,
                                                        .globalPriority = VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR};
  VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .pNext = priorities ? &low : NULL, .queueFamilyIndex = queue,
                               .queueCount = 1, .pQueuePriorities = &one};
  const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f.base, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                                   .enabledExtensionCount = asked_n, .ppEnabledExtensionNames = asked};
  VkResult made = create(d->physical, &info, NULL, &d->device);
  if (made != VK_SUCCESS && priorities) {
    q.pNext = NULL;
    made = create(d->physical, &info, NULL, &d->device);
  }
  if (made != VK_SUCCESS) {
    d->device = NULL;
    snprintf(why, n, "%s can't be had (%d)", d->name, made);
    return false;
  }
#define F(name) d->name = (PFN_vk##name)get(d->device, "vk" #name);
  FUNCTIONS(F)
#undef F
#define F(name) || d->name == NULL
  if (false FUNCTIONS(F)) {
#undef F
    snprintf(why, n, "%s lacks functions of Vulkan 1.3", d->name);
    return false;
  }
  memory(d->physical, &d->memory);
  d->GetDeviceQueue(d->device, queue, 0, &d->queue);

  const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, PUSH_MOST};
  const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
  const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                        .queueFamilyIndex = queue};
  const VkSemaphoreTypeCreateInfo timeline = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
  const VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &timeline};
  const VkQueryPoolCreateInfo times = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * FLIGHTS};
  bool good = d->CreatePipelineLayout(d->device, &layout, NULL, &d->layout) == VK_SUCCESS;
  good = good && d->CreateCommandPool(d->device, &pool, NULL, &d->pool) == VK_SUCCESS;
  good = good && d->CreateSemaphore(d->device, &semaphore, NULL, &d->done) == VK_SUCCESS;
  good = good && d->CreateQueryPool(d->device, &times, NULL, &d->times) == VK_SUCCESS;
  if (good && getenv("GPU_TIMES") != NULL && (d->marks = calloc(1, sizeof *d->marks)) != NULL) {
    const VkQueryPoolCreateInfo marks = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = MARKS_MOST * FLIGHTS};
    good = d->CreateQueryPool(d->device, &marks, NULL, &d->marks->pool) == VK_SUCCESS;
    d->marks->names_n = 1;
    strcpy(d->marks->names[0].name, "copies");
  }
  if (good) {
    const VkCommandBufferAllocateInfo flights = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = d->pool,
                                                 .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = FLIGHTS};
    good = d->AllocateCommandBuffers(d->device, &flights, d->flights) == VK_SUCCESS;
  }
  if (!good) snprintf(why, n, "%s has no memory for a queue", d->name);
  return good;
}

struct gpu_device *gpu_device_open(const char *name, char *why, size_t n) {
  struct gpu_device *d = calloc(1, sizeof *d);
  if (d == NULL) bug("no memory");
  if (instance(d, why, n) && device(d, name, why, n)) return d;
  gpu_device_close(d);
  return NULL;
}
void gpu_device_close(struct gpu_device *d) {
  if (d == NULL) return;
  gpu_device_close(d->other);
  if (d->device != NULL) {
    // (Of one that's lost nothing is to be waited for.)
    if (d->lost == NULL && d->DeviceWaitIdle != NULL) d->DeviceWaitIdle(d->device);
    if (d->times != VK_NULL_HANDLE) d->DestroyQueryPool(d->device, d->times, NULL);
    if (d->marks != NULL) d->DestroyQueryPool(d->device, d->marks->pool, NULL);
    free(d->marks);
    if (d->done != VK_NULL_HANDLE) d->DestroySemaphore(d->device, d->done, NULL);
    if (d->pool != VK_NULL_HANDLE) d->DestroyCommandPool(d->device, d->pool, NULL);
    if (d->layout != VK_NULL_HANDLE) d->DestroyPipelineLayout(d->device, d->layout, NULL);
    if (d->DestroyDevice != NULL) d->DestroyDevice(d->device, NULL);
  }
  if (d->instance != NULL) {
    const PFN_vkDestroyDebugUtilsMessengerEXT messenger = (PFN_vkDestroyDebugUtilsMessengerEXT)of(d, "vkDestroyDebugUtilsMessengerEXT");
    if (d->messenger != VK_NULL_HANDLE && messenger != NULL) messenger(d->instance, d->messenger, NULL);
    const PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)of(d, "vkDestroyInstance");
    if (destroy != NULL) destroy(d->instance, NULL);
  }
  // (The library stays: a driver's threads may still be on their way out of it.)
  free(d);
}
const char *gpu_device_name(const struct gpu_device *d) { return d->name; }
const struct gpu_can *gpu_device_can(const struct gpu_device *d) { return &d->can; }
const char *gpu_device_lost(const struct gpu_device *d) { return d->lost; }
void gpu_device_lose(struct gpu_device *d, const char *why) { d->lost = why; }
u32 gpu_device_mistakes(const struct gpu_device *d) { return d->mistakes; }
bool gpu_device_is_cpu(const struct gpu_device *d) { return d->cpu; }

// ---------------------------------------------------------------- memory

/** The first type of memory that may be had, of those in `types`, and has all of these. */
static u32 type_of(const struct gpu_device *d, u32 types, VkMemoryPropertyFlags flags) {
  for (u32 i = 0; i < d->memory.memoryTypeCount; i++)
    if ((types >> i & 1) != 0 && (d->memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
  return ONES;
}
static bool buffer(struct gpu_device *d, struct gpu_buffer *b, u64 size, void *from, enum gpu_home home) {
  *b = (struct gpu_buffer){.size = size, .map = from};
  if (d->lost != NULL) return false;
  const VkExternalMemoryBufferCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
  const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                   .pNext = from != NULL ? &external : NULL,
                                   .size = size,
                                   .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer made;
  if (!fine(d, d->CreateBuffer(d->device, &info, NULL, &made), "making a buffer")) return false;
  b->buffer = made;
  VkMemoryRequirements needs;
  d->GetBufferMemoryRequirements(d->device, made, &needs);
  u32 type;
  if (from != NULL) {
    VkMemoryHostPointerPropertiesEXT p = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    d->GetMemoryHostPointerPropertiesEXT(d->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, from, &p);
    type = type_of(d, needs.memoryTypeBits & p.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  } else {
    const VkMemoryPropertyFlags both = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    type = home == GPU_NEAR ? type_of(d, needs.memoryTypeBits, both | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                            : type_of(d, needs.memoryTypeBits, both | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (type == ONES) type = type_of(d, needs.memoryTypeBits, both);
  }
  if (type == ONES || (from != NULL && needs.size > size)) return false;
  const VkImportMemoryHostPointerInfoEXT import = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = from};
  const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = from != NULL ? &import : NULL,
                                           .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
  const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags, .allocationSize = from != NULL ? size : needs.size,
                                         .memoryTypeIndex = type};
  VkDeviceMemory memory;
  if (!fine(d, d->AllocateMemory(d->device, &allocate, NULL, &memory), "taking memory")) return false;
  b->memory = memory;
  if (!fine(d, d->BindBufferMemory(d->device, made, memory, 0), "giving a buffer memory")) return false;
  if (from == NULL && !fine(d, d->MapMemory(d->device, memory, 0, VK_WHOLE_SIZE, 0, &b->map), "mapping memory")) return false;
  const VkBufferDeviceAddressInfo address = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = made};
  b->at = d->GetBufferDeviceAddress(d->device, &address);
  return b->at != 0;
}
bool gpu_buffer_new(struct gpu_device *d, struct gpu_buffer *b, u64 size, enum gpu_home home) {
  if (buffer(d, b, size, NULL, home)) return true;
  gpu_buffer_free(d, b);
  return false;
}
bool gpu_buffer_import(struct gpu_device *d, struct gpu_buffer *b, void *at, u64 size) {
  if (buffer(d, b, size, at, GPU_FAR)) return true;
  gpu_buffer_free(d, b);
  return false;
}
void gpu_buffer_free(struct gpu_device *d, struct gpu_buffer *b) {
  if (b->buffer != NULL) d->DestroyBuffer(d->device, b->buffer, NULL);
  if (b->memory != NULL) d->FreeMemory(d->device, b->memory, NULL);
  *b = (struct gpu_buffer){0};
}

// ------------------------------------------------------------- pipelines

/** What a pipeline is called on disk: by all that it comes from. */
static void name_of(const struct gpu_device *d, const u32 *words, u32 count, u32 subgroup, const u32 *constants, u32 constants_n, u8 name[32]) {
  struct {
    struct maker maker;
    u32 subgroup, count, constants_n, constants[8];
    u8 words[32];
  } all;
  memset(&all, 0, sizeof all);
  all.maker = d->maker;
  all.subgroup = subgroup;
  all.count = count;
  all.constants_n = constants_n;
  if (constants_n != 0) memcpy(all.constants, constants, constants_n * 4);
  sha256(words, count * 4ull, all.words);
  sha256(&all, sizeof all, name);
}
/** Whether that's of this driver, as Vulkan has it say at the beginning: a driver is to look, too, but some would rather crash. */
static bool of_driver(const struct gpu_device *d, const void *data, u64 n) {
  VkPipelineCacheHeaderVersionOne h;
  if (n < sizeof h) return false;
  memcpy(&h, data, sizeof h);
  return h.headerSize == sizeof h && h.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && h.vendorID == d->maker.vendor && h.deviceID == d->maker.device &&
         memcmp(h.pipelineCacheUUID, d->maker.uuid, VK_UUID_SIZE) == 0;
}
static void keep(struct gpu_device *d, VkPipelineCache cache, const u8 name[32]) {
  size_t n = 0;
  if (d->GetPipelineCacheData(d->device, cache, &n, NULL) != VK_SUCCESS || n <= sizeof(VkPipelineCacheHeaderVersionOne) + 16) return;
  void *const data = malloc(n);
  // (Some keep nothing, llvmpipe for one.)
  if (data != NULL && d->GetPipelineCacheData(d->device, cache, &n, data) == VK_SUCCESS && of_driver(d, data, n)) gpu_cache_put(name, data, n);
  free(data);
}
void gpu_device_pipelines(const struct gpu_device *d, u32 *kept, u32 *compiled, u64 *ns) {
  *kept = d->kept;
  *compiled = d->compiled;
  *ns = d->compiling;
}
/**
 * llvmpipe compiles a shader when it's first dispatched, in the queue's own thread, which may be a minute for a large one: whatever else was
 * submitted waits for that, and so would a guest. But it keeps what it compiled on disk. So that's done by another device, which has nothing else to do.
 */
static void warm_up(struct gpu_device *d, const u32 *words, u32 count, u32 subgroup, const u32 *constants, u32 constants_n) {
  static const u8 nothing[PUSH_MOST];
  char why[200];
  if (d->other == NULL && (d->other = gpu_device_open(d->name, why, sizeof why)) == NULL) return;
  struct gpu_device *const o = d->other;
  o->is_other = true;
  struct gpu_pipeline *const p = gpu_pipeline_new(o, words, count, subgroup, constants, constants_n);
  if (p != NULL && gpu_begin(o)) {
    gpu_dispatch(o, p, nothing, sizeof nothing, 0);
    gpu_wait(o, gpu_submit(o), NULL);
  }
  gpu_pipeline_free(o, p);
}
struct gpu_pipeline *gpu_pipeline_new(struct gpu_device *d, const u32 *words, u32 count, u32 subgroup, const u32 *constants, u32 constants_n) {
  if (d->lost != NULL) return NULL;
  if (d->cpu && !d->is_other) warm_up(d, words, count, subgroup, constants, constants_n);
  const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = count * 4ull, .pCode = words};
  VkShaderModule module;
  if (!fine(d, d->CreateShaderModule(d->device, &info, NULL, &module), "making a shader")) return NULL;
  const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo size = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = subgroup};
  VkSpecializationMapEntry each[8];
  if (constants_n > COUNT(each)) bug("a shader has too many constants");
  for (u32 n = 0; n < constants_n; n++) each[n] = (VkSpecializationMapEntry){n, n * 4, 4};
  const VkSpecializationInfo special = {constants_n, each, constants_n * 4, constants};
  // What it was compiled to an earlier time, if that's there.
  u8 name[32];
  u64 n = 0;
  name_of(d, words, count, subgroup, constants, constants_n, name);
  void *const data = gpu_cache_get(name, &n);
  const bool old = data != NULL && of_driver(d, data, n);
  const VkPipelineCacheCreateInfo from = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = old ? n : 0, .pInitialData = old ? data : NULL};
  VkPipelineCache cache = VK_NULL_HANDLE;
  if (d->CreatePipelineCache(d->device, &from, NULL, &cache) != VK_SUCCESS) cache = VK_NULL_HANDLE;
  free(data);
  VkPipelineCreationFeedback did = {0}, part = {0};
  const VkPipelineCreationFeedbackCreateInfo feedback = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pPipelineCreationFeedback = &did,
                                                         .pipelineStageCreationFeedbackCount = 1, .pPipelineStageCreationFeedbacks = &part};
  const VkComputePipelineCreateInfo pipeline = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .pNext = &feedback,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = subgroup != 0 ? &size : NULL,
                .flags = subgroup != 0 ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
                .pSpecializationInfo = constants_n != 0 ? &special : NULL},
      .layout = d->layout};
  VkPipeline made = VK_NULL_HANDLE;
  const u64 began = clock_ns();
  const bool good = fine(d, d->CreateComputePipelines(d->device, cache, 1, &pipeline, NULL, &made), "making a pipeline");
  d->DestroyShaderModule(d->device, module, NULL);
  if (good && old && (did.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0) d->kept++;
  else if (good) {
    d->compiled++;
    d->compiling += clock_ns() - began;
    if (cache != VK_NULL_HANDLE) keep(d, cache, name);
  }
  if (cache != VK_NULL_HANDLE) d->DestroyPipelineCache(d->device, cache, NULL);
  return good ? (struct gpu_pipeline *)made : NULL;
}
void gpu_pipeline_free(struct gpu_device *d, struct gpu_pipeline *p) {
  if (p != NULL) d->DestroyPipeline(d->device, (VkPipeline)p, NULL);
}

// -------------------------------------------------------------- commands

static VkCommandBuffer flight(const struct gpu_device *d) { return d->flights[(d->number + 1) % FLIGHTS]; }
static u32 clocks(const struct gpu_device *d, u64 number) { return (u32)(number % FLIGHTS) * 2; }
static void between(struct gpu_device *d, VkPipelineStageFlags after, VkAccessFlags seen) {
  const VkMemoryBarrier all = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = seen};
  d->CmdPipelineBarrier(flight(d), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, after, 0, 1, &all, 0, NULL, 0, NULL);
}
static u32 mark_of(struct marks *m, const void *what) {
  u32 i = m->names_n - 1;
  while (i > 0 && m->names[i].what != what) i--;
  return i;
}
void gpu_name(struct gpu_device *d, const struct gpu_pipeline *p, const char *name) {
  struct marks *const m = d->marks;
  if (m == NULL || p == NULL) return;
  const u32 i = m->names_n++;
  if (i >= NAMES_MOST) {
    m->names_n = NAMES_MOST;
    return;
  }
  m->names[i].what = p;
  snprintf(m->names[i].name, sizeof m->names[i].name, "%s", name);
}
static void mark(struct gpu_device *d, const void *what, u32 groups) {
  struct marks *const m = d->marks;
  const u32 f = (u32)((d->number + 1) % FLIGHTS);
  if (m == NULL || m->n[f] == MARKS_MOST) return;
  m->names[mark_of(m, what)].groups += groups;
  m->of[f][m->n[f]] = what;
  d->CmdWriteTimestamp(flight(d), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m->pool, f * MARKS_MOST + m->n[f]++);
}
static void marked(struct gpu_device *d, u32 f, u64 from) {
  struct marks *const m = d->marks;
  static u64 t[MARKS_MOST];
  if (m == NULL || m->n[f] == 0 || d->GetQueryPoolResults(d->device, m->pool, f * MARKS_MOST, m->n[f], sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
  for (u32 i = 0; i < m->n[f]; from = t[i++]) {
    const u32 n = mark_of(m, m->of[f][i]);
    m->names[n].times++;
    if (t[i] > from) m->names[n].ns += (u64)((double)(t[i] - from) * d->tick);
  }
  m->n[f] = 0;
}
void gpu_times(struct gpu_device *d) {
  struct marks *const m = d->marks;
  for (u32 i = 0; m != NULL && i < m->names_n; i++) {
    if (m->names[i].times != 0)
      fprintf(stderr, "%8.2f ms %5llu times %8llu groups  %s\n", (double)m->names[i].ns / 1e6, (unsigned long long)m->names[i].times, (unsigned long long)m->names[i].groups,
              m->names[i].name);
    m->names[i].ns = m->names[i].times = m->names[i].groups = 0;
  }
}
static void next(struct gpu_device *d) {
  if (d->together && d->began) return;
  d->began = true;
  between(d, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
}
static bool waited(struct gpu_device *d, u64 number) {
  // (llvmpipe compiles a shader when it's first dispatched.)
  if (d->lost != NULL) return false;
  const VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &d->done, .pValues = &number};
  return fine(d, d->WaitSemaphores(d->device, &info, (d->cpu ? 6 : 1) * PATIENCE_S * 1000 * MS), "waiting for a dispatch");
}
bool gpu_begin(struct gpu_device *d) {
  // The one that had this command buffer before has to be done.
  if (d->number + 1 > FLIGHTS && !waited(d, d->number + 1 - FLIGHTS)) return false;
  if (d->lost != NULL) return false;
  const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  if (!fine(d, d->ResetCommandBuffer(flight(d), 0), "beginning commands") || !fine(d, d->BeginCommandBuffer(flight(d), &info), "beginning commands"))
    return false;
  d->together = d->began = false;
  const u32 q = clocks(d, d->number + 1);
  d->CmdResetQueryPool(flight(d), d->times, q, 2);
  d->CmdWriteTimestamp(flight(d), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, d->times, q);
  if (d->marks != NULL) {
    const u32 f = (u32)((d->number + 1) % FLIGHTS);
    d->CmdResetQueryPool(flight(d), d->marks->pool, f * MARKS_MOST, MARKS_MOST);
    d->marks->n[f] = 0;
  }
  return true;
}
void gpu_together(struct gpu_device *d) {
  d->together = true;
  d->began = false;
}
void gpu_in_turn(struct gpu_device *d) { d->together = false; }
void gpu_copy(struct gpu_device *d, const struct gpu_buffer *from, u64 from_at, const struct gpu_buffer *to, u64 to_at, u64 size) {
  next(d);
  const VkBufferCopy part = {from_at, to_at, size};
  d->CmdCopyBuffer(flight(d), from->buffer, to->buffer, 1, &part);
  mark(d, NULL, 0);
}
void gpu_dispatch(struct gpu_device *d, const struct gpu_pipeline *p, const void *push, u32 bytes, u32 groups) {
  next(d);
  d->CmdBindPipeline(flight(d), VK_PIPELINE_BIND_POINT_COMPUTE, (VkPipeline)p);
  d->CmdPushConstants(flight(d), d->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, bytes, push);
  d->CmdDispatch(flight(d), groups, 1, 1);
  mark(d, p, groups);
}
u64 gpu_submit(struct gpu_device *d) {
  const VkCommandBuffer b = flight(d);
  between(d, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT);
  d->CmdWriteTimestamp(b, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d->times, clocks(d, d->number + 1) + 1);
  if (!fine(d, d->EndCommandBuffer(b), "ending commands")) return 0;
  const u64 number = d->number + 1;
  const VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1,
                                                  .pSignalSemaphoreValues = &number};
  const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &timeline, .commandBufferCount = 1, .pCommandBuffers = &b,
                             .signalSemaphoreCount = 1, .pSignalSemaphores = &d->done};
  if (d->QueueSubmit(d->queue, 1, &info, VK_NULL_HANDLE) != VK_SUCCESS) {
    d->lost = "submitting commands";
    return 0;
  }
  return d->number = number;
}
bool gpu_wait(struct gpu_device *d, u64 number, u64 *ns) {
  if (number == 0 || !waited(d, number)) return false;
  if (ns != NULL) {
    u64 t[2] = {0};
    *ns = 0;
    if (d->number < number + FLIGHTS &&
        d->GetQueryPoolResults(d->device, d->times, clocks(d, number), 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
      *ns = (u64)((double)(t[1] - t[0]) * d->tick);
    marked(d, (u32)(number % FLIGHTS), t[0]);
  }
  return true;
}
#else
struct gpu_device *gpu_device_open(const char *name, char *why, size_t n) {
  snprintf(why, n, "the card was built without Vulkan's headers");
  return NULL;
}
void gpu_device_close(struct gpu_device *d) {}
const char *gpu_device_name(const struct gpu_device *d) { return ""; }
const struct gpu_can *gpu_device_can(const struct gpu_device *d) { return NULL; }
const char *gpu_device_lost(const struct gpu_device *d) { return "there's none"; }
void gpu_device_lose(struct gpu_device *d, const char *why) {}
u32 gpu_device_mistakes(const struct gpu_device *d) { return 0; }
bool gpu_device_is_cpu(const struct gpu_device *d) { return false; }
void gpu_device_pipelines(const struct gpu_device *d, u32 *kept, u32 *compiled, u64 *ns) { *kept = *compiled = 0, *ns = 0; }
bool gpu_buffer_new(struct gpu_device *d, struct gpu_buffer *b, u64 size, enum gpu_home home) { return false; }
bool gpu_buffer_import(struct gpu_device *d, struct gpu_buffer *b, void *at, u64 size) { return false; }
void gpu_buffer_free(struct gpu_device *d, struct gpu_buffer *b) {}
struct gpu_pipeline *gpu_pipeline_new(struct gpu_device *d, const u32 *words, u32 count, u32 subgroup, const u32 *constants, u32 constants_n) { return NULL; }
void gpu_pipeline_free(struct gpu_device *d, struct gpu_pipeline *p) {}
bool gpu_begin(struct gpu_device *d) { return false; }
void gpu_copy(struct gpu_device *d, const struct gpu_buffer *from, u64 from_at, const struct gpu_buffer *to, u64 to_at, u64 size) {}
void gpu_together(struct gpu_device *d) {}
void gpu_in_turn(struct gpu_device *d) {}
void gpu_dispatch(struct gpu_device *d, const struct gpu_pipeline *p, const void *push, u32 bytes, u32 groups) {}
u64 gpu_submit(struct gpu_device *d) { return 0; }
bool gpu_wait(struct gpu_device *d, u64 number, u64 *ns) { return false; }
void gpu_name(struct gpu_device *d, const struct gpu_pipeline *p, const char *name) {}
void gpu_times(struct gpu_device *d) {}
#endif
