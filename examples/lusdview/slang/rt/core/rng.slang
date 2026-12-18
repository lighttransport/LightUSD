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

public uint swHash(uint x) {
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  return x ^ (x >> 16u);
}

public float swRandom(inout uint state) {
  state = state * 747796405u + 2891336453u;
  uint r = ( (state >> ( (state >> 28u) + 4u)) ^ state) * 277803737u;
  return float( (r >> 22u) ^ r) / 4294967296.0;
}
