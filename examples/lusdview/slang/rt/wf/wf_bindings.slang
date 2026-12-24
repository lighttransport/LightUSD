// lusdview wavefront kernels (Slang) - resource bindings.
// Vulkan numbers match raytrace_swbvh.comp's set 0; HLSL registers are pinned
// to the D3D12 host's map (d3d12_raytracer.cc) so every small kernel shares
// one root signature even though each uses a different subset.
module wf_bindings;
import rt.core.bvh;

public struct PushBlock
{
    public float4 invViewProj[4];  // GLSL mat4 columns (column-major)
    public float4 camPos;
    public float4 lightDir;
    public float4 clearColor;
    public uint tlasNodeCount;
    public uint sampleIndex;
    public uint accumEnabled;
    public uint pathParams;
};
[[vk::push_constant]] public ConstantBuffer<PushBlock> pc : register(b0);
public cbuffer WfTile : register(b1) { public uint wfTileY0; public uint wfTileX0; };

[[vk::binding(0, 0)]] public StructuredBuffer<Node> tlasNodes : register(t0);
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] public RWTexture2D<float4> outImg : register(u0);
[[vk::binding(2, 0)]] public StructuredBuffer<Node> blasNodes : register(t1);
[[vk::binding(4, 0)]] public StructuredBuffer<Inst> insts : register(t3);
[[vk::binding(5, 0)]] [[vk::image_format("rgba32f")]] public RWTexture2D<float4> accumImg : register(u1);
[[vk::binding(6, 0)]] public StructuredBuffer<float4> lrtRows : register(t4);
[[vk::binding(15, 0)]] public StructuredBuffer<float> tris : register(t13);  // 9 floats/tri
[[vk::binding(19, 0)]] public StructuredBuffer<int> triMat : register(t17);

public float4 mulColumns(float4 c[4], float4 v)
{
    return c[0] * v.x + c[1] * v.y + c[2] * v.z + c[3] * v.w;
}

public struct WfScene : ISceneGeometry
{
    public uint tlasNodeCount() { return pc.tlasNodeCount; }
    public Node tlasNode(int i) { return tlasNodes[i]; }
    public Node blasNode(int i) { return blasNodes[i]; }
    public Inst inst(int i) { return insts[i]; }
    public float3 triVertex(int tri, int k)
    {
        int b = tri * 9 + k * 3;
        return float3(tris[b], tris[b + 1], tris[b + 2]);
    }
};
