// lusdview RT kernel (Slang) - random numbers.
// Bit-exact port of rndf() in raytracer_kernel_src.txt (PCG-RXS-M-XS 32);
// the C kernel's `unsigned* seed` out-parameter becomes `inout uint`.
module rng;

public float rndf(inout uint state)
{
    uint s = state * 747796405u + 2891336453u;
    state = s;
    uint r = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return float((r >> 22u) ^ r) / 4294967296.0f;
}
