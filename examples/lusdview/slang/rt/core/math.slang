// Shared path tracing math.
module math;

public float swPtPower(float a, float b) {
  float aa = a * a, bb = b * b;
  return aa / max(aa + bb, 1.0e-20);
}

public float swPtLum(float3 c) { return max(dot(c, float3(0.2126, 0.7152, 0.0722)), 0.0); }

public float swPtSpectralIor(float iorD, float abbe, float dispersion, int channel) {
  if (dispersion <= 0.0 || abbe <= 0.0) return iorD;
  const float lc = 0.6562725, ld = 0.5875618, lf = 0.4861327;
  float delta = (iorD - 1.0) / max(abbe, 1.0) * dispersion;
  float ic = 1.0 / (lc * lc), id = 1.0 / (ld * ld);
  float iff = 1.0 / (lf * lf);
  float B = delta / max(iff - ic, 1.0e-6), A = iorD - B * id;
  float lambda = channel == 0 ? lc : (channel == 1 ? ld : lf);
  return max(A + B / (lambda * lambda), 1.0001);
}
