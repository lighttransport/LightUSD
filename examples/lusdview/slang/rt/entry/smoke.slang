// M0 smoke kernel: exercises the shared-core import, a ParameterBlock of
// typed buffers and a [numthreads] entry on every target (SPIR-V, DXIL/HLSL,
// Metal, CUDA). Fills out[i] with the first kDraws rndf() values from seed i
// so hosts can check bit-exactness against the C kernel's rndf().
import rt.core.rng;

static const uint kDraws = 4;

struct SmokeParams
{
    RWStructuredBuffer<float> out;
    uint count;
    uint seedBase;
};

ParameterBlock<SmokeParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void smoke(uint3 tid : SV_DispatchThreadID)
{
    uint i = tid.x;
    if (i >= gParams.count)
        return;
    uint seed = gParams.seedBase + i;
    for (uint k = 0; k < kDraws; ++k)
        gParams.out[i * kDraws + k] = rndf(seed);
}
