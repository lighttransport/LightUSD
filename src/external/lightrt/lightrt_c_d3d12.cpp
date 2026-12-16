// SPDX-License-Identifier: Apache-2.0
// lightrt_c_d3d12.cpp — Direct3D 12 compute trace backend for LightRT.
// See lightrt_c_d3d12.h. Windows-only; empty TU elsewhere.

#if defined(_WIN32)

#include "lightrt_c_d3d12.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "d3d/shaders/trace_bvh_hlsl.h"  // const char trace_bvh_hlsl[]

namespace {

// LRTS serialization header — must match lightrt_c_tri.c / lightrt_c_vk.c.
struct lrts_header {
  char magic[4];
  uint32_t version, endian, flags, layout, prim_kind;
  uint32_t node_count, block_count, root, node_stride, block_stride, reserved0;
  float root_lo[3], root_hi[3];
  uint64_t node_offset, block_offset, file_size;
};

// Root parameter slots (match the shader registers).
enum : UINT { kRootConstants = 0, kRootNodes, kRootBlocks, kRootRays, kRootHits, kRootCount };

// One dispatch covers at most 65535 groups of 64 threads.
const uint32_t kMaxRaysPerDispatch = 65535u * 64u;

uint32_t trace_stack_for(uint32_t max_depth, uint32_t w) {
  uint32_t need = max_depth * (w - 1u) + w + 1u;
  static const uint32_t buckets[] = {32u, 64u, 128u, 256u};
  for (uint32_t b : buckets)
    if (need <= b) return b;
  return 0;
}

template <class T>
void safe_release(T *&p) {
  if (p) {
    p->Release();
    p = nullptr;
  }
}

struct PsoSlot {
  uint32_t w = 0, stack = 0;
  ID3D12PipelineState *pso = nullptr;
};

uint64_t align4(uint64_t bytes) { return (std::max<uint64_t>)(4u, (bytes + 3u) & ~uint64_t(3u)); }

}  // namespace

struct lrt_d3d12_engine {
  ID3D12Device *dev = nullptr;
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *alloc = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  HANDLE event = nullptr;
  uint64_t fence_value = 0;
  ID3D12RootSignature *root_sig = nullptr;
  PsoSlot slots[8];
  std::string name;
  std::string last_error;
};

static void set_err(lrt_d3d12_engine *e, const std::string &msg) {
  if (e) e->last_error = msg;
}

static std::string hr_text(const char *what, HRESULT hr) {
  char buf[160];
  std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lx)", what,
                static_cast<unsigned long>(hr));
  return buf;
}

static bool env_on(const char *name) {
  const char *v = std::getenv(name);
  return v && v[0] == '1';
}

static void destroy_engine(lrt_d3d12_engine *e) {
  for (auto &s : e->slots) safe_release(s.pso);
  safe_release(e->root_sig);
  safe_release(e->list);
  safe_release(e->alloc);
  safe_release(e->fence);
  safe_release(e->queue);
  safe_release(e->dev);
  if (e->event) CloseHandle(e->event);
  delete e;
}

static bool create_root_signature(lrt_d3d12_engine *e) {
  D3D12_ROOT_PARAMETER params[kRootCount] = {};
  params[kRootConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[kRootConstants].Constants.ShaderRegister = 0;  // b0: cbuffer PC
  params[kRootConstants].Constants.Num32BitValues = 4;
  const UINT srv_regs[3] = {0, 1, 2};  // t0 nodes, t1 blocks, t2 rays
  for (UINT i = 0; i < 3; ++i) {
    params[kRootNodes + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[kRootNodes + i].Descriptor.ShaderRegister = srv_regs[i];
  }
  params[kRootHits].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[kRootHits].Descriptor.ShaderRegister = 3;  // u3 hits
  for (auto &p : params) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

  D3D12_ROOT_SIGNATURE_DESC desc = {};
  desc.NumParameters = kRootCount;
  desc.pParameters = params;
  ID3DBlob *blob = nullptr, *errs = nullptr;
  HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                           &blob, &errs);
  if (FAILED(hr)) {
    std::string m = hr_text("D3D12SerializeRootSignature", hr);
    if (errs) m += std::string(": ") + (const char *)errs->GetBufferPointer();
    set_err(e, m);
    safe_release(errs);
    safe_release(blob);
    return false;
  }
  safe_release(errs);
  hr = e->dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                   __uuidof(ID3D12RootSignature),
                                   reinterpret_cast<void **>(&e->root_sig));
  safe_release(blob);
  if (FAILED(hr)) {
    set_err(e, hr_text("CreateRootSignature", hr));
    return false;
  }
  return true;
}

// Pick an adapter: the hardware one with the most dedicated memory (or the
// first hardware one), WARP when requested. Returns an AddRef'd adapter or null.
static IDXGIAdapter1 *pick_adapter(IDXGIFactory4 *factory, int prefer_discrete) {
  if (env_on("LRT_D3D12_WARP")) {
    IDXGIAdapter1 *warp = nullptr;
    if (SUCCEEDED(factory->EnumWarpAdapter(__uuidof(IDXGIAdapter1),
                                           reinterpret_cast<void **>(&warp))))
      return warp;
    return nullptr;
  }
  IDXGIAdapter1 *chosen = nullptr;
  SIZE_T best = 0;
  IDXGIAdapter1 *a = nullptr;
  for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
    DXGI_ADAPTER_DESC1 d = {};
    a->GetDesc1(&d);
    const bool usable =
        !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
        SUCCEEDED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr));
    if (usable && (!chosen || (prefer_discrete && d.DedicatedVideoMemory > best))) {
      safe_release(chosen);
      chosen = a;
      best = d.DedicatedVideoMemory;
      continue;
    }
    a->Release();
  }
  return chosen;
}

extern "C" lrt_d3d12_engine *lrt_d3d12_engine_create(int prefer_discrete, lrt_result *err) {
  lrt_d3d12_engine *e = new (std::nothrow) lrt_d3d12_engine();
  if (!e) {
    if (err) *err = LRT_RESULT_OUT_OF_MEMORY;
    return nullptr;
  }
  auto fail = [&](const std::string &msg) -> lrt_d3d12_engine * {
    std::fprintf(stderr, "[lrt_d3d12] %s\n", msg.c_str());
    if (err) *err = LRT_RESULT_NOT_BUILT;
    destroy_engine(e);
    return nullptr;
  };

  if (env_on("LRT_D3D12_DEBUG")) {
    ID3D12Debug *debug = nullptr;
    if (SUCCEEDED(D3D12GetDebugInterface(__uuidof(ID3D12Debug),
                                         reinterpret_cast<void **>(&debug)))) {
      debug->EnableDebugLayer();
      debug->Release();
    }
  }

  IDXGIFactory4 *factory = nullptr;
  HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void **>(&factory));
  if (FAILED(hr)) return fail(hr_text("CreateDXGIFactory1", hr));
  IDXGIAdapter1 *adapter = pick_adapter(factory, prefer_discrete);
  factory->Release();
  if (!adapter) return fail("no Direct3D 12 adapter (feature level 11_0)");
  DXGI_ADAPTER_DESC1 ad = {};
  adapter->GetDesc1(&ad);
  char name[160];
  WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
  e->name = name;
  hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                         reinterpret_cast<void **>(&e->dev));
  adapter->Release();
  if (FAILED(hr)) return fail(hr_text("D3D12CreateDevice", hr));

  D3D12_COMMAND_QUEUE_DESC qd = {};
  qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  hr = e->dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
                                  reinterpret_cast<void **>(&e->queue));
  if (FAILED(hr)) return fail(hr_text("CreateCommandQueue", hr));
  hr = e->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                      __uuidof(ID3D12CommandAllocator),
                                      reinterpret_cast<void **>(&e->alloc));
  if (FAILED(hr)) return fail(hr_text("CreateCommandAllocator", hr));
  hr = e->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, e->alloc, nullptr,
                                 __uuidof(ID3D12GraphicsCommandList),
                                 reinterpret_cast<void **>(&e->list));
  if (FAILED(hr)) return fail(hr_text("CreateCommandList", hr));
  e->list->Close();
  hr = e->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                           reinterpret_cast<void **>(&e->fence));
  if (FAILED(hr)) return fail(hr_text("CreateFence", hr));
  e->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!e->event) return fail("CreateEvent failed");
  if (!create_root_signature(e)) return fail(e->last_error);
  if (err) *err = LRT_RESULT_OK;
  return e;
}

extern "C" void lrt_d3d12_engine_destroy(lrt_d3d12_engine *e) {
  if (e) destroy_engine(e);
}

extern "C" const char *lrt_d3d12_engine_device_name(const lrt_d3d12_engine *e) {
  return e ? e->name.c_str() : "";
}

extern "C" const char *lrt_d3d12_engine_last_error(const lrt_d3d12_engine *e) {
  return e ? e->last_error.c_str() : "";
}

static ID3D12PipelineState *get_pso(lrt_d3d12_engine *e, uint32_t w, uint32_t stack) {
  for (auto &s : e->slots)
    if (s.pso && s.w == w && s.stack == stack) return s.pso;

  char w_s[16], stk_s[16];
  std::snprintf(w_s, sizeof(w_s), "%uu", w);
  std::snprintf(stk_s, sizeof(stk_s), "%uu", stack);
  D3D_SHADER_MACRO macros[] = {{"SPIRV_CROSS_CONSTANT_ID_0", w_s},
                               {"SPIRV_CROSS_CONSTANT_ID_1", stk_s},
                               {nullptr, nullptr}};
  ID3DBlob *code = nullptr, *errs = nullptr;
  HRESULT hr = D3DCompile(trace_bvh_hlsl, std::strlen(trace_bvh_hlsl), "trace_bvh.hlsl",
                          macros, nullptr, "main", "cs_5_1", 0, 0, &code, &errs);
  if (FAILED(hr)) {
    std::string m = hr_text("D3DCompile(trace_bvh)", hr);
    if (errs) m += std::string(": ") + (const char *)errs->GetBufferPointer();
    set_err(e, m);
    safe_release(errs);
    safe_release(code);
    return nullptr;
  }
  safe_release(errs);
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = e->root_sig;
  pd.CS.pShaderBytecode = code->GetBufferPointer();
  pd.CS.BytecodeLength = code->GetBufferSize();
  ID3D12PipelineState *pso = nullptr;
  hr = e->dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                          reinterpret_cast<void **>(&pso));
  safe_release(code);
  if (FAILED(hr)) {
    set_err(e, hr_text("CreateComputePipelineState", hr));
    return nullptr;
  }
  for (auto &s : e->slots) {
    if (!s.pso) {
      s = {w, stack, pso};
      return pso;
    }
  }
  safe_release(e->slots[0].pso);
  e->slots[0] = {w, stack, pso};
  return pso;
}

static ID3D12Resource *make_buffer(lrt_d3d12_engine *e, D3D12_HEAP_TYPE heap, uint64_t bytes,
                                   D3D12_RESOURCE_STATES state, bool uav) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = heap;
  D3D12_RESOURCE_DESC rd = {};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Width = align4(bytes);
  rd.Height = 1;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
  ID3D12Resource *r = nullptr;
  HRESULT hr = e->dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                               __uuidof(ID3D12Resource),
                                               reinterpret_cast<void **>(&r));
  if (FAILED(hr)) {
    set_err(e, hr_text("CreateCommittedResource", hr));
    return nullptr;
  }
  return r;
}

static bool fill_upload(lrt_d3d12_engine *e, ID3D12Resource *upload, uint64_t at,
                        const void *src, uint64_t bytes) {
  if (!bytes) return true;
  void *p = nullptr;
  D3D12_RANGE none = {0, 0};
  HRESULT hr = upload->Map(0, &none, &p);
  if (FAILED(hr)) {
    set_err(e, hr_text("Map(upload)", hr));
    return false;
  }
  std::memcpy(static_cast<char *>(p) + at, src, size_t(bytes));
  D3D12_RANGE written = {size_t(at), size_t(at + bytes)};
  upload->Unmap(0, &written);
  return true;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = r;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = before;
  b.Transition.StateAfter = after;
  return b;
}

static bool submit_and_wait(lrt_d3d12_engine *e) {
  HRESULT hr = e->list->Close();
  if (FAILED(hr)) {
    set_err(e, hr_text("CommandList::Close", hr));
    return false;
  }
  ID3D12CommandList *lists[] = {e->list};
  e->queue->ExecuteCommandLists(1, lists);
  const uint64_t value = ++e->fence_value;
  hr = e->queue->Signal(e->fence, value);
  if (FAILED(hr)) {
    set_err(e, hr_text("CommandQueue::Signal", hr));
    return false;
  }
  if (e->fence->GetCompletedValue() < value) {
    e->fence->SetEventOnCompletion(value, e->event);
    WaitForSingleObject(e->event, INFINITE);
  }
  hr = e->dev->GetDeviceRemovedReason();
  if (FAILED(hr)) {
    set_err(e, hr_text("Direct3D 12 device removed", hr));
    return false;
  }
  return true;
}

extern "C" int lrt_d3d12_trace_scene(lrt_d3d12_engine *e, const lrt_tri_scene *s,
                                     const lrt_ray *rays, uint32_t n, lrt_hit *out,
                                     lrt_result *err) {
  if (!e || !s || (n && (!rays || !out))) {
    if (err) *err = LRT_RESULT_INVALID_ARGUMENT;
    return -1;
  }
  if (n == 0) {
    if (err) *err = LRT_RESULT_OK;
    return 0;
  }

  void *blob = nullptr;
  size_t blob_n = 0;
  lrt_result sr = lrt_tri_scene_save_to_memory_edges(s, &blob, &blob_n);
  if (sr != LRT_RESULT_OK) {
    set_err(e, "scene not GPU-traceable (quantized/curve/user?)");
    if (err) *err = sr;
    return -1;
  }
  const lrts_header *h = static_cast<const lrts_header *>(blob);
  const uint32_t w = h->layout;
  lrt_tri_stats st;
  lrt_tri_scene_stats(s, &st);
  const uint32_t stack = (w == 4 || w == 8) ? trace_stack_for(st.max_depth, w) : 0;
  if (stack == 0) {
    set_err(e, (w == 4 || w == 8) ? "BVH too deep for the GPU compute stack"
                                  : "unsupported BVH layout for D3D12 trace (need BVH4/BVH8)");
    std::free(blob);
    if (err) *err = (w == 4 || w == 8) ? LRT_RESULT_TRAVERSAL_OVERFLOW : LRT_RESULT_INVALID_ARGUMENT;
    return -1;
  }
  ID3D12PipelineState *pso = get_pso(e, w, stack);
  if (!pso) {
    std::free(blob);
    if (err) *err = LRT_RESULT_NOT_BUILT;
    return -1;
  }

  const uint64_t nodes_bytes = uint64_t(h->node_count) * h->node_stride;
  const uint64_t blocks_bytes = uint64_t(h->block_count) * h->block_stride;
  const uint64_t rays_bytes = uint64_t(n) * sizeof(lrt_ray);
  const uint64_t hits_bytes = uint64_t(n) * sizeof(lrt_hit);
  // One upload buffer holds nodes, blocks and rays at 256-byte aligned offsets.
  const uint64_t off_nodes = 0;
  const uint64_t off_blocks = (align4(nodes_bytes) + 255u) & ~uint64_t(255u);
  const uint64_t off_rays = (off_blocks + align4(blocks_bytes) + 255u) & ~uint64_t(255u);
  const uint64_t upload_bytes = off_rays + align4(rays_bytes);

  ID3D12Resource *upload = nullptr, *input = nullptr, *hits = nullptr, *readback = nullptr;
  int result = -1;
  lrt_result code = LRT_RESULT_OUT_OF_MEMORY;
  do {
    upload = make_buffer(e, D3D12_HEAP_TYPE_UPLOAD, upload_bytes,
                         D3D12_RESOURCE_STATE_GENERIC_READ, false);
    input = make_buffer(e, D3D12_HEAP_TYPE_DEFAULT, upload_bytes,
                        D3D12_RESOURCE_STATE_COMMON, false);
    hits = make_buffer(e, D3D12_HEAP_TYPE_DEFAULT, hits_bytes,
                       D3D12_RESOURCE_STATE_COMMON, true);
    readback = make_buffer(e, D3D12_HEAP_TYPE_READBACK, hits_bytes,
                           D3D12_RESOURCE_STATE_COPY_DEST, false);
    if (!upload || !input || !hits || !readback) break;
    if (!fill_upload(e, upload, off_nodes, static_cast<const char *>(blob) + h->node_offset,
                     nodes_bytes) ||
        !fill_upload(e, upload, off_blocks, static_cast<const char *>(blob) + h->block_offset,
                     blocks_bytes) ||
        !fill_upload(e, upload, off_rays, rays, rays_bytes))
      break;

    code = LRT_RESULT_NOT_BUILT;
    HRESULT hr = e->alloc->Reset();
    if (SUCCEEDED(hr)) hr = e->list->Reset(e->alloc, pso);
    if (FAILED(hr)) {
      set_err(e, hr_text("command list reset", hr));
      break;
    }
    ID3D12GraphicsCommandList *c = e->list;
    D3D12_RESOURCE_BARRIER pre[2] = {
        transition(input, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
        transition(hits, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    c->ResourceBarrier(2, pre);
    c->CopyBufferRegion(input, 0, upload, 0, upload_bytes);
    D3D12_RESOURCE_BARRIER to_srv = transition(input, D3D12_RESOURCE_STATE_COPY_DEST,
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    c->ResourceBarrier(1, &to_srv);
    c->SetComputeRootSignature(e->root_sig);
    const D3D12_GPU_VIRTUAL_ADDRESS in_va = input->GetGPUVirtualAddress();
    const D3D12_GPU_VIRTUAL_ADDRESS hits_va = hits->GetGPUVirtualAddress();
    c->SetComputeRootShaderResourceView(kRootNodes, in_va + off_nodes);
    c->SetComputeRootShaderResourceView(kRootBlocks, in_va + off_blocks);
    for (uint32_t first = 0; first < n; first += kMaxRaysPerDispatch) {
      const uint32_t count = (std::min)(n - first, kMaxRaysPerDispatch);
      const uint32_t pc[4] = {h->root, h->node_count, h->block_count, count};
      c->SetComputeRoot32BitConstants(kRootConstants, 4, pc, 0);
      c->SetComputeRootShaderResourceView(kRootRays,
                                          in_va + off_rays + uint64_t(first) * sizeof(lrt_ray));
      c->SetComputeRootUnorderedAccessView(kRootHits,
                                           hits_va + uint64_t(first) * sizeof(lrt_hit));
      c->Dispatch((count + 63u) / 64u, 1, 1);
    }
    D3D12_RESOURCE_BARRIER to_copy = transition(hits, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
    c->ResourceBarrier(1, &to_copy);
    c->CopyBufferRegion(readback, 0, hits, 0, hits_bytes);
    if (!submit_and_wait(e)) break;

    void *p = nullptr;
    D3D12_RANGE read = {0, size_t(hits_bytes)};
    hr = readback->Map(0, &read, &p);
    if (FAILED(hr)) {
      set_err(e, hr_text("Map(readback)", hr));
      break;
    }
    std::memcpy(out, p, size_t(hits_bytes));
    D3D12_RANGE none = {0, 0};
    readback->Unmap(0, &none);
    int hit_count = 0;
    for (uint32_t i = 0; i < n; ++i)
      if (out[i].prim_id != LRT_TRI_NO_HIT) ++hit_count;
    result = hit_count;
    code = LRT_RESULT_OK;
  } while (false);

  safe_release(readback);
  safe_release(hits);
  safe_release(input);
  safe_release(upload);
  std::free(blob);
  if (err) *err = code;
  return result;
}

#endif  // _WIN32
