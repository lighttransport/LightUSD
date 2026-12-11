// Compile the shared OpenPBR evaluator and texture helper for every target.
import rt.core.surface;
import rt.core.bsdf_eval;
import rt.core.texture;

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
    float pdf;
    float3 c = swPtEvaluateReflection(s, s.n, s.n, float3(0.5), float3(0.04),
                                       float3(0), float3(0.04), 1.0, 0.0, 0.0, pdf);
    output[id.x] = float4(c, pdf + swWrap(0.5, 0));
}
