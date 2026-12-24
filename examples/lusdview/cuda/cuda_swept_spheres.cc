// SPDX-License-Identifier: Apache-2.0
#include "cuda/cuda_swept_spheres.hh"

#if defined(__linux__) && __has_include("swept_spheres_comp.spv.h") && !defined(LUSDVIEW_NO_SWEPT_SPHERES)
#define LUSDVIEW_SWEPT_SPHERES 1
#else
#define LUSDVIEW_SWEPT_SPHERES 0
#endif

#if LUSDVIEW_SWEPT_SPHERES

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "cuew.h"
#include "log.hh"
#include "swept_spheres_comp.spv.h"

// Newer than the vendored Vulkan headers.
#ifndef VK_NV_ray_tracing_linear_swept_spheres
typedef struct VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV {
  VkStructureType sType;
  void* pNext;
  VkBool32 spheres;
  VkBool32 linearSweptSpheres;
} VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV;
typedef struct VkAccelerationStructureGeometryLinearSweptSpheresDataNV {
  VkStructureType sType;
  const void* pNext;
  VkFormat vertexFormat;
  VkDeviceOrHostAddressConstKHR vertexData;
  VkDeviceSize vertexStride;
  VkFormat radiusFormat;
  VkDeviceOrHostAddressConstKHR radiusData;
  VkDeviceSize radiusStride;
  VkIndexType indexType;
  VkDeviceOrHostAddressConstKHR indexData;
  VkDeviceSize indexStride;
  int indexingMode;
  int endCapsMode;
} VkAccelerationStructureGeometryLinearSweptSpheresDataNV;
#endif

namespace lusdview {
namespace {

constexpr auto kFeatures = static_cast<VkStructureType>(1000429008);
constexpr auto kGeometryData = static_cast<VkStructureType>(1000429009);
constexpr auto kGeometryType = static_cast<VkGeometryTypeKHR>(1000429005);
constexpr int kSuccessive = 1, kChained = 1;  // indexing: points k and k + 1; caps on
constexpr const char* kExtension = "VK_NV_ray_tracing_linear_swept_spheres";

// Not volk: its function pointers are global and belong to the viewer's renderer.
#define LU_VK_INSTANCE(X)                                                            \
  X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties2) \
  X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceFeatures2)            \
  X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
  X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define LU_VK_DEVICE(X)                                                              \
  X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateBuffer)       \
  X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory)            \
  X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkGetBufferDeviceAddress)   \
  X(vkGetMemoryFdKHR) X(vkCreateCommandPool) X(vkDestroyCommandPool)                 \
  X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer)          \
  X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCmdPipelineBarrier) X(vkCmdBindPipeline)   \
  X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch)                  \
  X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout)                     \
  X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets)   \
  X(vkUpdateDescriptorSets) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout)     \
  X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateComputePipelines)       \
  X(vkDestroyPipeline) X(vkCreateAccelerationStructureKHR)                           \
  X(vkDestroyAccelerationStructureKHR) X(vkGetAccelerationStructureBuildSizesKHR)    \
  X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults)                \
  X(vkCmdResetQueryPool) X(vkCmdWriteAccelerationStructuresPropertiesKHR)            \
  X(vkCmdCopyAccelerationStructureKHR)                                               \
  X(vkCmdBuildAccelerationStructuresKHR) X(vkGetAccelerationStructureDeviceAddressKHR)

struct Buffer {
  VkBuffer buffer{VK_NULL_HANDLE};
  VkDeviceMemory memory{VK_NULL_HANDLE};
  VkDeviceAddress address{0};
  VkDeviceSize size{0};
  void* host{nullptr};
  CUexternalMemory external{nullptr};
  CUdeviceptr cuda{0};
};

constexpr uint32_t kBindings = 11;  // of swept_spheres.comp
struct Push { uint32_t w, h; int32_t triOffset, inst; uint32_t shadows, clip; float lo, hi; uint32_t chunk, byValue; float mapLo, mapScale; };

}  // namespace

struct CudaSweptSpheres::Impl {
#define X(name) PFN_##name name{nullptr};
  LU_VK_INSTANCE(X) LU_VK_DEVICE(X)
#undef X
  void* library{nullptr};
  VkInstance instance{VK_NULL_HANDLE};
  VkPhysicalDevice physical{VK_NULL_HANDLE};
  VkPhysicalDeviceMemoryProperties memory{};
  VkDevice device{VK_NULL_HANDLE};
  VkQueue queue{VK_NULL_HANDLE};
  VkCommandPool pool{VK_NULL_HANDLE};
  VkCommandBuffer cmd{VK_NULL_HANDLE};
  VkDescriptorSetLayout setLayout{VK_NULL_HANDLE};
  VkDescriptorPool descriptors{VK_NULL_HANDLE};
  VkDescriptorSet set{VK_NULL_HANDLE};
  VkPipelineLayout layout{VK_NULL_HANDLE};
  VkPipeline pipeline[2]{};  // [1]: with LAYERS, made when needed
  std::string error;
  bool unavailable{false};  // no use in trying again

  uint32_t points{0}, segments{0};
  Push push{};
  uint32_t lights{0};
  Buffer pts, first, clip, instances, rays, hits, tlasMemory, scratch;
  Buffer records, colors, values, colormap, layers;
  bool layered{false}, layerFrame{false}, valuesAreClip{false};
  // Curves that move are one tree; the others one per `chunk` segments, each built
  // and compacted before the next, for less memory at a time.
  struct Tree {
    Buffer memory;
    VkAccelerationStructureKHR handle{VK_NULL_HANDLE};
  };
  std::vector<Tree> trees;
  VkAccelerationStructureKHR tlas{VK_NULL_HANDLE};
  uint32_t scratchAlign{256};
  bool still{false};  // one pose only: the tree is compacted and cannot be refitted
  bool built{false}, bound{false}, ready{false};
  // Every step-th pair of points, as of the last build, to measure the drift.
  std::vector<float> sample;
  uint32_t step{1};
  double scale{0};

  bool fail(const char* what, long code) {
    error = std::string("swept spheres, ") + what + " (" + std::to_string(code) + ")";
    return false;
  }
  bool vk(VkResult r, const char* what) { return r == VK_SUCCESS || fail(what, r); }
  bool cu(CUresult r, const char* what) { return r == CUDA_SUCCESS || fail(what, r); }

  bool open(int cuDevice) {
    if (device) return true;
    if (unavailable) return false;
    unavailable = true;
    if (!cuDeviceGetUuid || !cuImportExternalMemory || !cuExternalMemoryGetMappedBuffer ||
        !cuDestroyExternalMemory)
      return fail("CUDA external memory", 0);
    CUuuid uuid{};
    if (!cu(cuDeviceGetUuid(&uuid, cuDevice), "cuDeviceGetUuid")) return false;
    library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) return fail("no Vulkan loader", 0);
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
    const auto createInstance =
        get ? reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance")) : nullptr;
    if (!createInstance) return fail("no Vulkan loader", 1);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    if (!vk(createInstance(&ii, nullptr, &instance), "vkCreateInstance")) return false;
#define X(name)                                                             \
  name = reinterpret_cast<PFN_##name>(get(instance, #name));                \
  if (!name) return fail(#name, 0);
    LU_VK_INSTANCE(X)
#undef X
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
    devices.resize(count);
    for (VkPhysicalDevice p : devices) {
      VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
      VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
      vkGetPhysicalDeviceProperties2(p, &props);
      if (!std::memcmp(id.deviceUUID, uuid.bytes, VK_UUID_SIZE) &&
          props.properties.apiVersion >= VK_API_VERSION_1_2)
        physical = p;
    }
    if (!physical) return fail("Vulkan does not have the CUDA device", 0);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> have(count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, have.data());
    const char* const wanted[] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query",
                                  "VK_KHR_deferred_host_operations", "VK_KHR_external_memory_fd", kExtension};
    for (const char* w : wanted)
      if (std::none_of(have.begin(), have.end(),
                       [&](const VkExtensionProperties& e) { return !std::strcmp(e.extensionName, w); })) {
        error = std::string("the GPU has no ") + w;
        return false;
      }
    VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV spheres{kFeatures, nullptr, 0, 0};
    VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &spheres};
    vkGetPhysicalDeviceFeatures2(physical, &query);
    if (!spheres.linearSweptSpheres) return fail("the feature is off", 0);
    spheres.spheres = VK_FALSE;
    VkPhysicalDeviceRayQueryFeaturesKHR rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, &spheres, VK_TRUE};
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rq};
    as.accelerationStructure = VK_TRUE;
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &as};
    v12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceAccelerationStructurePropertiesKHR limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits};
    vkGetPhysicalDeviceProperties2(physical, &props);
    scratchAlign = std::max(1u, limits.minAccelerationStructureScratchOffsetAlignment);
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    if (family == count) return fail("no compute queue", 0);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v12};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = sizeof(wanted) / sizeof(wanted[0]);
    di.ppEnabledExtensionNames = wanted;
    if (!vk(vkCreateDevice(physical, &di, nullptr, &device), "vkCreateDevice")) return false;
#define X(name)                                                             \
  name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));  \
  if (!name) return fail(#name, 0);
    LU_VK_DEVICE(X)
#undef X
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = family;
    if (!vk(vkCreateCommandPool(device, &pi, nullptr, &pool), "command pool")) return false;
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
                                   VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (!vk(vkAllocateCommandBuffers(device, &ca, &cmd), "command buffer") || !program()) return false;
    unavailable = false;
    return true;
  }

  bool program() {
    VkDescriptorSetLayoutBinding b[kBindings] = {};
    for (uint32_t i = 0; i < kBindings; ++i)
      b[i] = {i, i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
              VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = kBindings;
    li.pBindings = b;
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings - 1}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, sizes};
    if (!vk(vkCreateDescriptorSetLayout(device, &li, nullptr, &setLayout), "set layout") ||
        !vk(vkCreateDescriptorPool(device, &pi, nullptr, &descriptors), "descriptor pool"))
      return false;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, descriptors, 1, &setLayout};
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &setLayout, 1, &range};
    return vk(vkAllocateDescriptorSets(device, &ai, &set), "descriptor set") &&
           vk(vkCreatePipelineLayout(device, &pl, nullptr, &layout), "pipeline layout") && makePipeline(false);
  }
  bool makePipeline(bool withLayers) {
    if (pipeline[withLayers]) return true;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof(swept_spheres_comp_spv);
    mi.pCode = swept_spheres_comp_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    if (!vk(vkCreateShaderModule(device, &mi, nullptr, &module), "shader")) return false;
    const VkBool32 on = withLayers ? VK_TRUE : VK_FALSE;
    const VkSpecializationMapEntry entry{0, 0, sizeof(on)};
    const VkSpecializationInfo special{1, &entry, sizeof(on), &on};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &special;
    ci.layout = layout;
    const VkResult r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline[withLayers]);
    vkDestroyShaderModule(device, module, nullptr);
    return vk(r, "pipeline");
  }

  void release(Buffer* b) {
    if (b->external) cuDestroyExternalMemory(b->external);
    if (b->buffer) vkDestroyBuffer(device, b->buffer, nullptr);
    if (b->memory) vkFreeMemory(device, b->memory, nullptr);  // unmaps it
    *b = Buffer();
  }

  // shared: device memory that CUDA maps too. Else host memory (host) or the GPU's.
  bool make(Buffer* b, VkDeviceSize size, VkBufferUsageFlags usage, bool shared, bool host = false) {
    release(b);
    b->size = size;
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                         VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = shared ? &ext : nullptr;
    bi.size = size;
    bi.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (!vk(vkCreateBuffer(device, &bi, nullptr, &b->buffer), "buffer")) return false;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, b->buffer, &need);
    const VkMemoryPropertyFlags want =
        host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
             : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t type = 0;
    while (type < memory.memoryTypeCount && !((need.memoryTypeBits >> type & 1u) &&
                                              (memory.memoryTypes[type].propertyFlags & want) == want))
      ++type;
    if (type == memory.memoryTypeCount) return fail("memory type", 0);
    VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr,
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, shared ? &ex : nullptr,
                                    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, need.size, type};
    if (!vk(vkAllocateMemory(device, &ai, nullptr, &b->memory), "allocation") ||
        !vk(vkBindBufferMemory(device, b->buffer, b->memory, 0), "binding"))
      return false;
    VkBufferDeviceAddressInfo di{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, b->buffer};
    b->address = vkGetBufferDeviceAddress(device, &di);
    if (host) return vk(vkMapMemory(device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->host), "mapping");
    if (!shared) return true;
    VkMemoryGetFdInfoKHR fi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, b->memory,
                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    int fd = -1;
    if (!vk(vkGetMemoryFdKHR(device, &fi, &fd), "vkGetMemoryFdKHR")) return false;
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
    hd.handle.fd = fd;
    hd.size = need.size;
    if (!cu(cuImportExternalMemory(&b->external, &hd), "cuImportExternalMemory")) {
      b->external = nullptr;
      close(fd);  // CUDA owns it only after a successful import
      return false;
    }
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
    bd.size = size;
    return cu(cuExternalMemoryGetMappedBuffer(&b->cuda, b->external, &bd), "cuExternalMemoryGetMappedBuffer");
  }

  bool begin() {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vk(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
  }
  void barrier() {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                         &mb, 0, nullptr, 0, nullptr);
  }
  bool submit() {
    barrier();
    if (!vk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer")) return false;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    return vk(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit") &&
           vk(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
  }

  // The geometry and build info of the curves (top = false) or their one instance.
  struct Build {
    VkAccelerationStructureGeometryLinearSweptSpheresDataNV curves{};
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};
  };
  void describe(Build* b, bool top, size_t tree = 0) {
    b->info.geometryCount = 1;
    b->info.pGeometries = &b->geometry;
    b->geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    if (top) {
      b->geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
      b->geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
      b->geometry.geometry.instances.data.deviceAddress = instances.address;
      b->info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
      b->info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
      b->range.primitiveCount = static_cast<uint32_t>(trees.size());
      return;
    }
    b->curves.sType = kGeometryData;
    b->curves.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    b->curves.vertexData.deviceAddress = pts.address;
    b->curves.vertexStride = 16;
    b->curves.radiusFormat = VK_FORMAT_R32_SFLOAT;
    b->curves.radiusData.deviceAddress = pts.address + 12;
    b->curves.radiusStride = 16;
    b->curves.indexType = VK_INDEX_TYPE_UINT32;
    b->curves.indexData.deviceAddress = first.address + VkDeviceAddress(tree) * push.chunk * 4;
    b->curves.indexStride = 4;
    b->curves.indexingMode = decltype(b->curves.indexingMode)(kSuccessive);
    b->curves.endCapsMode = decltype(b->curves.endCapsMode)(kChained);
    b->geometry.geometryType = kGeometryType;
    b->geometry.pNext = &b->curves;
    b->info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    // Both kinds of tree trace equally fast (benchmark/curves/vk_lss). The fast build
    // is a fifth smaller, but compacted the other one is, 45 instead of 54 bytes per
    // segment, and less with points on a grid of powers of two (SimplifyCurves).
    b->info.flags = still ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                                VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR
                          : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
                                VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    b->range.primitiveCount = std::min(push.chunk, segments - static_cast<uint32_t>(tree) * push.chunk);
  }
  // as null: only the scratch size.
  bool allocate(Build* b, Buffer* to, VkAccelerationStructureKHR* as, VkDeviceSize* scratchSize) {
    VkAccelerationStructureBuildSizesInfoKHR z{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &b->info,
                                            &b->range.primitiveCount, &z);
    *scratchSize = std::max({*scratchSize, z.buildScratchSize, z.updateScratchSize});
    if (!as) return true;
    if (!make(to, z.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false))
      return false;
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = to->buffer;
    ci.size = z.accelerationStructureSize;
    ci.type = b->info.type;
    return vk(vkCreateAccelerationStructureKHR(device, &ci, nullptr, as), "acceleration structure");
  }

  void placeTrees() {
    auto* to = static_cast<VkAccelerationStructureInstanceKHR*>(instances.host);
    for (size_t i = 0; i < trees.size(); ++i) {
      VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                     nullptr, trees[i].handle};
      VkAccelerationStructureInstanceKHR one{};
      one.transform.matrix[0][0] = one.transform.matrix[1][1] = one.transform.matrix[2][2] = 1.0f;
      one.instanceCustomIndex = static_cast<uint32_t>(i) & 0xFFFFFFu;
      one.mask = 0xFF;
      one.accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(device, &ai);
      std::memcpy(to + i, &one, sizeof(one));
    }
  }
  void freeTrees() {
    for (Tree& t : trees) {
      if (t.handle) vkDestroyAccelerationStructureKHR(device, t.handle, nullptr);
      release(&t.memory);
    }
    trees.clear();
    if (tlas) vkDestroyAccelerationStructureKHR(device, tlas, nullptr);
    tlas = VK_NULL_HANDLE;
    release(&tlasMemory);
    release(&scratch);
  }

  bool scene(const MovingCurveLayout& l, const std::vector<float>& clipValues, uint64_t devicePoints) {
    still = l.still;
    points = l.pointCount;
    segments = l.segmentCount;
    push.chunk = segments;
    if (still) {
      const char* e = std::getenv("LUSDVIEW_CUDA_SWEPT_SPHERES_CHUNK");
      const int wanted = e ? std::atoi(e) : 0;
      push.chunk = std::min(segments, wanted > 0 ? uint32_t(wanted) : uint32_t{1} << 23);
    }
    trees.resize((size_t(segments) + push.chunk - 1) / push.chunk);
    std::vector<uint32_t> index;
    index.reserve(segments);
    for (uint32_t p = 0; p + 1 < points; ++p)
      if (!(l.startBits[(p + 1) / 32] >> ((p + 1) % 32) & 1u)) index.push_back(p);
    if (index.size() != segments) return fail("segment count", static_cast<long>(index.size()));
    const VkBufferUsageFlags input = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    if (!make(&pts, VkDeviceSize(points) * 16, input, true) ||
        !make(&first, VkDeviceSize(segments) * 4, input, true) ||
        !cu(cuMemcpyHtoD(first.cuda, index.data(), index.size() * 4), "segment upload") ||
        !make(&clip, std::max<VkDeviceSize>(VkDeviceSize(clipValues.size()) * 4, 16), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true) ||
        (!clipValues.empty() &&
         !cu(cuMemcpyHtoD(clip.cuda, clipValues.data(), clipValues.size() * 4), "clip value upload")) ||
        !cu(cuMemcpyDtoD(pts.cuda, static_cast<CUdeviceptr>(devicePoints), size_t(points) * 16), "point copy") ||
        !make(&instances, trees.size() * sizeof(VkAccelerationStructureInstanceKHR), input, false, true))
      return false;
    Build bottom, top;
    describe(&bottom, false);
    describe(&top, true);
    VkDeviceSize need = 0;
    if (!allocate(&bottom, nullptr, nullptr, &need) || !allocate(&top, &tlasMemory, &tlas, &need) ||
        !make(&scratch, need + scratchAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false))
      return false;
    step = std::max(1u, points / 2 / 4096) * 2;  // even: both points of a ball's pair
    return true;
  }

  // Whether the points have moved against each other, since the last build, by
  // more than a typical segment's size. A refitted tree traces slower as they do:
  // 1.1 times at 0.8 segment lengths, 1.4 at 1.5 and 2.2 at 3.
  bool drifted(const float* p) const {
    double mean[3] = {}, square = 0;
    size_t n = 0;
    for (size_t i = 0; i < points; i += step, ++n)
      for (int a = 0; a < 3; ++a) {
        const double d = double(p[i * 4 + a]) - sample[n * 3 + a];
        mean[a] += d;
        square += d * d;
      }
    for (double m : mean) square -= m * m / double(n);
    return square > scale * scale * double(n);
  }
  void remember(const float* p) {
    sample.clear();
    std::vector<double> sizes;
    for (size_t i = 0; i < points; i += step) {
      const float* a = p + i * 4;
      const float* b = i + 1 < points ? a + 4 : a;
      sample.insert(sample.end(), a, a + 3);
      sizes.push_back(std::hypot(double(b[0]) - a[0], double(b[1]) - a[1], double(b[2]) - a[2]) + 2.0 * a[3]);
    }
    // The median: a strand's last point measures the gap to the next strand.
    std::nth_element(sizes.begin(), sizes.begin() + sizes.size() / 2, sizes.end());
    scale = sizes[sizes.size() / 2];
  }

  VkDeviceAddress scratchSpace() const { return (scratch.address + scratchAlign - 1) / scratchAlign * scratchAlign; }
  bool update(bool refit) {
    for (size_t i = 0; i < trees.size(); ++i) {
      Build bottom;
      VkDeviceSize unused = 0;
      describe(&bottom, false, i);
      if (!trees[i].handle && !allocate(&bottom, &trees[i].memory, &trees[i].handle, &unused)) return false;
      bottom.info.mode = refit ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
      bottom.info.srcAccelerationStructure = refit ? trees[i].handle : VK_NULL_HANDLE;
      bottom.info.dstAccelerationStructure = trees[i].handle;
      bottom.info.scratchData.deviceAddress = scratchSpace();
      if (!begin()) return false;
      const VkAccelerationStructureBuildRangeInfoKHR* range = &bottom.range;
      vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bottom.info, &range);
      if (!submit() || (still && !compact(&trees[i]))) return false;
    }
    placeTrees();
    Build top;
    describe(&top, true);
    top.info.dstAccelerationStructure = tlas;
    top.info.scratchData.deviceAddress = scratchSpace();
    if (!begin()) return false;
    const VkAccelerationStructureBuildRangeInfoKHR* range = &top.range;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &top.info, &range);
    if (!submit()) return false;
    if (still) release(&scratch);
    return true;
  }

  // The built tree without its slack. Without memory for the copy it stays as it is.
  bool compact(Tree* tree) {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
    qi.queryCount = 1;
    VkQueryPool sizes = VK_NULL_HANDLE;
    if (!vk(vkCreateQueryPool(device, &qi, nullptr, &sizes), "query pool")) return false;
    VkDeviceSize size = 0;
    bool ok = begin();
    if (ok) {
      vkCmdResetQueryPool(cmd, sizes, 0, 1);
      vkCmdWriteAccelerationStructuresPropertiesKHR(cmd, 1, &tree->handle, qi.queryType, sizes, 0);
      ok = submit() && vk(vkGetQueryPoolResults(device, sizes, 0, 1, sizeof(size), &size, sizeof(size),
                                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "compacted size");
    }
    vkDestroyQueryPool(device, sizes, nullptr);
    if (!ok || !size) return ok;
    Tree small;
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    if (make(&small.memory, size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false)) {
      ci.buffer = small.memory.buffer;
      ci.size = size;
      ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      ok = vk(vkCreateAccelerationStructureKHR(device, &ci, nullptr, &small.handle), "compacted structure") && begin();
      if (ok) {
        VkCopyAccelerationStructureInfoKHR copy{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, nullptr,
                                                tree->handle, small.handle, VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR};
        vkCmdCopyAccelerationStructureKHR(cmd, &copy);
        ok = submit();
      }
      if (ok) std::swap(*tree, small);
      if (small.handle) vkDestroyAccelerationStructureKHR(device, small.handle, nullptr);
    }
    release(&small.memory);
    return ok;
  }

  void bind() {
    VkWriteDescriptorSetAccelerationStructureKHR as{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &tlas};
    // The last five are only read or written with layers; the clip values stand in.
    const Buffer* of[kBindings - 1] = {&rays, &hits, &pts, &first, &clip, &records, &colors, &values, &colormap, &layers};
    VkDescriptorBufferInfo b[kBindings - 1];
    for (uint32_t i = 0; i + 1 < kBindings; ++i) b[i] = {(of[i]->buffer ? of[i] : &clip)->buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[kBindings] = {};
    for (uint32_t i = 0; i < kBindings; ++i) {
      w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w[i].pNext = i ? nullptr : &as;
      w[i].dstSet = set;
      w[i].dstBinding = i;
      w[i].descriptorCount = 1;
      w[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
      w[i].pBufferInfo = i ? &b[i - 1] : nullptr;
    }
    vkUpdateDescriptorSets(device, kBindings, w, 0, nullptr);
    bound = true;
  }

  void freeScene() {
    ready = built = bound = layered = layerFrame = valuesAreClip = false;
    if (!device || !vkDeviceWaitIdle || !vkDestroyAccelerationStructureKHR) return;
    vkDeviceWaitIdle(device);
    freeTrees();
    for (Buffer* b : {&pts, &first, &clip, &instances, &rays, &hits, &records, &colors, &values, &colormap, &layers})
      release(b);
  }

  void close_() {
    freeScene();
    if (device && vkDestroyDevice) {
      for (VkPipeline p : pipeline)
        if (p) vkDestroyPipeline(device, p, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (descriptors) vkDestroyDescriptorPool(device, descriptors, nullptr);
      if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
      if (pool) vkDestroyCommandPool(device, pool, nullptr);
      vkDestroyDevice(device, nullptr);
    }
    if (instance && vkDestroyInstance) vkDestroyInstance(instance, nullptr);
    if (library) dlclose(library);
    const bool keep = unavailable;
    std::string why = std::move(error);
    *this = Impl();
    unavailable = keep;
    error = std::move(why);
  }
};

CudaSweptSpheres::CudaSweptSpheres() : impl_(new Impl()) {}
CudaSweptSpheres::~CudaSweptSpheres() = default;  // the owner releases while its context lives

bool CudaSweptSpheres::create(const MovingCurveLayout& layout, const std::vector<float>& clipValues, uint64_t devicePoints,
                              int cuDevice, int triOffset, int instance, std::string* err) {
  Impl& m = *impl_;
  m.freeScene();
  m.push = {0, 0, triOffset, instance, 0, 0, 0.0f, 0.0f, 0, 0, 0.0f, 0.0f};
  if (m.open(cuDevice) && m.scene(layout, clipValues, devicePoints)) return true;
  if (m.unavailable) m.close_(); else m.freeScene();
  if (err) *err = m.error;
  return false;
}

void CudaSweptSpheres::setClip(bool on, float lo, float hi) {
  impl_->push.clip = on ? 1u : 0u;
  impl_->push.lo = lo;
  impl_->push.hi = hi;
}

bool CudaSweptSpheres::pose(uint64_t devicePoints, const float* points, std::string* err) {
  Impl& m = *impl_;
  m.ready = false;
  if (m.trees.empty()) return false;
  if (m.still && m.built) {
    if (err) *err = "the curves were not to move";
    return false;
  }
  const bool refit = m.built && !m.drifted(points);
  if (!refit && !m.still) m.remember(points);
  // Vulkan does not wait for CUDA by itself.
  m.built = m.ready = (devicePoints == m.pts.cuda ||
                       m.cu(cuMemcpyDtoD(m.pts.cuda, static_cast<CUdeviceptr>(devicePoints), size_t(m.points) * 16), "point copy")) &&
                      m.cu(cuCtxSynchronize(), "cuCtxSynchronize") && m.update(refit);
  if (!m.ready) {
    if (err) *err = m.error;
    m.vkDeviceWaitIdle(m.device);
    m.freeTrees();
  }
  return m.ready;
}

bool CudaSweptSpheres::frame(int w, int h, int lights, bool layers, uint64_t* rays, uint64_t* hits, std::string* err) {
  Impl& m = *impl_;
  const VkDeviceSize pixels = VkDeviceSize(w) * VkDeviceSize(h);
  const VkDeviceSize rayBytes = pixels * 32 * VkDeviceSize(std::max(lights, 1));
  const VkDeviceSize hitBytes = pixels * (20 + 4 * VkDeviceSize(lights));
  if (m.ready && (m.rays.size < rayBytes || m.hits.size < hitBytes)) {
    m.bound = false;
    m.ready = m.make(&m.rays, rayBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true) &&
              m.make(&m.hits, hitBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  }
  m.layerFrame = layers && m.layered;
  if (m.ready && m.layerFrame && m.layers.size < pixels * 16) {
    m.bound = false;
    m.ready = m.make(&m.layers, pixels * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  }
  if (!m.ready) {
    if (err) *err = m.error;
    return false;
  }
  if (!m.bound) m.bind();
  m.push.w = static_cast<uint32_t>(w);
  m.push.h = static_cast<uint32_t>(h);
  m.lights = static_cast<uint32_t>(lights);
  *rays = static_cast<uint64_t>(m.rays.cuda);
  *hits = static_cast<uint64_t>(m.hits.cuda);
  return true;
}

bool CudaSweptSpheres::trace(bool shadows, std::string* err) {
  Impl& m = *impl_;
  m.push.shadows = shadows ? 1u : 0u;
  bool ok = m.ready && m.begin();
  if (ok) {
    m.vkCmdBindPipeline(m.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m.pipeline[m.layerFrame && !shadows]);
    m.vkCmdBindDescriptorSets(m.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m.layout, 0, 1, &m.set, 0, nullptr);
    m.vkCmdPushConstants(m.cmd, m.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(m.push), &m.push);
    m.vkCmdDispatch(m.cmd, (m.push.w + 7) / 8, (m.push.h + 7) / 8, shadows ? m.lights : 1u);
    ok = m.submit();
  }
  m.ready = ok;
  if (!ok && err) *err = m.error;
  return ok;
}

bool CudaSweptSpheres::createLayers(const std::vector<LayerRecord>& records, uint64_t colors, size_t colorBytes,
                                    uint64_t values, size_t valueBytes, std::string* err) {
  Impl& m = *impl_;
  const VkBufferUsageFlags use = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  m.bound = false;
  m.valuesAreClip = values && values == m.clip.cuda;
  m.layered = m.ready && !records.empty() && m.makePipeline(true) &&
              m.make(&m.records, records.size() * sizeof(LayerRecord), use, true) &&
              m.cu(cuMemcpyHtoD(m.records.cuda, records.data(), records.size() * sizeof(LayerRecord)), "layer records") &&
              m.make(&m.colormap, kCurveColormapSize * 16, use, true) &&
              (!colorBytes || (m.make(&m.colors, colorBytes, use, true) &&
                               m.cu(cuMemcpyDtoD(m.colors.cuda, static_cast<CUdeviceptr>(colors), colorBytes), "layer colours"))) &&
              (!values || m.valuesAreClip ||
               (m.make(&m.values, valueBytes, use, true) &&
                m.cu(cuMemcpyDtoD(m.values.cuda, static_cast<CUdeviceptr>(values), valueBytes), "layer values"))) &&
              m.cu(cuCtxSynchronize(), "cuCtxSynchronize");
  m.push.byValue = values ? 1u : 0u;
  if (m.layered) return true;
  if (err) *err = m.error;
  for (Buffer* b : {&m.records, &m.colors, &m.values, &m.colormap}) m.release(b);
  return false;
}
bool CudaSweptSpheres::setLayerRecords(const std::vector<LayerRecord>& records) {
  Impl& m = *impl_;
  return m.layered && records.size() * sizeof(LayerRecord) == m.records.size &&
         m.cu(cuMemcpyHtoD(m.records.cuda, records.data(), records.size() * sizeof(LayerRecord)), "layer records") &&
         m.cu(cuCtxSynchronize(), "cuCtxSynchronize");
}
bool CudaSweptSpheres::setColormap(const float* rgbx, float lo, float scale) {
  Impl& m = *impl_;
  m.push.mapLo = lo;
  m.push.mapScale = scale;
  return !rgbx || !m.layered || (m.cu(cuMemcpyHtoD(m.colormap.cuda, rgbx, kCurveColormapSize * 16), "colormap") &&
                                 m.cu(cuCtxSynchronize(), "cuCtxSynchronize"));
}
bool CudaSweptSpheres::hasLayers() const { return impl_->layered; }
uint64_t CudaSweptSpheres::layerColors() const { return impl_->colors.cuda; }
uint64_t CudaSweptSpheres::layerValues() const { return impl_->valuesAreClip ? impl_->clip.cuda : impl_->values.cuda; }
uint64_t CudaSweptSpheres::layers() const { return impl_->layerFrame ? impl_->layers.cuda : 0; }

uint64_t CudaSweptSpheres::points() const { return impl_->pts.cuda; }
uint64_t CudaSweptSpheres::segments() const { return impl_->first.cuda; }
uint64_t CudaSweptSpheres::clipValues() const { return impl_->clip.cuda; }
bool CudaSweptSpheres::active() const { return impl_->ready; }
size_t CudaSweptSpheres::deviceBytes() const {
  const Impl& m = *impl_;
  VkDeviceSize sum = m.pts.size + m.first.size + m.clip.size + m.rays.size + m.hits.size + m.tlasMemory.size + m.scratch.size +
                     m.records.size + m.colors.size + m.values.size + m.colormap.size + m.layers.size;
  for (const Impl::Tree& t : m.trees) sum += t.memory.size;
  return size_t(sum);
}
void CudaSweptSpheres::destroy() { impl_->freeScene(); }
void CudaSweptSpheres::releaseDevice() { impl_->close_(); }

}  // namespace lusdview

#else

namespace lusdview {
struct CudaSweptSpheres::Impl {};
CudaSweptSpheres::CudaSweptSpheres() = default;
CudaSweptSpheres::~CudaSweptSpheres() = default;
void CudaSweptSpheres::setClip(bool, float, float) {}
bool CudaSweptSpheres::create(const MovingCurveLayout&, const std::vector<float>&, uint64_t, int, int, int, std::string* err) {
  if (err) *err = "not in this build";
  return false;
}
bool CudaSweptSpheres::pose(uint64_t, const float*, std::string*) { return false; }
bool CudaSweptSpheres::frame(int, int, int, bool, uint64_t*, uint64_t*, std::string*) { return false; }
bool CudaSweptSpheres::trace(bool, std::string*) { return false; }
bool CudaSweptSpheres::createLayers(const std::vector<LayerRecord>&, uint64_t, size_t, uint64_t, size_t, std::string*) {
  return false;
}
bool CudaSweptSpheres::setLayerRecords(const std::vector<LayerRecord>&) { return false; }
bool CudaSweptSpheres::setColormap(const float*, float, float) { return false; }
bool CudaSweptSpheres::hasLayers() const { return false; }
uint64_t CudaSweptSpheres::layerColors() const { return 0; }
uint64_t CudaSweptSpheres::layerValues() const { return 0; }
uint64_t CudaSweptSpheres::layers() const { return 0; }
uint64_t CudaSweptSpheres::points() const { return 0; }
uint64_t CudaSweptSpheres::segments() const { return 0; }
uint64_t CudaSweptSpheres::clipValues() const { return 0; }
bool CudaSweptSpheres::active() const { return false; }
size_t CudaSweptSpheres::deviceBytes() const { return 0; }
void CudaSweptSpheres::destroy() {}
void CudaSweptSpheres::releaseDevice() {}
}  // namespace lusdview

#endif
