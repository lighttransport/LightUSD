// Independent CPU Monte Carlo reference for the synthetic SSS scenes.
// Analytic geometry (sphere r=1 or slab 3x3x0.3), pinhole camera at z=6
// (focal 50 / aperture 36), one sun (delta), black background.
//
//   sssref SCENE MODEL G RADIUS SPP OUT.exr
//     SCENE  sphere | slab
//     MODEL  diffuse | cosine (lusdview: cosine entry) |
//            refract (Cycles: GGX-VNDF refracted entry, alpha=rough^2, ior)
//   Walk: sigma_t = 1/radius, single-scatter albedo from the van de Hulst
//   inversion of color 0.8 (as Cycles and lusdview), HG phase g, analytic
//   free flights; exit = white Lambertian lit by the sun (convex shapes: no
//   self-shadowing past the n.L test), no further bounces (nothing else in
//   the scene to hit).
//   Env: SSSREF_SIM=9   switch to the isotropic similar medium after event 9
//                       (Cycles' SUBSURFACE_RANDOM_WALK_SIMILARITY_LEVEL)
//        SSSREF_MAX=256 kill the walk after 256 events (BSSRDF_MAX_BOUNCES)
//
// Matching USD scenes (OpenPBR subsurface_weight 1, color 0.8, specular_weight
// 0, DistantLight intensity 3) are described in doc/sss.md section 6. Render
// lusdview with --background black; in Blender 5.3 replace the imported sun
// with a fresh one (the USD importer's sun renders ~3000x too dark) and zero
// the world strength.
//
// Build: c++ -O2 -std=c++17 -I src/external tools/sss/sssref.cc -o sssref -lz -lpthread
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>
#define TINYEXR_USE_MINIZ 0
#include <zlib.h>
#define TINYEXR_IMPLEMENTATION
#include "tinyexr.h"

struct V { double x, y, z; };
static V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
static double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static V norm(V a) { return a * (1.0 / std::sqrt(dot(a, a))); }
static void basis(V n, V& t, V& b) {
  t = norm(std::fabs(n.z) < 0.999 ? cross({0, 0, 1}, n) : cross({0, 1, 0}, n));
  b = cross(n, t);
}

static bool g_sphere;
static double g_g, g_sigma, g_alpha;
static int g_simLevel = -1;  // SSSREF_SIM=N: Cycles' isotropic similar medium after bounce N
static int g_maxEvents = 1000000;  // SSSREF_MAX=N: kill the walk after N events (Cycles: 256)
static V g_L;           // unit direction toward the sun
static const double kE = 3.0, kRough = 0.3, kIor = 1.5;

// Ray from outside: nearest hit. Returns t, normal (outward).
static bool hitOutside(V o, V d, double& t, V& n) {
  if (g_sphere) {
    double b = dot(o, d), c = dot(o, o) - 1.0, h = b * b - c;
    if (h < 0) return false;
    t = -b - std::sqrt(h);
    if (t <= 1e-9) return false;
    n = norm(o + d * t);
    return true;
  }
  const double hx[3] = {1.5, 1.5, 0.15};
  const double oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z};
  double tn = -1e30, tf = 1e30; int axis = -1; double sgn = 0;
  for (int i = 0; i < 3; ++i) {
    if (std::fabs(dd[i]) < 1e-15) { if (std::fabs(oo[i]) > hx[i]) return false; continue; }
    double t1 = (-hx[i] - oo[i]) / dd[i], t2 = (hx[i] - oo[i]) / dd[i];
    double s = -1; if (t1 > t2) { std::swap(t1, t2); s = 1; }
    if (t1 > tn) { tn = t1; axis = i; sgn = s; }
    if (t2 < tf) tf = t2;
  }
  if (tn > tf || tn <= 1e-9) return false;
  t = tn;
  double nn[3] = {0, 0, 0}; nn[axis] = sgn; n = {nn[0], nn[1], nn[2]};
  return true;
}
// Ray from inside: distance to the boundary and the outward normal there.
static double exitInside(V o, V d, V& n) {
  if (g_sphere) {
    double b = dot(o, d), c = dot(o, o) - 1.0;
    double t = -b + std::sqrt(std::max(b * b - c, 0.0));
    n = norm(o + d * t);
    return t;
  }
  const double hx[3] = {1.5, 1.5, 0.15};
  const double oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z};
  double tf = 1e30; int axis = 0; double sgn = 1;
  for (int i = 0; i < 3; ++i) {
    if (std::fabs(dd[i]) < 1e-15) continue;
    double t = ((dd[i] > 0 ? hx[i] : -hx[i]) - oo[i]) / dd[i];
    if (t < tf) { tf = t; axis = i; sgn = dd[i] > 0 ? 1 : -1; }
  }
  double nn[3] = {0, 0, 0}; nn[axis] = sgn; n = {nn[0], nn[1], nn[2]};
  return std::max(tf, 0.0);
}

static double obsToAlbedo(double c, double g) {
  double s = 4.09712 + 4.20863 * c - std::sqrt(9.59217 + 41.6808 * c + 17.7126 * c * c);
  double s2 = s * s;
  return std::min((1 - s2) / (1 - g * s2), 0.999999);
}

template <class R> static V sampleHG(V fwd, double g, R& u) {
  double ct;
  double a = u(), b = u();
  if (std::fabs(g) < 1e-3) ct = 1 - 2 * a;
  else { double q = (1 - g * g) / (1 - g + 2 * g * a); ct = (1 + g * g - q * q) / (2 * g); }
  ct = std::max(-1.0, std::min(1.0, ct));
  double st = std::sqrt(std::max(0.0, 1 - ct * ct)), ph = 2 * M_PI * b;
  V t, bb; basis(fwd, t, bb);
  return norm(t * (st * std::cos(ph)) + bb * (st * std::sin(ph)) + fwd * ct);
}
template <class R> static V sampleCos(V n, R& u) {
  double r = std::sqrt(u()), ph = 2 * M_PI * u();
  V t, b; basis(n, t, b);
  return norm(t * (r * std::cos(ph)) + b * (r * std::sin(ph)) + n * std::sqrt(std::max(0.0, 1 - r * r)));
}
// Heitz 2018 GGX VNDF sample in the local frame (z = normal).
template <class R> static V sampleVndf(V wi, double a, R& u) {
  V vh = norm({a * wi.x, a * wi.y, wi.z});
  double len2 = vh.x * vh.x + vh.y * vh.y;
  V T1 = len2 > 0 ? V{-vh.y, vh.x, 0} * (1 / std::sqrt(len2)) : V{1, 0, 0};
  V T2 = cross(vh, T1);
  double r = std::sqrt(u()), phi = 2 * M_PI * u();
  double t1 = r * std::cos(phi), t2 = r * std::sin(phi);
  double s = 0.5 * (1 + vh.z);
  t2 = (1 - s) * std::sqrt(std::max(0.0, 1 - t1 * t1)) + s * t2;
  V nh = T1 * t1 + T2 * t2 + vh * std::sqrt(std::max(0.0, 1 - t1 * t1 - t2 * t2));
  return norm({a * nh.x, a * nh.y, std::max(1e-6, nh.z)});
}
// Cycles subsurface_entry_bounce: refract wi through a VNDF microfacet.
template <class R> static V refractEntry(V n, V wi, R& u) {
  V X, Y; basis(n, X, Y);
  double a = kRough * kRough, neta = 1 / kIor;
  V li = {dot(X, wi), dot(Y, wi), dot(n, wi)};
  V lh = sampleVndf(li, a, u);
  V H = X * lh.x + Y * lh.y + n * lh.z;
  double c = dot(H, wi), arg = 1 - neta * neta * (1 - c * c);
  double dnp = std::max(std::sqrt(std::max(arg, 0.0)), 1e-7);
  return norm(wi * (-neta) + H * (neta * c - dnp));
}

int main(int argc, char** argv) {
  if (argc < 7) { std::fprintf(stderr, "usage\n"); return 1; }
  g_sphere = std::string(argv[1]) == "sphere";
  std::string model = argv[2];
  g_g = std::atof(argv[3]);
  double radius = std::atof(argv[4]);
  int spp = std::atoi(argv[5]);
  g_sigma = 1.0 / radius;
  if (const char* e = std::getenv("SSSREF_SIM")) g_simLevel = std::atoi(e);
  if (const char* e = std::getenv("SSSREF_MAX")) g_maxEvents = std::atoi(e);
  g_alpha = obsToAlbedo(0.8, g_g);
  // USD DistantLight rotateXYZ: emits along -Z rotated by X then Y.
  auto rot = [](double rx, double ry) {
    rx *= M_PI / 180; ry *= M_PI / 180;
    V d = {0, 0, -1};
    d = {d.x, d.y * std::cos(rx) - d.z * std::sin(rx), d.y * std::sin(rx) + d.z * std::cos(rx)};
    d = {d.x * std::cos(ry) + d.z * std::sin(ry), d.y, -d.x * std::sin(ry) + d.z * std::cos(ry)};
    return d;
  };
  V travel = g_sphere ? rot(-30, -35) : rot(0, 180);
  g_L = norm(travel * -1.0);
  const int W = 256, H = 256;
  std::vector<float> img(W * H * 3, 0.f);
  int nth = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> th;
  for (int k = 0; k < nth; ++k) th.emplace_back([&, k] {
    std::mt19937_64 rng(1234567 + k * 7919);
    std::uniform_real_distribution<double> U(0, 1);
    auto u = [&] { return U(rng); };
    for (int j = k; j < H; j += nth) for (int i = 0; i < W; ++i) {
      double sum = 0;
      for (int s = 0; s < spp; ++s) {
        double px = ((i + u()) / W * 2 - 1) * 0.36, py = (1 - (j + u()) / H * 2) * 0.36;
        V o = {0, 0, 6}, d = norm({px, py, -1});
        double t; V n;
        if (!hitOutside(o, d, t, n)) continue;
        V x = o + d * t, wi = d * -1.0;
        if (model == "diffuse") { sum += 0.8 * kE * std::max(0.0, dot(n, g_L)) / M_PI; continue; }
        V w = model == "refract" ? refractEntry(n, wi, u) : sampleCos(n * -1.0, u);
        if (dot(w, n) >= 0) w = sampleCos(n * -1.0, u);
        double thr = 1;
        V p = x + n * -1e-9;
        for (int ev = 0; ev < g_maxEvents; ++ev) {
          V no; double tb = exitInside(p, w, no);
          const bool sim = g_simLevel >= 0 && ev > g_simLevel;
          const double sg = sim ? g_sigma * (1 - g_alpha * g_g) : g_sigma;
          double fl = -std::log(std::max(1e-300, 1 - u())) / sg;
          if (fl >= tb) {  // leave: white Lambertian lit by the sun
            sum += thr * kE * std::max(0.0, dot(no, g_L)) / M_PI;
            break;
          }
          p = p + w * fl;
          thr *= sim ? g_alpha * (1 - g_g) / (1 - g_alpha * g_g) : g_alpha;
          if (thr < 0.05) { if (u() < 0.5) break; thr *= 2; }
          w = sampleHG(w, g_simLevel >= 0 && ev + 1 > g_simLevel ? 0.0 : g_g, u);
        }
      }
      float v = float(sum / spp);
      img[(j * W + i) * 3 + 0] = img[(j * W + i) * 3 + 1] = img[(j * W + i) * 3 + 2] = v;
    }
  });
  for (auto& t : th) t.join();
  const char* err = nullptr;
  if (SaveEXR(img.data(), W, H, 3, 0, argv[6], &err) != 0) { std::fprintf(stderr, "exr: %s\n", err ? err : "?"); return 1; }
  return 0;
}
