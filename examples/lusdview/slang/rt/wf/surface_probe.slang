// Compile-time probe: the material half of the path tracer alone (camera hit
// -> swResolvePtSurface with MaterialX + textures). Output = base colour.
#define LUSDVIEW_SW_MATERIALX 1
#define LUSDVIEW_SW_PATH_ONLY 1
#define LUSDVIEW_SW_NO_MAIN 1
#include "../vk/swbvh_path_shared.slang"

cbuffer SwBand : register(b1) { uint swBandY0; uint swBandX0; };

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
  int2 px = int2(gid.xy) + int2(int(swBandX0), int(swBandY0));
  int2 size = imageSizeOf(outImg);
  if (px.x >= size.x || px.y >= size.y) return;
  float3 origin, dir;
  swRayForPixel(px, size, origin, dir);
  int iid, tri; float2 bc; bool front; float hitT;
  float3 c = float3(0.0);
  if (traceClosestSW(origin, dir, iid, tri, bc, front, hitT)) {
    SwPtSurface s; swResolvePtSurface(iid, tri, bc, front, -dir, s);
    c = s.base + s.emission + s.subsurfaceColor * s.subsurface;
  }
  float4 sum = accumImg[px];
  sum.rgb = pc.sampleIndex == 0u ? c : sum.rgb + c;
  sum.a = 1.0;
  accumImg[px] = sum;
  outImg[px] = float4(c, 1.0);
}
