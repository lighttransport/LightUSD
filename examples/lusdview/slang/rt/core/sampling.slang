// Shared sampling and anisotropic GGX helpers.
module sampling;

import rt.core.bsdf_openpbr;
import rt.core.rng;

public void swPtBasis(float3 n, float rotation, out float3 t, out float3 b) {
  float3 t0 = normalize(abs(n.z) < 0.999 ? cross(float3(0, 0, 1), n)
                                       : cross(float3(0, 1, 0), n));
  float3 b0 = cross(n, t0);
  float a = radians(rotation);
  t = t0 * cos(a) + b0 * sin(a);
  b = - t0 * sin(a) + b0 * cos(a);
}

public float3 swPtCosine(float3 n, inout uint seed) {
  float r = sqrt(swRandom(seed)), a = 6.28318530718 * swRandom(seed);
  float3 t, b; swPtBasis(n, 0.0, t, b);
  return normalize(t * (r * cos(a)) + b * (r * sin(a)) +
                   n * sqrt(max(0.0, 1.0 - r * r)));
}

public float swPtGgxD(float nh, float ht, float hb, float rough, float anisotropy) {
  return swGgxDAniso(nh, ht, hb, rough, anisotropy);
}

public float swPtGgxG1(float3 n, float3 w, float3 t, float3 b, float rough,
                float anisotropy) {
  return swGgxG1Aniso(max(dot(n, w), 1.0e-6), dot(w, t), dot(w, b),
                      rough, anisotropy);
}

public float3 swPtSampleGgx(float3 n, float3 v, float rough, float anisotropy,
                   float rotation, inout uint seed, out float pdf) {
  float a = max(rough * rough, 0.002);
  float ax = max(a * (1.0 + anisotropy), 0.001);
  float ay = max(a * (1.0 - anisotropy), 0.001);
  float u1 = swRandom(seed), u2 = swRandom(seed);
  float phi = atan(ay / ax * tan(6.28318530718 * u2));
  if (u2 > 0.25 && u2 <= 0.75) phi += 3.14159265359;
  else if (u2 > 0.75) phi += 6.28318530718;
  float cp = cos(phi), sp = sin(phi);
  float alpha2 = 1.0 / (cp * cp / (ax * ax) + sp * sp / (ay * ay));
  float cosTheta = sqrt(max( (1.0 - u1) /
      (1.0 + (alpha2 - 1.0) * u1), 0.0));
  float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
  float3 t, b; swPtBasis(n, rotation, t, b);
  float3 h = normalize(t * (sinTheta * cp) + b * (sinTheta * sp) +
                     n * cosTheta);
  if (dot(h, v) < 0.0) h = - h;
  float3 l = reflect(- v, h);
  float nh = max(dot(n, h), 0.0), vh = max(dot(v, h), 1.0e-6);
  pdf = swPtGgxD(nh, dot(h, t), dot(h, b), rough, anisotropy) * nh /
        max(4.0 * vh, 1.0e-6);
  return normalize(l);
}

public float swPtGgxPdf(float3 n, float3 v, float3 l, float rough, float anisotropy,
                 float rotation) {
  if (dot(n, l) <= 0.0) return 0.0;
  float3 h = normalize(v + l), t, b; swPtBasis(n, rotation, t, b);
  return swPtGgxD(max(dot(n, h), 0.0), dot(h, t), dot(h, b), rough,
                  anisotropy) * max(dot(n, h), 0.0) /
         max(4.0 * max(dot(v, h), 1.0e-6), 1.0e-6);
}

public float3 swPtUniformSphere(inout uint seed) {
  float z = 1.0 - 2.0 * swRandom(seed);
  float a = 6.28318530718 * swRandom(seed);
  float r = sqrt(max(0.0, 1.0 - z * z));
  return float3(r * cos(a), r * sin(a), z);
}

public float3 swPtHg(float3 forward, float g, inout uint seed) {
  g = clamp(g, - 0.95, 0.95);
  float u = swRandom(seed), ct;
  if (abs(g) < 1.0e-3) ct = 1.0 - 2.0 * u;
  else { float q = (1.0 - g * g) / (1.0 - g + 2.0 * g * u);
         ct = (1.0 + g * g - q * q) / (2.0 * g); }
  ct = clamp(ct, - 1.0, 1.0);
  float a = 6.28318530718 * swRandom(seed);
  float st = sqrt(max(0.0, 1.0 - ct * ct));
  float3 t, b; swPtBasis(normalize(forward), 0.0, t, b);
  return normalize(t * (st * cos(a)) + b * (st * sin(a)) +
                   normalize(forward) * ct);
}
