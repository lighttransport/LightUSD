// Compile the shared OpenPBR evaluator and texture helper for every target.
import rt.core.surface;
import rt.core.bsdf_eval;
import rt.core.texture;
import rt.core.env;

RWStructuredBuffer<float4> output;

[shader("compute")]
[numthreads(1, 1, 1)]
void coreSmoke(uint3 id : SV_DispatchThreadID)
{
    SwPtSurface s = {};
    s.n = float3(0, 0, 1);
    s.coatN = s.n;
    s.ior = 1.5;
    s.roughness = 0.5;
    s.coatRoughness = 0.5;
    RtTexDesc texture = {};
    texture.width = 1;
    float pdf;
    float3 c = swPtEvaluateReflection(s, s.n, s.n, float3(0.5), float3(0.04),
                                       float3(0), float3(0.04), 1.0, 0.0, 0.0, pdf);
    output[id.x] = float4(c + swPtEnvironmentCellDirection(texture.width, float2(0.5)),
                          pdf + swWrap(0.5, 0));
}
