// Backend-independent OpenPBR reflection evaluation.
module bsdf_eval;

import rt.core.surface;
import rt.core.bsdf_openpbr;
import rt.core.sampling;

public float3 swPtFresnelOpenPbr(float c, float3 f0, SwPtSurface s) {
  if (s.thinFilmWeight > 0.0 && s.thinFilmThickness > 0.0)
    return ptFresnelBase(c, f0, s.specularWeight, s.metallic);
  float r = (s.ior - 1.0) / (s.ior + 1.0);
  float fd = clamp(r * r * max(s.specularWeight, 0.0), 0.0, 0.99999), rt = sqrt(fd);
  float fdi = rt > 1.0e-6 ? swPtFresnelDielectric(c, 1.0, (1.0 + rt) / (1.0 - rt)) : 0.0;
  float mt = clamp(s.metallic, 0.0, 1.0);
  float3 fm = swPtFresnelF82(c, s.base, s.specularColor);
  return lerp(s.specularColor * fdi, fm, mt);
}



public float3 swPtEvaluateReflection(SwPtSurface s, float3 v, float3 l,
    float3 diffuseC, float3 f0, float3 sheenC, float3 coatF0,
    float diffuseP, float glossyP, float coatP, out float pdf) {
  float nl = max(dot(s.n, l), 0.0), nv = max(dot(s.n, v), 1.0e-6);
  if (nl <= 0.0) { pdf = 0.0; return float3(0.0); }
  float3 h = normalize(v + l), t, b;
  swPtBasis(s.n, s.anisotropyRotation, t, b);
  float nh = max(dot(s.n, h), 0.0), vh = max(dot(v, h), 0.0);
  float3 F = swPtFresnelOpenPbr(vh, f0, s);
  float glossy = swPtGgxD(nh, dot(h, t), dot(h, b), s.roughness,
                           s.anisotropy) *
                 swPtGgxG1(s.n, v, t, b, s.roughness, s.anisotropy) *
                 swPtGgxG1(s.n, l, t, b, s.roughness, s.anisotropy) /
                 max(4.0 * nv * nl, 1.0e-6);
  float3 ch = normalize(v + l), ct, cb;
  swPtBasis(s.coatN, s.coatRotation, ct, cb);
  float cnl = max(dot(s.coatN, l), 0.0), cnv = max(dot(s.coatN, v), 1.0e-6);
  float cnh = max(dot(s.coatN, ch), 0.0), cvh = max(dot(v, ch), 0.0);
  float3 coatAlb; float3 coatComp = ptCoatComp(cnv, s.coatRoughness, coatF0, coatAlb);
  float3 coat = cnl > 0.0 ? swPtFresnel(cvh, coatF0) * coatComp * s.coatWeight *
      swPtGgxD(cnh, dot(ch, ct), dot(ch, cb), s.coatRoughness,
               s.coatAnisotropy) *
      swPtGgxG1(s.coatN, v, ct, cb, s.coatRoughness, s.coatAnisotropy) *
      swPtGgxG1(s.coatN, l, ct, cb, s.coatRoughness, s.coatAnisotropy) /
      max(4.0 * cnv * cnl, 1.0e-6) : float3(0.0);
  float3 sheen = sheenC * (0.5 + 0.5 * s.sheenRoughness) *
               pow(1.0 - nl, 5.0) / 3.14159265359;
  pdf = diffuseP * nl / 3.14159265359 +
        glossyP * swPtGgxPdf(s.n, v, l, s.roughness, s.anisotropy,
                             s.anisotropyRotation) +
        coatP * swPtGgxPdf(s.coatN, v, l, s.coatRoughness,
                           s.coatAnisotropy, s.coatRotation);




  float3 Fv = swPtFresnelOpenPbr(nv, f0, s);
  float sheenAlb = (0.5 + 0.5 * s.sheenRoughness) / 21.0;
  float3 sheenAtt = float3(1.0) - min(sheenC * sheenAlb, float3(1.0));
  float3 base = (float3(1.0) - Fv) * sheenAtt * diffuseC / 3.14159265359 +
              sheen + F * glossy * ptGgxEnergyComp(nv, s.roughness, f0, s.metallic);
  float3 coatFv = coatAlb * s.coatWeight;
  return base * (float3(1.0) - coatFv) * s.coatDark + coat;
}
