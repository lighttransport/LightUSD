// Shared OpenPBR energy and coat compensation.
module bsdf_openpbr;

public float3 ptGgxEnergyComp(float nv, float rough, float3 f0, float metal) {
  float x = clamp(nv, 0.0, 1.0), y = max(rough * rough, 0.002), x2 = x * x, y2 = y * y;
  float4 r = float4(0.1003, 0.9345, 1.0, 1.0) + float4(- 0.6303, - 2.323, - 1.765, 0.2281) * x +
           float4(9.748, 2.229, 8.263, 15.94) * y + float4(- 2.038, - 3.748, 11.53, - 55.83) * x * y +
           float4(29.34, 1.424, 28.96, 13.08) * x2 + float4(- 8.245, - 0.7684, - 7.507, 41.26) * y2 +
           float4(- 26.44, 1.436, - 36.11, 54.9) * x2 * y + float4(19.99, 0.2913, 15.86, 300.2) * x * y2 +
           float4(- 5.448, 0.6286, 33.37, - 285.1) * x2 * y2;
  float2 ab = clamp(r.xy / r.zw, 0.0, 1.0);
  float ess = ab.x + ab.y;
  if (! (ess > 1.0e-4)) return float3(1.0);
  float3 favg = f0 + (float3(1.0) - f0) / 21.0;
  return float3(1.0) + clamp(metal, 0.0, 1.0) * favg * ( (1.0 - ess) / ess);
}




public float3 ptCoatDarkening(float3 base, float3 ssColor, float ss, float metal, float specW,
                     float coatIor, float t) {
  float n = max(coatIor, 1.0), c = (n - 1.0) / (n + 1.0);
  float k = clamp(1.0 - (1.0 - c * c) / (n * n), 0.0, 0.9999);
  float3 e = lerp(lerp(base, ssColor, ss), base * max(specW, 0.0), metal);
  float3 f = float3(1.0 - k) / max(float3(1.0e-4), float3(1.0) - e * k);
  return lerp(float3(1.0), f, clamp(t, 0.0, 1.0));
}

public float swGgxDAniso(float nh, float hT, float hB, float roughness,
                  float anisotropy) {
  float a = max(roughness * roughness, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float q = (hT * hT) / (ax * ax) + (hB * hB) / (ay * ay) + nh * nh;
  return 1.0 / max(3.14159265 * ax * ay * q * q, 1e-6);
}
public float swGgxG1Aniso(float nv, float vT, float vB, float roughness,
                   float anisotropy) {
  float a = max(roughness * roughness, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float vn2 = max(nv * nv, 1e-6);
  float lambda = 0.5 * (- 1.0 + sqrt(1.0 +
      (vT * vT * ax * ax + vB * vB * ay * ay) / vn2));
  return 1.0 / max(1.0 + lambda, 1e-6);
}

public float3 swPtFresnel(float vh, float3 f0) {
  return f0 + (float3(1.0) - f0) * pow(1.0 - clamp(vh, 0.0, 1.0), 5.0);
}

public float swPtFresnelDielectric(float cosThetaI, float etaI, float etaT) {
  float ci = clamp(abs(cosThetaI), 0.0, 1.0);
  float eta = etaI / max(etaT, 1.0e-6);
  float sinThetaT2 = eta * eta * max(0.0, 1.0 - ci * ci);
  if (sinThetaT2 >= 1.0) return 1.0;
  float ct = sqrt(max(0.0, 1.0 - sinThetaT2));
  float rs = (etaI * ci - etaT * ct) /
             max(etaI * ci + etaT * ct, 1.0e-6);
  float rp = (etaT * ci - etaI * ct) /
             max(etaT * ci + etaI * ct, 1.0e-6);
  return 0.5 * (rs * rs + rp * rp);
}

public float3 ptFresnelBase(float c, float3 f0, float specW, float metal) {
  float f90 = 1.0 + (clamp(specW, 0.0, 1.0) - 1.0) * (1.0 - clamp(metal, 0.0, 1.0));
  float q = pow(1.0 - clamp(c, 0.0, 1.0), 5.0);
  return f0 + (float3(f90) - f0) * q;
}






public float3 swPtFresnelF82(float c, float3 f0, float3 tint) {
  float x = clamp(c, 0.0, 1.0), om = 1.0 - x, p = pow(om, 5.0), dip = x * p * om;
  return f0 + (float3(1.0) - f0) * p -
         (f0 + (float3(1.0) - f0) * 0.4626644) * (float3(1.0) - tint) * 17.6513846 * dip;
}

public float3 swApplyThinFilm(float3 f0, float cosTheta, float weight,
                     float thickness, float ior) {
  float w = clamp(weight, 0.0, 1.0);
  if (w <= 0.0 || thickness <= 0.0) return f0;
  float phase = 6.28318530718 * max(ior, 1.0) * thickness *
                (1.0 - clamp(cosTheta, 0.0, 1.0));
  float3 film = 0.5 + 0.5 * cos(phase * float3(1.0, 1.17, 1.35) +
                              float3(0.0, 2.1, 4.2));
  return lerp(f0, clamp(f0 + (float3(1.0) - f0) * film * 0.65,
                       float3(0.0), float3(1.0)), w);
}

public float3 ptCoatComp(float nv, float rough, float3 f0, out float3 albedo) {
  float x = clamp(nv, 0.0, 1.0), y = max(rough * rough, 0.002), x2 = x * x, y2 = y * y;
  float r0 = .1003 - .6303 * x + 9.748 * y - 2.038 * x * y + 29.34 * x2 - 8.245 * y2 - 26.44 * x2 * y + 19.99 * x * y2 - 5.448 * x2 * y2;
  float r1 = .9345 - 2.323 * x + 2.229 * y - 3.748 * x * y + 1.424 * x2 - .7684 * y2 + 1.436 * x2 * y + .2913 * x * y2 + .6286 * x2 * y2;
  float r2 = 1. - 1.765 * x + 8.263 * y + 11.53 * x * y + 28.96 * x2 - 7.507 * y2 - 36.11 * x2 * y + 15.86 * x * y2 + 33.37 * x2 * y2;
  float r3 = 1. + .2281 * x + 15.94 * y - 55.83 * x * y + 13.08 * x2 + 41.26 * y2 + 54.9 * x2 * y + 300.2 * x * y2 - 285.1 * x2 * y2;
  float a = clamp(r0 / r2, 0.0, 1.0), b = clamp(r1 / r3, 0.0, 1.0), ess = a + b;
  if (! (ess > 1.0e-4)) { albedo = f0 + (float3(1.0) - f0) * pow(1.0 - x, 5.0); return float3(1.0); }
  float3 comp = float3(1.0) + (f0 + (float3(1.0) - f0) / 21.0) * ( (1.0 - ess) / ess);
  albedo = (a * f0 + float3(b)) * comp;
  return comp;
}
