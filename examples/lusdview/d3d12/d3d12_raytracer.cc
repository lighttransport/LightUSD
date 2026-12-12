// SPDX-License-Identifier: Apache-2.0
// Headless D3D12 compute path tracer: see d3d12_raytracer.hh.
//
// Resource layout. The DXIL comes from the same Slang source as the Vulkan
// native kernel; Slang assigns HLSL registers from the Vulkan bindings:
//   t0 tlasNodes   t1 blasNodes  t2 matRows    t3 insts      t4 lrtRows
//   t5 lightRows   t6 envCube    t7-t8 unused  t9 texelWords t10 texDescs
//   t11 matTexIds  t12 matTexParams  t13 tris  t14 nrms      t15 cols
//   t16 uvs        t17 triMat    t18 faceIds   t19..t274 Ptex images[256]
//   t275 graphRows t276 uvs1     t277 triBackMat  t278 geomPropDescs
//   t279 geomPropValues  t280 gsS  t281 gsN  t282 gsC  t283 gsF
//   u0 outImg  u1 accumImg   s0 env sampler  s3..s258 Ptex samplers
//   b0 push block (128 bytes, root constants)  b1 tile origin (first row, first column)
// The compact (no-MaterialX) variant leaves t275, t278, t279 unused.
#include "d3d12_raytracer.hh"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gpu_scene.hh"
#include "log.hh"
#include "rt_bvh.hh"
#include "rt_scene_build.hh"
#include "sw_bvh_scene.hh"
#include "swbvh_path_d3d12.h"
#include "swbvh_path_full_d3d12.h"

using Microsoft::WRL::ComPtr;

namespace lusdview {
namespace {

constexpr UINT kSrvCount = 284;   // t0..t283
constexpr UINT kUavCount = 2;     // u0..u1
constexpr UINT kSamplerCount = 259;  // s0..s258
constexpr UINT kPtexBase = 19;
constexpr UINT kPtexCount = 256;

struct PushBlock {  // must match SwRtPushC / the shader's PushBlock
  float invViewProj[16];
  float camPos[4];
  float lightDir[4];
  float clearColor[4];
  uint32_t tlasNodeCount;
  uint32_t sampleIndex;
  uint32_t accumEnabled;
  uint32_t pathParams;
};
static_assert(sizeof(PushBlock) == 128, "push block is 32 root constants");

std::string HrString(const char* what, HRESULT hr) {
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lx)", what,
                static_cast<unsigned long>(hr));
  return buf;
}

std::string Narrow(const wchar_t* w) {
  std::string out;
  for (; w && *w; ++w) out.push_back(*w < 128 ? static_cast<char>(*w) : '?');
  return out;
}

}  // namespace

struct D3D12RayTracer::Impl {
  ComPtr<IDXGIFactory6> factory;
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  HANDLE fenceEvent{nullptr};
  UINT64 fenceValue{0};
  ComPtr<ID3D12RootSignature> rootSignature;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12DescriptorHeap> viewHeap;     // shader visible SRV/UAV
  ComPtr<ID3D12DescriptorHeap> samplerHeap;  // shader visible
  UINT viewStride{0};
  std::string adapterName;
  bool fullShader{false};

  std::vector<ComPtr<ID3D12Resource>> sceneBuffers;
  ComPtr<ID3D12Resource> envCube, whiteImage;
  ComPtr<ID3D12Resource> outImage, accumImage, readback;
  int imageW{0}, imageH{0};
  uint32_t tlasNodeCount{0};
  size_t triCount{0};

  ~Impl() {
    if (fenceEvent) CloseHandle(fenceEvent);
  }

  bool waitIdle(std::string* err) {
    const UINT64 value = ++fenceValue;
    HRESULT hr = queue->Signal(fence.Get(), value);
    if (FAILED(hr)) { *err = HrString("Signal", hr); return false; }
    if (fence->GetCompletedValue() < value) {
      fence->SetEventOnCompletion(value, fenceEvent);
      WaitForSingleObject(fenceEvent, INFINITE);
    }
    hr = device->GetDeviceRemovedReason();
    if (FAILED(hr)) {
      *err = HrString("D3D12 device removed (GPU watchdog/TDR or fault)", hr);
      return false;
    }
    return true;
  }

  bool submit(std::string* err) {
    HRESULT hr = list->Close();
    if (FAILED(hr)) { *err = HrString("Close", hr); return false; }
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (!waitIdle(err)) return false;
    allocator->Reset();
    list->Reset(allocator.Get(), pipeline.Get());
    return true;
  }

  ComPtr<ID3D12Resource> createBuffer(UINT64 bytes, D3D12_HEAP_TYPE heap,
                                      D3D12_RESOURCE_STATES state,
                                      std::string* err) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = std::max<UINT64>(bytes, 4);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) { *err = HrString("CreateCommittedResource(buffer)", hr); r.Reset(); }
    return r;
  }

  // Upload `bytes` into a new default-heap buffer (via a staging buffer).
  ComPtr<ID3D12Resource> uploadBuffer(const void* data, size_t bytes,
                                      std::string* err) {
    ComPtr<ID3D12Resource> dst = createBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT,
                                              D3D12_RESOURCE_STATE_COMMON, err);
    ComPtr<ID3D12Resource> staging = createBuffer(
        bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, err);
    if (!dst || !staging) return nullptr;
    void* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, &mapped))) {
      *err = "Map(upload) failed";
      return nullptr;
    }
    std::memcpy(mapped, data, bytes);
    staging->Unmap(0, nullptr);
    list->CopyBufferRegion(dst.Get(), 0, staging.Get(), 0, bytes);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = dst.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &b);
    if (!submit(err)) return nullptr;  // staging must outlive the copy
    return dst;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE viewSlot(UINT index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = viewHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * viewStride;
    return h;
  }

  // Structured-buffer SRV at register t<reg>.
  void structuredSrv(UINT reg, ID3D12Resource* buffer, UINT stride,
                     size_t elements) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.NumElements = static_cast<UINT>(std::max<size_t>(elements, 1));
    d.Buffer.StructureByteStride = stride;
    device->CreateShaderResourceView(buffer, &d, viewSlot(reg));
  }

  template <typename T>
  bool bindVector(UINT reg, const std::vector<T>& v, std::string* err) {
    static const T zero{};
    const void* data = v.empty() ? static_cast<const void*>(&zero) : v.data();
    const size_t count = std::max<size_t>(v.size(), 1);
    ComPtr<ID3D12Resource> b = uploadBuffer(data, count * sizeof(T), err);
    if (!b) return false;
    structuredSrv(reg, b.Get(), sizeof(T), count);
    sceneBuffers.push_back(b);
    return true;
  }

  // Bind raw bytes as a structured buffer of `stride`-byte elements.
  bool bindBytes(UINT reg, const void* data, size_t bytes, UINT stride,
                 std::string* err) {
    uint8_t zero[64] = {};
    if (bytes == 0) { data = zero; bytes = stride; }
    ComPtr<ID3D12Resource> b = uploadBuffer(data, bytes, err);
    if (!b) return false;
    structuredSrv(reg, b.Get(), stride, bytes / stride);
    sceneBuffers.push_back(b);
    return true;
  }

  ComPtr<ID3D12Resource> createTexture(UINT w, UINT h, UINT16 layers,
                                       DXGI_FORMAT format, bool uav,
                                       D3D12_RESOURCE_STATES state,
                                       std::string* err) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = layers;
    rd.MipLevels = 1;
    rd.Format = format;
    rd.SampleDesc.Count = 1;
    rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                   : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) { *err = HrString("CreateCommittedResource(texture)", hr); r.Reset(); }
    return r;
  }

  // Placeholder images: a black cube for the environment and one white texel
  // for every Ptex image slot (software atlases cover regular textures).
  bool createPlaceholders(std::string* err) {
    envCube = createTexture(1, 1, 6, DXGI_FORMAT_R8G8B8A8_UNORM, false,
                            D3D12_RESOURCE_STATE_COMMON, err);
    whiteImage = createTexture(1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, false,
                               D3D12_RESOURCE_STATE_COMMON, err);
    if (!envCube || !whiteImage) return false;
    // Upload texels through a staging buffer (256-byte row pitch).
    ComPtr<ID3D12Resource> staging = createBuffer(
        7 * 512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, err);
    if (!staging) return false;
    uint8_t* mapped = nullptr;
    staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    std::memset(mapped, 0, 7 * 512);
    for (int f = 0; f < 6; ++f) mapped[f * 512 + 3] = 255;  // black, alpha 1
    std::memset(mapped + 6 * 512, 255, 4);                  // white
    staging->Unmap(0, nullptr);
    for (UINT i = 0; i < 7; ++i) {
      D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
      dst.pResource = i < 6 ? envCube.Get() : whiteImage.Get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = i < 6 ? i : 0;
      src.pResource = staging.Get();
      src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint.Offset = i * 512;
      src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256};
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (int i = 0; i < 2; ++i) {
      b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b[i].Transition.pResource = i == 0 ? envCube.Get() : whiteImage.Get();
      b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    list->ResourceBarrier(2, b);
    if (!submit(err)) return false;

    D3D12_SHADER_RESOURCE_VIEW_DESC cube{};
    cube.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cube.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    cube.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    cube.TextureCube.MipLevels = 1;
    device->CreateShaderResourceView(envCube.Get(), &cube, viewSlot(6));
    D3D12_SHADER_RESOURCE_VIEW_DESC tex{};
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    tex.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    tex.Texture2D.MipLevels = 1;
    for (UINT i = 0; i < kPtexCount; ++i)
      device->CreateShaderResourceView(whiteImage.Get(), &tex,
                                       viewSlot(kPtexBase + i));
    device->CreateShaderResourceView(whiteImage.Get(), &tex, viewSlot(7));
    device->CreateShaderResourceView(whiteImage.Get(), &tex, viewSlot(8));

    D3D12_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    const UINT sstride = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    D3D12_CPU_DESCRIPTOR_HANDLE h = samplerHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kSamplerCount; ++i) {
      device->CreateSampler(&s, h);
      h.ptr += sstride;
    }
    return true;
  }

  bool createRootSignature(std::string* err) {
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = kSrvCount;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = kUavCount;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = kSrvCount;
    D3D12_DESCRIPTOR_RANGE samplerRange{};
    samplerRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplerRange.NumDescriptors = kSamplerCount;

    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.Num32BitValues = sizeof(PushBlock) / 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 1;
    params[1].Constants.Num32BitValues = 2;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 2;
    params[2].DescriptorTable.pDescriptorRanges = ranges;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &samplerRange;
    for (auto& p : params) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 4;
    desc.pParameters = params;
    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                             &blob, &error);
    if (FAILED(hr)) {
      *err = HrString("D3D12SerializeRootSignature", hr);
      if (error) *err += std::string(": ") +
                         static_cast<const char*>(error->GetBufferPointer());
      return false;
    }
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(),
                                     blob->GetBufferSize(),
                                     IID_PPV_ARGS(&rootSignature));
    if (FAILED(hr)) { *err = HrString("CreateRootSignature", hr); return false; }
    return true;
  }

  bool createPipeline(bool full, std::string* err) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rootSignature.Get();
    d.CS.pShaderBytecode = full ? kSlangSwbvhPathFullDxil : kSlangSwbvhPathDxil;
    d.CS.BytecodeLength = full ? kSlangSwbvhPathFullDxilSize : kSlangSwbvhPathDxilSize;
    // LUSDVIEW_D3D12_DXIL=<file>: load this variant's DXIL from disk
    // (compiler/optimization experiments without a rebuild).
    std::vector<char> fileDxil;
    if (const char* path = std::getenv(full ? "LUSDVIEW_D3D12_DXIL_FULL"
                                            : "LUSDVIEW_D3D12_DXIL")) {
      if (FILE* f = std::fopen(path, "rb")) {
        std::fseek(f, 0, SEEK_END);
        fileDxil.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        fileDxil.resize(std::fread(fileDxil.data(), 1, fileDxil.size(), f));
        std::fclose(f);
      }
      if (fileDxil.empty()) { *err = std::string("cannot read DXIL ") + path; return false; }
      d.CS.pShaderBytecode = fileDxil.data();
      d.CS.BytecodeLength = fileDxil.size();
      LOGI("D3D12: DXIL from %s (%zu bytes)", path, fileDxil.size());
    }
    LOGI("D3D12: creating compute pipeline%s (driver compile)...",
         full ? " (MaterialX)" : "");
    const auto start = std::chrono::steady_clock::now();
    pipeline.Reset();
    HRESULT hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pipeline));
    if (FAILED(hr)) { *err = HrString("CreateComputePipelineState", hr); return false; }
    LOGI("D3D12 compute-BVH path%s pipeline: %.1f s (DXIL %.0f KiB)",
         full ? " (MaterialX)" : "",
         std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
         static_cast<double>(d.CS.BytecodeLength) / 1024.0);
    fullShader = full;
    return true;
  }

  bool ensureImages(int w, int h, std::string* err) {
    if (outImage && w == imageW && h == imageH) return true;
    outImage = createTexture(w, h, 1, DXGI_FORMAT_R8G8B8A8_UNORM, true,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, err);
    accumImage = createTexture(w, h, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, true,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, err);
    if (!outImage || !accumImage) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    device->CreateUnorderedAccessView(outImage.Get(), nullptr, &u, viewSlot(kSrvCount));
    u.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    device->CreateUnorderedAccessView(accumImage.Get(), nullptr, &u,
                                      viewSlot(kSrvCount + 1));
    const UINT64 pitch = (static_cast<UINT64>(w) * 16 + 255) & ~UINT64(255);
    readback = createBuffer(pitch * h, D3D12_HEAP_TYPE_READBACK,
                            D3D12_RESOURCE_STATE_COPY_DEST, err);
    if (!readback) return false;
    imageW = w;
    imageH = h;
    return true;
  }
};

D3D12RayTracer::D3D12RayTracer() : impl_(new Impl) {}
D3D12RayTracer::~D3D12RayTracer() {
  if (impl_ && impl_->queue) {
    std::string ignored;
    impl_->waitIdle(&ignored);
  }
}

const std::string& D3D12RayTracer::adapterName() const { return impl_->adapterName; }
size_t D3D12RayTracer::triangleCount() const { return impl_->triCount; }
bool D3D12RayTracer::usesMaterialXShader() const { return impl_->fullShader; }

bool D3D12RayTracer::init(int adapterIndex, std::string* err) {
  Impl& d = *impl_;
  if (d.device) return true;
  if (const char* dbg = std::getenv("LUSDVIEW_D3D12_DEBUG"); dbg && std::atoi(dbg)) {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
  }
  HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&d.factory));
  if (FAILED(hr)) { *err = HrString("CreateDXGIFactory2", hr); return false; }
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter1> a;
    if (d.factory->EnumAdapterByGpuPreference(
            i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) ==
        DXGI_ERROR_NOT_FOUND)
      break;
    DXGI_ADAPTER_DESC1 desc{};
    a->GetDesc1(&desc);
    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    if (adapterIndex >= 0 && static_cast<int>(i) != adapterIndex) continue;
    if (SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0,
                                    IID_PPV_ARGS(&d.device)))) {
      d.adapter = a;
      d.adapterName = Narrow(desc.Description);
      break;
    }
  }
  if (!d.device) { *err = "no D3D12 feature level 12.0 hardware adapter"; return false; }
  LOGI("D3D12: device on %s", d.adapterName.c_str());

  D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
  if (FAILED(d.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm,
                                           sizeof(sm))) ||
      sm.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
    *err = "D3D12 adapter lacks shader model 6.6 (" + d.adapterName + ")";
    d.device.Reset();
    return false;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
  d.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts));
  if (!opts.TypedUAVLoadAdditionalFormats) {
    *err = "D3D12 adapter lacks typed UAV loads of R32G32B32A32_FLOAT";
    d.device.Reset();
    return false;
  }

  D3D12_COMMAND_QUEUE_DESC q{};
  q.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
  hr = d.device->CreateCommandQueue(&q, IID_PPV_ARGS(&d.queue));
  if (FAILED(hr)) { *err = HrString("CreateCommandQueue", hr); return false; }
  hr = d.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                        IID_PPV_ARGS(&d.allocator));
  if (FAILED(hr)) { *err = HrString("CreateCommandAllocator", hr); return false; }
  hr = d.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                   d.allocator.Get(), nullptr,
                                   IID_PPV_ARGS(&d.list));
  if (FAILED(hr)) { *err = HrString("CreateCommandList", hr); return false; }
  hr = d.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d.fence));
  if (FAILED(hr)) { *err = HrString("CreateFence", hr); return false; }
  d.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  D3D12_DESCRIPTOR_HEAP_DESC hv{};
  hv.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  hv.NumDescriptors = kSrvCount + kUavCount;
  hv.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  hr = d.device->CreateDescriptorHeap(&hv, IID_PPV_ARGS(&d.viewHeap));
  if (FAILED(hr)) { *err = HrString("CreateDescriptorHeap(view)", hr); return false; }
  D3D12_DESCRIPTOR_HEAP_DESC hs{};
  hs.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  hs.NumDescriptors = kSamplerCount;
  hs.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  hr = d.device->CreateDescriptorHeap(&hs, IID_PPV_ARGS(&d.samplerHeap));
  if (FAILED(hr)) { *err = HrString("CreateDescriptorHeap(sampler)", hr); return false; }
  d.viewStride = d.device->GetDescriptorHandleIncrementSize(
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

  // Null-fill every view slot; real views overwrite their registers.
  D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
  nullSrv.Format = DXGI_FORMAT_R32_FLOAT;
  nullSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  nullSrv.Buffer.NumElements = 1;
  for (UINT i = 0; i < kSrvCount; ++i)
    d.device->CreateShaderResourceView(nullptr, &nullSrv, d.viewSlot(i));

  if (!d.createRootSignature(err)) return false;
  // The pipeline is created in build(), once the scene picks the variant.
  d.list->Close();
  d.allocator->Reset();
  d.list->Reset(d.allocator.Get(), nullptr);
  if (!d.createPlaceholders(err)) return false;
  LOGI("D3D12 compute path tracer on %s", d.adapterName.c_str());
  return true;
}

bool D3D12RayTracer::build(const DrawScene& scene, uint32_t purposeVisibleMask,
                           size_t textureBudgetBytes, std::string* err) {
  Impl& d = *impl_;
  if (!d.device) { *err = "D3D12 tracer not initialized"; return false; }
  if (!d.waitIdle(err)) return false;
  d.sceneBuffers.clear();

  HostScene hs;
  if (!scene.meshes.empty() &&
      !BuildHostScene(scene, /*maxTris=*/0, /*maxInstances=*/0,
                      /*displacementScale=*/0.0f, &hs, err, nullptr, nullptr,
                      /*textureBudgetBytes=*/0, nullptr, purposeVisibleMask,
                      true, false))
    return false;
  SwBvhMaterialData m;
  BuildSwBvhMaterialData(scene.materials, scene.textures, scene.lights,
                         textureBudgetBytes, &m);
  std::vector<HostGeomPropDesc> geomPropDescs;
  std::vector<float> geomPropValues;
  PackGeomProps(hs.geomProps, hs.triCount * 3u, &geomPropDescs, &geomPropValues);

  const bool full = MaterialsNeedFullRtShader(scene.materials);
  if ((!d.pipeline || full != d.fullShader) && !d.createPipeline(full, err))
    return false;
  for (const DrawLightCPU& light : scene.lights)
    if (light.envmapTexture >= 0) {
      LOGW("D3D12 tracer: dome/env map lights render black (no IBL cube yet)");
      break;
    }

  struct Vec4 { float v[4]; };
  const auto asVec4 = [](const std::vector<float>& f) {
    std::vector<Vec4> out((f.size() + 3) / 4);
    if (!f.empty()) std::memcpy(out.data(), f.data(), f.size() * sizeof(float));
    return out;
  };
  const std::vector<uint32_t> noUint;
  // texelWords: the byte table padded to whole 32-bit words.
  std::vector<uint32_t> texelWords((m.textures.texels.size() + 3) / 4, 0u);
  if (!m.textures.texels.empty())
    std::memcpy(texelWords.data(), m.textures.texels.data(), m.textures.texels.size());
  if (texelWords.empty()) texelWords.push_back(0xffffffffu);
  bool ok = d.bindVector(0, hs.tlas, err) && d.bindVector(1, hs.blas, err) &&
            d.bindVector(2, asVec4(m.matRows), err) &&
            d.bindVector(3, hs.instances, err) &&
            d.bindVector(4, asVec4(m.lrtRows), err) &&
            d.bindVector(5, asVec4(m.lightRows), err) &&
            d.bindVector(9, texelWords, err);
  if (ok) {
    HostTextureDesc dummyDesc;
    for (int& layer : dummyDesc.udimLayer) layer = -1;
    std::vector<HostTextureDesc> descs = m.textures.textures;
    if (descs.empty()) descs.push_back(dummyDesc);
    ok = d.bindVector(10, descs, err) &&
         d.bindVector(11, m.textures.matTex, err) &&
         d.bindVector(12, m.textures.matTexParam, err) &&
         d.bindVector(13, hs.tris, err) && d.bindVector(14, hs.nrms, err) &&
         d.bindVector(15, hs.cols, err) && d.bindVector(16, hs.uv, err) &&
         d.bindVector(17, hs.mat, err) && d.bindVector(18, hs.face, err) &&
         d.bindVector(275, m.graphRows, err) && d.bindVector(276, hs.uv1, err) &&
         d.bindVector(277, hs.backMat, err) &&
         d.bindVector(278, geomPropDescs, err) &&
         d.bindVector(279, geomPropValues, err) &&
         d.bindVector(280, std::vector<float>{}, err) &&
         d.bindVector(281, noUint, err) &&
         d.bindVector(282, std::vector<int>{}, err) &&
         d.bindVector(283, std::vector<float>{}, err);
  }
  if (!ok) return false;
  d.tlasNodeCount = static_cast<uint32_t>(hs.tlas.size());
  d.triCount = hs.triCount;
  LOGI("D3D12 scene: %zu tris, %zu instances, %zu materials, %zu textures (%s shader)",
       hs.triCount, hs.instCount, scene.materials.size(), m.textures.textures.size(),
       full ? "MaterialX" : "compact");
  return true;
}

bool D3D12RayTracer::trace(const D3D12TraceParams& p, int w, int h,
                           std::vector<float>* linearRgba, std::string* err) {
  Impl& d = *impl_;
  if (!d.device || d.tlasNodeCount == 0) { *err = "D3D12 scene not built"; return false; }
  if (!d.ensureImages(w, h, err)) return false;

  PushBlock pc{};
  std::memcpy(pc.invViewProj, p.invViewProj, sizeof(pc.invViewProj));
  pc.camPos[0] = p.camPos[0]; pc.camPos[1] = p.camPos[1]; pc.camPos[2] = p.camPos[2];
  pc.camPos[3] = 0.0f;  // RenderMode::Shaded
  float lx = p.lightDir[0], ly = p.lightDir[1], lz = p.lightDir[2];
  float ll = std::sqrt(lx * lx + ly * ly + lz * lz);
  if (ll <= 1.0e-12f) { lx = 0.5f; ly = 0.8f; lz = 0.6f; ll = std::sqrt(lx * lx + ly * ly + lz * lz); }
  pc.lightDir[0] = lx / ll; pc.lightDir[1] = ly / ll; pc.lightDir[2] = lz / ll;
  pc.lightDir[3] = p.focusDistance;
  for (int i = 0; i < 3; ++i) pc.clearColor[i] = p.clearColor[i];
  pc.clearColor[3] = (p.focusDistance > 0.0f && p.apertureRadius > 0.0f) ? p.apertureRadius : 0.0f;
  pc.tlasNodeCount = d.tlasNodeCount;
  pc.accumEnabled = 1u;
  pc.pathParams = (p.maxDepth & 0xffu) | ((p.rrDepth & 0xffu) << 8u) |
                  ((p.seed & 0x7fu) << 16u) |
                  ((std::min(p.maxSubsurfaceEvents, 255u) & 0xffu) << 23u) |
                  0x80000000u;

  const UINT groupsX = (static_cast<UINT>(w) + 7) / 8;
  const UINT groupsY = (static_cast<UINT>(h) + 7) / 8;
  // Each tile is one GPU job, kept well under the Windows watchdog (TDR, 2 s).
  // A tile starts at bandRows rows and adapts: a slow tile halves the group
  // budget, a fast one grows it back. Tiles narrower than the image split a
  // row of 8x8 groups. Subsurface-heavy rows (bubblegum's ball) cost >10x the
  // background, so a fixed band either wastes time or trips the watchdog.
  const UINT maxGroups = groupsX * groupsY;
  UINT tileGroups = p.bandRows ? std::max(1u, p.bandRows / 8u) * groupsX : maxGroups;
  const double kTargetTileSeconds = 0.4;
  const auto start = std::chrono::steady_clock::now();
  ID3D12DescriptorHeap* heaps[] = {d.viewHeap.Get(), d.samplerHeap.Get()};
  double slowestBand = 0.0;
  uint32_t slowestSample = 0;
  auto lastProgress = start;
  uint64_t jobs = 0;
  for (uint32_t s = 0; s < p.samples; ++s) {
    pc.sampleIndex = s;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - lastProgress).count() > 10.0) {
      LOGI("D3D12 progress: %u/%u spp, %.1f s, %llu GPU jobs, tile %u groups",
           s, p.samples, std::chrono::duration<double>(now - start).count(),
           static_cast<unsigned long long>(jobs), tileGroups);
      lastProgress = now;
    }
    UINT gx = 0, gy = 0;
    while (gy < groupsY) {
      UINT tw, th;  // tile size in 8x8 groups
      if (gx == 0 && tileGroups >= groupsX) {  // whole rows
        tw = groupsX;
        th = std::min(groupsY - gy, tileGroups / groupsX);
      } else {  // part of one group row
        tw = std::min(groupsX - gx, tileGroups);
        th = 1u;
      }
      d.list->SetComputeRootSignature(d.rootSignature.Get());
      d.list->SetPipelineState(d.pipeline.Get());
      d.list->SetDescriptorHeaps(2, heaps);
      d.list->SetComputeRoot32BitConstants(0, sizeof(PushBlock) / 4, &pc, 0);
      const UINT origin[2] = {gy * 8u, gx * 8u};
      const UINT bandY0 = origin[0];
      d.list->SetComputeRoot32BitConstants(1, 2, origin, 0);
      d.list->SetComputeRootDescriptorTable(2, d.viewHeap->GetGPUDescriptorHandleForHeapStart());
      d.list->SetComputeRootDescriptorTable(3, d.samplerHeap->GetGPUDescriptorHandleForHeapStart());
      d.list->Dispatch(tw, th, 1);
      D3D12_RESOURCE_BARRIER uav{};
      uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      uav.UAV.pResource = d.accumImage.Get();
      d.list->ResourceBarrier(1, &uav);
      const auto bandStart = std::chrono::steady_clock::now();
      ++jobs;
      if (!d.submit(err)) {  // one tile per GPU job (watchdog)
        char where[160];
        std::snprintf(where, sizeof(where),
                      " at sample %u, tile rows %u-%u cols %u-%u (slowest tile "
                      "so far %.3f s, sample %u)", s, bandY0,
                      std::min<UINT>(bandY0 + th * 8u, h) - 1u, origin[1],
                      std::min<UINT>(origin[1] + tw * 8u, w) - 1u,
                      slowestBand, slowestSample);
        *err += where;
        return false;
      }
      const double bandSeconds = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - bandStart).count();
      if (bandSeconds > slowestBand) {
        slowestBand = bandSeconds;
        slowestSample = s;
      }
      const UINT done = tw * th;
      if (bandSeconds > kTargetTileSeconds)
        tileGroups = std::max(1u, static_cast<UINT>(done * kTargetTileSeconds / bandSeconds / 2.0));
      else if (bandSeconds < kTargetTileSeconds * 0.25 && done >= tileGroups)
        tileGroups = std::min(maxGroups, tileGroups * 2u);
      gx += tw;
      if (gx >= groupsX) { gx = 0; gy += th; }
    }
  }
  LOGI("D3D12 slowest tile %.3f s (sample %u), final tile %u groups",
       slowestBand, slowestSample, tileGroups);
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  // Read back the accumulator (sum of samples) and normalize.
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = d.accumImage.Get();
  b.Transition.Subresource = 0;
  b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  d.list->ResourceBarrier(1, &b);
  const UINT pitch = (static_cast<UINT>(w) * 16 + 255) & ~255u;
  D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
  dst.pResource = d.readback.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT,
                                   static_cast<UINT>(w), static_cast<UINT>(h), 1, pitch};
  src.pResource = d.accumImage.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  d.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  d.list->ResourceBarrier(1, &b);
  if (!d.submit(err)) return false;

  const float inv = 1.0f / static_cast<float>(std::max(p.samples, 1u));
  linearRgba->assign(static_cast<size_t>(w) * h * 4, 1.0f);
  const uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(pitch) * h};
  if (FAILED(d.readback->Map(0, &range, reinterpret_cast<void**>(const_cast<uint8_t**>(&mapped))))) {
    *err = "Map(readback) failed";
    return false;
  }
  for (int y = 0; y < h; ++y) {
    const float* row = reinterpret_cast<const float*>(mapped + static_cast<size_t>(y) * pitch);
    float* out = linearRgba->data() + static_cast<size_t>(y) * w * 4;
    for (int x = 0; x < w; ++x)
      for (int c = 0; c < 3; ++c) out[x * 4 + c] = row[x * 4 + c] * inv;
  }
  D3D12_RANGE none{0, 0};
  d.readback->Unmap(0, &none);
  LOGI("D3D12 path trace: %u spp at %dx%d in %.2f s (%.2f s/spp, %u-row bands)",
       p.samples, w, h, seconds, seconds / std::max(p.samples, 1u),
       p.bandRows);
  return true;
}

}  // namespace lusdview
