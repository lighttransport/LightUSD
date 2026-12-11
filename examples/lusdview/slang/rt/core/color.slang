// Shared color-space and texture-transfer conversions.
module color;

public float3 srgbToLinear(float3 c) {
  return lerp(c / 12.92, pow( (c + 0.055) / 1.055, float3(2.4)), step(0.04045, c));
}




public float3 linearToSrgb(float3 c) {
  c = clamp(c, 0.0, 1.0);
  float3 lo = c * 12.92;
  float3 hi = 1.055 * pow(c, float3(1.0 / 2.4)) - 0.055;
  return select((c > float3(0.0031308)), hi, lo);
}

public float3 mtlxCorrectSampleTransfer(float3 c, int correction) {
  if (correction == 0) return c;
  for (int i = 0; i < 3; ++ i) {
    float x = c[i];
    if (correction <= 5 || correction == 11) {
      if (correction == 1) {
        float a = abs(x);
        c[i] = sign(x) * (a <= 0.0031308 ? 12.92 * a
                    : 1.055 * pow(a, 1.0 / 2.4) - 0.055);
        continue;
      }
      float a = abs(x);
      x = sign(x) * (a <= 0.0031308 ? 12.92 * a
                   : 1.055 * pow(a, 1.0 / 2.4) - 0.055);
    }
    int transfer = correction >= 11 ? 6 : (correction >= 6 ? correction - 5 : correction);
    float a = abs(x), y;
    if (transfer == 1)
      y = a <= 0.04045 ? a / 12.92 : pow( (a + 0.055) / 1.055, 2.4);
    else if (transfer == 6)
      y = x > 0.0 ? pow(a, 2.4) : 0.0;
    else {
      float gamma = transfer == 2 ? 2.2 : transfer == 3 ? 1.8
                    : transfer == 4 ? 2.4 : 563.0 / 256.0;
      y = pow(a, gamma);
    }
    c[i] = sign(x) * y;
  }
  return c;
}

public float3 mtlxColorPrimariesToRec709(float3 c, int mode) {
  if (mode == 1) return mul(c, float3x3(1.70505, - 0.13026, - 0.02400,
                            - 0.62179, 1.14080, - 0.12897,
                            - 0.08326, - 0.01054, 1.15297));
  if (mode == 2) return mul(c, float3x3(2.52169, - 0.27648, - 0.01538,
                            - 1.13413, 1.37272, - 0.15298,
                            - 0.38756, - 0.09624, 1.16836));
  if (mode == 3) return mul(c, float3x3(1.66049, - 0.12455, - 0.01815,
                            - 0.58764, 1.13290, - 0.10058,
                            - 0.07285, - 0.00835, 1.11873));
  if (mode == 4) return mul(c, float3x3(1.22494, - 0.04206, - 0.01964,
                            - 0.22494, 1.04206, - 0.07864,
                             0.0, 0.0, 1.09828));
  if (mode == 5) return mul(c, float3x3(1.39835536, 0.0, - 0.0,
                            - 0.39835569, 1.0, - 0.04292889,
                             0.0, - 0.0, 1.04292905));
  return c;
}
