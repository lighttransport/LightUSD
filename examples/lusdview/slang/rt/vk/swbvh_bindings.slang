// lusdview RT kernel (Slang) - Vulkan compute-BVH resource bindings.
// Mirrors raytrace_swbvh.comp's descriptor set 0 and 128-byte push block, so
// the native Slang kernel runs on vk_renderer's existing pipeline layout.
module swbvh_bindings;
import rt.core.bvh;

public struct PushBlock
{
    public float4 invViewProj[4];  // GLSL mat4 columns (column-major)
    public float4 camPos;          // xyz camera, w RenderMode
    public float4 lightDir;
    public float4 clearColor;
    public uint tlasNodeCount;
    public uint sampleIndex;
    public uint accumEnabled;
    public uint pathParams;
};
[[vk::push_constant]] public ConstantBuffer<PushBlock> pc;

[[vk::binding(0, 0)]] public StructuredBuffer<Node> tlasNodes;
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] public RWTexture2D<float4> outImg;
[[vk::binding(2, 0)]] public StructuredBuffer<Node> blasNodes;
[[vk::binding(4, 0)]] public StructuredBuffer<Inst> insts;
[[vk::binding(15, 0)]] public StructuredBuffer<float> tris;  // 9 floats/tri

// GLSL `M * v` for a column-major mat4 given as columns.
public float4 mulColumns(float4 c[4], float4 v)
{
    return c[0] * v.x + c[1] * v.y + c[2] * v.z + c[3] * v.w;
}

public struct SwbvhScene : ISceneGeometry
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
