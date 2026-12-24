// Path-tracing surface parameters.
module surface;

public struct SwPtSurface {
  public float3 coatDark;
  public float3 p; public float3 n; public float3 ng; public float3 coatN; public float3 tangent; public float3 bitangent;
  public float3 base; public float3 emission; public float3 transmissionColor;
  public float3 transmissionScatter; public float3 subsurfaceColor; public float3 subsurfaceRadius;
  public float3 specularColor; public float3 coatColor; public float3 sheenColor;
  public float metallic; public float roughness; public float anisotropy; public float anisotropyRotation;
  public float transmission; public float transmissionDepth; public float ior; public bool thinWalled;
  public float dispersion; public float dispersionAbbe;
  public float subsurface; public float specularWeight;
  public float coatWeight; public float coatRoughness; public float coatIor; public float coatAnisotropy;
  public float coatRotation; public float sheenWeight; public float sheenRoughness;
  public float subsurfaceAnisotropy; public float subsurfaceScatterAnisotropy;
  public float thinFilmWeight;
  public float thinFilmThickness; public float thinFilmIor;
  public float volumeDensity; public float3 volumeAlbedo; public float3 volumeEmission;
};
