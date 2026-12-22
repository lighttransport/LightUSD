// SPDX-License-Identifier: Apache-2.0
// Copyright 2026-Present Light Transport Entertainment Inc.
//
// tsd::Refine, RefineStream and SnapToLimit against exact whole-mesh
// refinements computed over the rationals in Lean (lightrt formal/TsdVec.lean),
// independently of tsd and OpenSubdiv. Points are compared per face corner, so
// only the documented child face order matters, not vertex numbering.
//
// usage: test_subdiv_lean_vectors tsd_lean_vectors.txt
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "tsd/tinysubdiv.hh"

using namespace lightusd::tsd;

namespace {

double Num(const std::string &s) {
  const size_t k = s.find('/');
  const double a = std::strtod(s.c_str(), nullptr);
  return k == std::string::npos ? a : a / std::strtod(s.c_str() + k + 1, nullptr);
}

struct Case {
  std::string name;
  int opt[5] = {0, 0, 0, 0, 0};
  std::map<std::string, std::vector<double>> v;
  template <typename T>
  std::vector<T> As(const char *k) const {
    std::vector<T> r;
    const auto it = v.find(k);
    if (it != v.end())
      for (double x : it->second) r.push_back(static_cast<T>(x));
    return r;
  }
};

struct Streamed {
  std::vector<float> corner_points, corner_vary, corner_fvar;
};

double g_worst = 0.0;

// Largest |got - want| over face corners; `ids` index the reference points.
bool Compare(const std::vector<uint32_t> &ids, const std::vector<double> &want, size_t dim,
             const std::vector<uint32_t> &got_ids, const std::vector<float> &got,
             double tol, std::string *why) {
  if (ids.size() != got_ids.size()) {
    *why = "corner count " + std::to_string(got_ids.size()) + ", expected " +
           std::to_string(ids.size());
    return false;
  }
  for (size_t c = 0; c < ids.size(); ++c)
    for (size_t a = 0; a < dim; ++a) {
      const double w = want[ids[c] * dim + a], g = double(got[got_ids[c] * dim + a]);
      const double e = std::fabs(w - g);
      if (!(e <= tol)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "corner %zu component %zu: got %.7g, exact %.7g", c, a, g, w);
        *why = buf;
        return false;
      }
      if (e > g_worst) g_worst = e;
    }
  return true;
}

// The point numbering must be the reference's up to renaming.
bool SameTopology(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b) {
  std::map<uint32_t, uint32_t> ab, ba;
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (ab.emplace(a[i], b[i]).first->second != b[i] ||
        ba.emplace(b[i], a[i]).first->second != a[i])
      return false;
  return true;
}

// Expands each batch per face corner.
bool Sink(void *user, const StreamBatch *b) {
  Streamed &s = *static_cast<Streamed *>(user);
  for (uint32_t i = 0; i < b->num_indices; ++i) {
    const size_t v = b->indices[i];
    for (size_t a = 0; a < 3; ++a) s.corner_points.push_back(b->positions[v * 3 + a]);
    s.corner_vary.push_back(b->vertex_primvars[0].values[v]);
  }
  s.corner_fvar.insert(s.corner_fvar.end(), b->fvar[0].values,
                       b->fvar[0].values + b->num_indices);
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  std::ifstream f(argc > 1 ? argv[1] : "");
  if (!f) {
    std::fprintf(stderr, "usage: %s tsd_lean_vectors.txt\n", argv[0]);
    return 2;
  }
  std::vector<Case> cases;
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream is(line);
    std::string tag, tok;
    if (!(is >> tag) || tag[0] == '#') continue;
    if (tag == "case") {
      cases.emplace_back();
      is >> cases.back().name;
      for (int &o : cases.back().opt) is >> o;
      continue;
    }
    size_t n = 0;
    is >> n;
    std::vector<double> &v = cases.back().v[tag];
    while (is >> tok) v.push_back(Num(tok));
    if (tag.compare(0, 7, "refined") == 0 || tag == "limit")
      for (double &x : v) x *= 1e-9;
    if (v.size() != n) {
      std::fprintf(stderr, "malformed vector file: %s\n", tag.c_str());
      return 2;
    }
  }
  int failed = 0, limits = 0;
  for (size_t i = 0; i < cases.size(); ++i) {
    const Case &c = cases[i];
    const auto points = c.As<float>("points"), varying = c.As<float>("varying");
    const auto counts = c.As<uint32_t>("counts"), indices = c.As<uint32_t>("indices");
    const auto ci = c.As<int32_t>("ci"), cl = c.As<int32_t>("cl");
    const auto cs = c.As<float>("cs"), cov = c.As<float>("cov");
    const auto co = c.As<int32_t>("co"), holes = c.As<int32_t>("holes");
    MeshView m;
    m.points = points.data(); m.num_points = uint32_t(points.size() / 3);
    m.face_vertex_counts = counts.data(); m.num_faces = uint32_t(counts.size());
    m.face_vertex_indices = indices.data(); m.num_face_vertex_indices = uint32_t(indices.size());
    m.crease_indices = ci.data(); m.num_crease_indices = uint32_t(ci.size());
    m.crease_lengths = cl.data(); m.num_crease_lengths = uint32_t(cl.size());
    m.crease_sharpnesses = cs.data(); m.num_crease_sharpnesses = uint32_t(cs.size());
    m.corner_indices = co.data(); m.num_corners = uint32_t(co.size());
    m.corner_sharpnesses = cov.data();
    m.hole_indices = holes.data(); m.num_holes = uint32_t(holes.size());
    Options o;
    o.scheme = c.opt[0] == 1 ? Scheme::Loop : c.opt[0] == 2 ? Scheme::Bilinear : Scheme::CatmullClark;
    o.boundary = c.opt[1] == 1 ? BoundaryInterpolation::EdgeOnly
               : c.opt[1] == 2 ? BoundaryInterpolation::None : BoundaryInterpolation::EdgeAndCorner;
    o.creasing = c.opt[2] ? CreasingMethod::Chaikin : CreasingMethod::Uniform;
    o.triangle_subdivision = c.opt[3] ? TriangleSubdivision::Smooth : TriangleSubdivision::CatmullClark;
    o.level = c.opt[4];
    VertexPrimvarView pv;
    pv.values = varying.data(); pv.stride = 1; pv.varying = true;

    const auto fvals = c.As<float>("fvarvalues");
    const auto fidx = c.As<uint32_t>("fvarindices");
    const int mode = int(c.v.at("fvarmode")[0]);
    const FVarLinearInterpolation modes[] = {
        FVarLinearInterpolation::CornersPlus1, FVarLinearInterpolation::None,
        FVarLinearInterpolation::CornersOnly, FVarLinearInterpolation::CornersPlus2,
        FVarLinearInterpolation::Boundaries, FVarLinearInterpolation::All};
    FVarChannelView fv;
    fv.values = fvals.data(); fv.num_values = uint32_t(fvals.size());
    fv.indices = fidx.data(); fv.stride = 1; fv.interpolation = modes[mode];

    const auto ids = c.As<uint32_t>("corners");
    const double tol = 2e-6;
    std::string why, err;
    RefinedMesh r;
    bool ok = Refine(m, &fv, 1, &pv, 1, o, &r, &err) == Result::Success;
    if (!ok) why = "Refine: " + err;
    if (ok && !SameTopology(ids, r.face_vertex_indices)) {
      ok = false; why = "refined topology differs";
    }
    ok = ok && Compare(ids, c.v.at("refined"), 3, r.face_vertex_indices, r.points, tol, &why);
    if (ok && !Compare(ids, c.v.at("refinedvarying"), 1, r.face_vertex_indices,
                       r.vertex_primvars[0], tol, &why)) {
      ok = false; why = "varying: " + why;
    }
    std::vector<uint32_t> seq(ids.size());
    for (size_t k = 0; k < seq.size(); ++k) seq[k] = uint32_t(k);
    if (ok && !Compare(seq, c.v.at("refinedfvar"), 1, seq, r.fvar[0], tol, &why)) {
      ok = false; why = "faceVarying mode " + std::to_string(mode) + ": " + why;
    }
    for (uint32_t block : {0u, 2u}) {
      if (!ok) break;
      Streamed s;
      StreamOptions so;
      so.block_faces = block;
      so.emit_triangles = false;
      if (RefineStream(m, &fv, 1, &pv, 1, o, so, Sink, &s, &err) != Result::Success) {
        ok = false; why = "RefineStream: " + err;
        break;
      }
      if (s.corner_vary.size() != ids.size()) {
        ok = false; why = "RefineStream: corner count";
        break;
      }
      ok = Compare(ids, c.v.at("refined"), 3, seq, s.corner_points, tol, &why) &&
           Compare(ids, c.v.at("refinedvarying"), 1, seq, s.corner_vary, tol, &why) &&
           Compare(seq, c.v.at("refinedfvar"), 1, seq, s.corner_fvar, tol, &why);
      if (!ok) why = "RefineStream (block " + std::to_string(block) + "): " + why;
    }
    if (ok && !c.v.at("limit").empty()) {
      ++limits;
      if (SnapToLimit(m, o, &r, &err) != Result::Success) {
        ok = false; why = "SnapToLimit: " + err;
      } else if (!Compare(ids, c.v.at("limit"), 3, r.face_vertex_indices, r.points, tol, &why)) {
        ok = false; why = "limit: " + why;
      }
    }
    if (!ok) {
      ++failed;
      if (failed <= 20)
        std::fprintf(stderr, "case %zu %s scheme %d boundary %d chaikin %d trismooth %d level %d: %s\n",
                     i, c.name.c_str(), c.opt[0], c.opt[1], c.opt[2], c.opt[3], c.opt[4], why.c_str());
    }
  }
  std::printf("tsd lean vectors: %zu cases (%d with limit positions), max error %.2e, failures %d\n",
              cases.size(), limits, g_worst, failed);
  return cases.empty() || failed ? 1 : 0;
}
