// M2 native-Slang probe: camera rays + two-level BVH traversal on the Vulkan
// compute-BVH pipeline layout. Writes a hit-identity colour that the glslang
// build of raytrace_swbvh.comp reproduces under LUSDVIEW_SW_PROBE_HITT, so the
// two images must match exactly. Thin-lens cameras write magenta (not ported).
import rt.core.bvh;
import rt.vk.swbvh_bindings;

void rayForPixel(int2 px, int2 size, out float3 origin, out float3 dir)
{
    float seed = float(px.x * 1973 + px.y * 9277) + float(pc.sampleIndex) * 26699.0;
    float2 jitter = (pc.accumEnabled & 1u) != 0u
                        ? float2(frac(sin(seed) * 43758.5453), frac(sin(seed * 1.37) * 22578.1459)) - 0.5
                        : float2(0.0);
    float2 uv = (float2(px) + 0.5 + jitter) / float2(size);
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 nearH = mulColumns(pc.invViewProj, float4(ndc, 0.0, 1.0));
    float4 farH = mulColumns(pc.invViewProj, float4(ndc, 1.0, 1.0));
    float3 nearW = nearH.xyz / nearH.w;
    float3 farW = farH.xyz / farH.w;
    origin = nearW;
    dir = normalize(farW - nearW);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_DispatchThreadID)
{
    int2 px = int2(gid.xy);
    uint w, h;
    outImg.GetDimensions(w, h);
    int2 size = int2(int(w), int(h));
    if (px.x >= size.x || px.y >= size.y) return;
    if (pc.clearColor.w > 0.0 && pc.lightDir.w > 0.0)
    {
        outImg[px] = float4(1.0, 0.0, 1.0, 1.0);
        return;
    }
    float3 origin, dir;
    rayForPixel(px, size, origin, dir);
    SwbvhScene scene;
    Hit hit;
    float3 c = float3(0.0);
    if (traceClosest(scene, origin, dir, 1e-4, 1e30, hit))
        c = float3(frac(hit.t * 0.37), float(hit.inst & 15) / 15.0, float(hit.tri % 251) / 251.0);
    outImg[px] = float4(c, 1.0);
}
