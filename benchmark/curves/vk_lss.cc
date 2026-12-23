// Hardware linear swept spheres (VK_NV_ray_tracing_linear_swept_spheres)
// against hardware boxes with a capsule test, on the scene, camera and shading
// of cuda_refit.cu. Many frames go into one submission: on a GPU shared with
// another job each submission waits for its turn, and timestamps of short ones
// came out impossibly small. The times still include the other job's share.
//   glslangValidator --target-env vulkan1.2 -DBOXES=0 vk_lss.comp -V -o lss.spv
//   glslangValidator --target-env vulkan1.2 -DBOXES=1 vk_lss.comp -V -o boxes.spv
//   g++ -O2 -std=c++17 vk_lss.cc -o vk_lss -lvulkan
//   ./vk_lss [strands [points per strand [pose [out prefix [frames per submission [mode]]]]]]
// mode: fresh (default), fast (the build flag), or refit (built at pose 0).
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#ifndef VK_NV_ray_tracing_linear_swept_spheres
typedef struct { VkStructureType sType; void *pNext; VkBool32 spheres, linearSweptSpheres; }
    VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV;
typedef struct {
  VkStructureType sType; const void *pNext;
  VkFormat vertexFormat; VkDeviceOrHostAddressConstKHR vertexData; VkDeviceSize vertexStride;
  VkFormat radiusFormat; VkDeviceOrHostAddressConstKHR radiusData; VkDeviceSize radiusStride;
  VkIndexType indexType; VkDeviceOrHostAddressConstKHR indexData; VkDeviceSize indexStride;
  int indexingMode, endCapsMode;  // 1, 1: successive points, chained caps
} VkAccelerationStructureGeometryLinearSweptSpheresDataNV;
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_LINEAR_SWEPT_SPHERES_FEATURES_NV VkStructureType(1000429008)
#define VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_LINEAR_SWEPT_SPHERES_DATA_NV VkStructureType(1000429009)
#define VK_GEOMETRY_TYPE_LINEAR_SWEPT_SPHERES_NV VkGeometryTypeKHR(1000429005)
#endif

#define CHECK(x) do { VkResult r_ = (x); if (r_) { std::printf("%s: %d\n", #x, r_); std::exit(1); } } while (0)
#define FN(name) auto name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;

struct Buffer { VkBuffer b = 0; VkDeviceMemory m = 0; VkDeviceAddress a = 0; void *p = nullptr; VkDeviceSize size = 0; };
static Buffer Make(VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags want) {
  Buffer o;
  o.size = size;
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = use | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  CHECK(vkCreateBuffer(dev, &bi, nullptr, &o.b));
  VkMemoryRequirements q;
  vkGetBufferMemoryRequirements(dev, o.b, &q);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(phys, &mp);
  uint32_t type = 0;
  while (type < mp.memoryTypeCount && !((q.memoryTypeBits >> type & 1) && (mp.memoryTypes[type].propertyFlags & want) == want)) ++type;
  if (type == mp.memoryTypeCount) { std::puts("no such memory type"); std::exit(1); }
  VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
  fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, q.size, type};
  CHECK(vkAllocateMemory(dev, &ai, nullptr, &o.m));
  CHECK(vkBindBufferMemory(dev, o.b, o.m, 0));
  if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) CHECK(vkMapMemory(dev, o.m, 0, VK_WHOLE_SIZE, 0, &o.p));
  VkBufferDeviceAddressInfo di{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, o.b};
  o.a = vkGetBufferDeviceAddress(dev, &di);
  return o;
}

// Records f, runs it, and returns the ms from submission to completion.
template <class F> static double Run(F f) {
  VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  CHECK(vkBeginCommandBuffer(cmd, &b));
  f();
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
  CHECK(vkEndCommandBuffer(cmd));
  VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  s.commandBufferCount = 1;
  s.pCommandBuffers = &cmd;
  const auto start = std::chrono::steady_clock::now();
  CHECK(vkQueueSubmit(queue, 1, &s, 0));
  CHECK(vkQueueWaitIdle(queue));
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
// So that each of several dispatches or builds waits for the one before.
static void Wait() {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}
static double Median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

struct Accel { VkAccelerationStructureKHR as = 0; Buffer mem; VkDeviceAddress a = 0; double build = 0, update = 0; };
static Accel Build(VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR &g, uint32_t n,
                   VkBuildAccelerationStructureFlagsKHR flags, int reps, const std::function<void()> &move = {}) {
  FN(vkGetAccelerationStructureBuildSizesKHR); FN(vkCreateAccelerationStructureKHR);
  FN(vkCmdBuildAccelerationStructuresKHR); FN(vkGetAccelerationStructureDeviceAddressKHR);
  VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
  bi.type = type;
  bi.flags = flags;
  bi.geometryCount = 1;
  bi.pGeometries = &g;
  VkAccelerationStructureBuildSizesInfoKHR z{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
  vkGetAccelerationStructureBuildSizesKHR(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &n, &z);
  Accel o;
  o.mem = Make(z.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  Buffer scratch = Make(std::max(z.buildScratchSize, z.updateScratchSize) + 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
  ci.buffer = o.mem.b;
  ci.size = z.accelerationStructureSize;
  ci.type = type;
  CHECK(vkCreateAccelerationStructureKHR(dev, &ci, nullptr, &o.as));
  bi.dstAccelerationStructure = o.as;
  bi.scratchData.deviceAddress = (scratch.a + 255) & ~VkDeviceAddress(255);
  VkAccelerationStructureBuildRangeInfoKHR range{n, 0, 0, 0};
  const VkAccelerationStructureBuildRangeInfoKHR *pr = &range;
  auto time = [&] {
    std::vector<double> t;
    for (int i = 0; i < (reps > 1 ? 5 : 1); ++i)
      t.push_back(Run([&] { for (int r = 0; r < reps; ++r) vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bi, &pr), Wait(); }) / reps);
    return Median(t);
  };
  o.build = time();
  if (move) move();  // the updates below then refit to other points
  if (flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR) {
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    bi.srcAccelerationStructure = o.as;
    o.update = time();
  }
  VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, o.as};
  o.a = vkGetAccelerationStructureDeviceAddressKHR(dev, &ai);
  vkDestroyBuffer(dev, scratch.b, nullptr);
  vkFreeMemory(dev, scratch.m, nullptr);
  return o;
}

int main(int argc, char **argv) {
  const uint32_t strands = argc > 1 ? std::atoi(argv[1]) : 20000, k = argc > 2 ? std::atoi(argv[2]) : 51;
  const float f = argc > 3 ? std::atof(argv[3]) : 0.0f;
  const std::string mode = argc > 6 ? argv[6] : "fresh";
  const bool refit = mode == "refit";
  const uint32_t n = strands * k, segs = strands * (k - 1);

  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion = VK_API_VERSION_1_2;
  VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ii.pApplicationInfo = &app;
  VkInstance inst;
  CHECK(vkCreateInstance(&ii, nullptr, &inst));
  uint32_t count = 0;
  vkEnumeratePhysicalDevices(inst, &count, nullptr);
  std::vector<VkPhysicalDevice> all(count);
  vkEnumeratePhysicalDevices(inst, &count, all.data());
  VkPhysicalDeviceProperties prop{};
  for (VkPhysicalDevice p : all) {
    uint32_t m = 0;
    vkEnumerateDeviceExtensionProperties(p, nullptr, &m, nullptr);
    std::vector<VkExtensionProperties> e(m);
    vkEnumerateDeviceExtensionProperties(p, nullptr, &m, e.data());
    for (auto &x : e)
      if (!std::strcmp(x.extensionName, "VK_NV_ray_tracing_linear_swept_spheres")) phys = p;
  }
  if (!phys) { std::puts("SKIP: no device with linear swept spheres"); return 77; }
  vkGetPhysicalDeviceProperties(phys, &prop);
  VkPhysicalDeviceRayTracingLinearSweptSpheresFeaturesNV fl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_LINEAR_SWEPT_SPHERES_FEATURES_NV, nullptr, VK_FALSE, VK_TRUE};
  VkPhysicalDeviceRayQueryFeaturesKHR fq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, &fl, VK_TRUE};
  VkPhysicalDeviceAccelerationStructureFeaturesKHR fa{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &fq, VK_TRUE};
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &fa};
  f12.bufferDeviceAddress = VK_TRUE;
  const char *ext[] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations", "VK_NV_ray_tracing_linear_swept_spheres"};
  const float one = 1;
  VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qi.queueCount = 1;
  qi.pQueuePriorities = &one;
  VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12};
  di.queueCreateInfoCount = 1;
  di.pQueueCreateInfos = &qi;
  di.enabledExtensionCount = 4;
  di.ppEnabledExtensionNames = ext;
  CHECK(vkCreateDevice(phys, &di, nullptr, &dev));
  vkGetDeviceQueue(dev, 0, 0, &queue);
  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
  VkCommandPool pool;
  CHECK(vkCreateCommandPool(dev, &pi, nullptr, &pool));
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
  CHECK(vkAllocateCommandBuffers(dev, &ca, &cmd));

  // The scene of cuda_refit.cu, the random numbers drawn in the same order.
  std::mt19937 rng(1);
  std::uniform_real_distribution<float> U(0.0f, 1.0f);
  std::vector<float> rest(size_t(n) * 3);
  for (uint32_t s = 0; s < strands; ++s) {
    float x[3], d[3];
    for (int a = 0; a < 3; ++a) x[a] = U(rng) * 100, d[a] = U(rng) - 0.5f;
    for (uint32_t i = 0; i < k; ++i) {
      float l = 0;
      for (int a = 0; a < 3; ++a) d[a] += 0.35f * (U(rng) - 0.5f), l += d[a] * d[a];
      for (int a = 0; a < 3; ++a) {
        if ((x[a] < 0 && d[a] < 0) || (x[a] > 100 && d[a] > 0)) d[a] = -d[a];
        rest[(size_t(s) * k + i) * 3 + a] = x[a] += d[a] * 0.8f / std::sqrt(l);
      }
    }
  }
  const VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  const VkBufferUsageFlags in = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
  auto fill = [&](const Buffer &d, const void *src, VkDeviceSize size) {
    Buffer s = Make(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host);
    std::memcpy(s.p, src, size);
    Run([&] { VkBufferCopy c{0, 0, size}; vkCmdCopyBuffer(cmd, s.b, d.b, 1, &c); });
    vkDestroyBuffer(dev, s.b, nullptr);
    vkFreeMemory(dev, s.m, nullptr);
  };
  auto upload = [&](const void *src, VkDeviceSize size) {
    Buffer d = Make(size, in, local);
    fill(d, src, size);
    return d;
  };
  std::vector<float> pts(size_t(n) * 4), box(size_t(segs) * 6);
  std::vector<uint32_t> first(segs);
  auto pose = [&](float f) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t s = i / k;
      for (int a = 0; a < 3; ++a)
        pts[size_t(i) * 4 + a] = rest[size_t(i) * 3 + a] + 0.25f * f * std::sin(0.9f * s + 2.1f * a) +
                                 0.6f * std::sin(0.07f * f + 0.12f * (i % k) + s + a);
      pts[size_t(i) * 4 + 3] = 0.1f;
    }
    for (uint32_t s = 0, j = 0; s < strands; ++s)
      for (uint32_t i = 0; i + 1 < k; ++i, ++j) {
        const float *p = &pts[size_t(first[j] = s * k + i) * 4];
        for (int a = 0; a < 3; ++a) {
          box[size_t(j) * 6 + a] = std::min(p[a], p[4 + a]) - 0.1001f;
          box[size_t(j) * 6 + 3 + a] = std::max(p[a], p[4 + a]) + 0.1001f;
        }
      }
  };
  pose(refit ? 0.0f : f);
  Buffer dpts = upload(pts.data(), pts.size() * 4), dfirst = upload(first.data(), first.size() * 4), dbox = upload(box.data(), box.size() * 4);
  const uint32_t w = 1920, h = 1080;
  Buffer img = Make(size_t(w) * h * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, local);
  Buffer back = Make(img.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  std::printf("%s, %u segments, pose %g, %s\n", prop.deviceName, segs, f, mode.c_str());

  VkDescriptorSetLayoutBinding lb[4] = {};
  for (uint32_t i = 0; i < 4; ++i) lb[i] = {i, i ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = 4;
  li.pBindings = lb;
  VkDescriptorSetLayout dsl;
  CHECK(vkCreateDescriptorSetLayout(dev, &li, nullptr, &dsl));
  struct Push { float eye[3], half; uint32_t w, h, row, shadow; } push{{50, 50, 190}, 0.42f, w, h, 0, 0};
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push};
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pr};
  VkPipelineLayout layout;
  CHECK(vkCreatePipelineLayout(dev, &pl, nullptr, &layout));
  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6}};
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 2, 2, ps};
  VkDescriptorPool dpool;
  CHECK(vkCreateDescriptorPool(dev, &dp, nullptr, &dpool));

  struct Case { const char *name; Accel blas, tlas; VkPipeline pipe; VkDescriptorSet set; std::vector<uint32_t> image; };
  Case cases[2] = {{"boxes"}, {"lss"}};
  auto move = [&] {
    pose(f);
    fill(dpts, pts.data(), pts.size() * 4);
    fill(dbox, box.data(), box.size() * 4);
  };
  for (Case &c : cases) {
    if (refit) {
      pose(0);
      fill(dpts, pts.data(), pts.size() * 4);
      fill(dbox, box.data(), box.size() * 4);
    }
    VkAccelerationStructureGeometryLinearSweptSpheresDataNV ls{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_LINEAR_SWEPT_SPHERES_DATA_NV};
    ls.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    ls.vertexData.deviceAddress = dpts.a;
    ls.radiusFormat = VK_FORMAT_R32_SFLOAT;
    ls.radiusData.deviceAddress = dpts.a + 12;
    ls.vertexStride = ls.radiusStride = 16;
    ls.indexType = VK_INDEX_TYPE_UINT32;
    ls.indexData.deviceAddress = dfirst.a;
    ls.indexStride = 4;
    ls.indexingMode = decltype(ls.indexingMode)(1);
    ls.endCapsMode = decltype(ls.endCapsMode)(1);
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    if (&c == cases) {
      g.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
      g.geometry.aabbs = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, nullptr, {dbox.a}, 24};
    } else {
      g.geometryType = VK_GEOMETRY_TYPE_LINEAR_SWEPT_SPHERES_NV;
      g.pNext = &ls;
    }
    c.blas = Build(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, g, segs,
                   (mode == "fast" ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR) |
                       VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
                   8, refit ? std::function<void()>(move) : nullptr);
    VkAccelerationStructureInstanceKHR in1{};
    in1.transform.matrix[0][0] = in1.transform.matrix[1][1] = in1.transform.matrix[2][2] = 1;
    in1.mask = 0xFF;
    in1.accelerationStructureReference = c.blas.a;
    Buffer inst1 = upload(&in1, sizeof in1);
    VkAccelerationStructureGeometryKHR ti{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    ti.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    ti.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, nullptr, VK_FALSE, {inst1.a}};
    c.tlas = Build(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, ti, 1, 0, 1);

    std::vector<char> code;
    if (FILE *fp = std::fopen((std::string(c.name) + ".spv").c_str(), "rb")) {
      for (int ch; (ch = std::fgetc(fp)) != EOF;) code.push_back(char(ch));
      std::fclose(fp);
    } else { std::printf("%s.spv is missing\n", c.name); return 1; }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code.size();
    mi.pCode = (const uint32_t *)code.data();
    VkShaderModule mod;
    CHECK(vkCreateShaderModule(dev, &mi, nullptr, &mod));
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cp.layout = layout;
    CHECK(vkCreateComputePipelines(dev, 0, 1, &cp, nullptr, &c.pipe));
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dpool, 1, &dsl};
    CHECK(vkAllocateDescriptorSets(dev, &da, &c.set));
    VkWriteDescriptorSetAccelerationStructureKHR wa{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &c.tlas.as};
    VkDescriptorBufferInfo b3[3] = {{dpts.b, 0, VK_WHOLE_SIZE}, {dfirst.b, 0, VK_WHOLE_SIZE}, {img.b, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wd[4] = {};
    for (uint32_t i = 0; i < 4; ++i) {
      wd[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      wd[i].pNext = i ? nullptr : &wa;
      wd[i].dstSet = c.set;
      wd[i].dstBinding = i;
      wd[i].descriptorCount = 1;
      wd[i].descriptorType = lb[i].descriptorType;
      wd[i].pBufferInfo = i ? &b3[i - 1] : nullptr;
    }
    vkUpdateDescriptorSets(dev, 4, wd, 0, nullptr);
    std::printf("%-6s build %6.2f ms, update %5.2f ms, %6.1f MiB (%.1f bytes per segment)\n", c.name, c.blas.build, c.blas.update,
                c.blas.mem.size / 1048576.0, double(c.blas.mem.size) / segs);
  }
  // The two take turns, so that load from elsewhere meets both.
  const uint32_t frames = argc > 5 ? std::atoi(argv[5]) : 32;
  for (uint32_t shadow : {0u, 1u}) {
    std::vector<double> took[2];
    push.shadow = shadow;
    for (int rep = 0; rep < 9; ++rep)
      for (int c = 0; c < 2; ++c)
        took[c].push_back(Run([&] {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cases[c].pipe);
          vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &cases[c].set, 0, nullptr);
          vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
          for (uint32_t i = 0; i < frames; ++i) vkCmdDispatch(cmd, w / 8, h / 8, 1), Wait();
        }) / frames);
    for (int c = 0; c < 2; ++c) {
      Run([&] {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cases[c].pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &cases[c].set, 0, nullptr);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cmd, w / 8, h / 8, 1);
        Wait();
        VkBufferCopy cp{0, 0, img.size};
        vkCmdCopyBuffer(cmd, img.b, back.b, 1, &cp);
      });
      cases[c].image.assign((uint32_t *)back.p, (uint32_t *)back.p + size_t(w) * h);
    }
    const double sum[2] = {Median(took[0]), Median(took[1])};
    size_t cover = 0, miss = 0, off = 0;
    for (size_t i = 0; i < size_t(w) * h; ++i) {
      const int a = cases[0].image[i] & 255, b = cases[1].image[i] & 255;
      cover += a > 0;
      miss += !a != !b;
      off += a && b && std::abs(a - b) > 8;
    }
    std::printf("1080p primary%-9s boxes %6.2f ms, lss %6.2f ms, %.2fx; %zu covered pixels, %zu differ in coverage, %zu in shade\n",
                shadow ? " + shadow" : "", sum[0], sum[1], sum[0] / sum[1], cover, miss, off);
    std::printf("  shortest %6.2f, %6.2f ms\n", *std::min_element(took[0].begin(), took[0].end()), *std::min_element(took[1].begin(), took[1].end()));
  }
  if (argc > 4)
    for (Case &c : cases)
      if (FILE *fp = std::fopen((std::string(argv[4]) + c.name + ".ppm").c_str(), "wb")) {
        std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
        for (uint32_t p : c.image) std::fwrite(&p, 1, 3, fp);
        std::fclose(fp);
      }
  return 0;
}
