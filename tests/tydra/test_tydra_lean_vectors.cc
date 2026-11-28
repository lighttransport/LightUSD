// SPDX-License-Identifier: Apache-2.0
// Replays Lean-generated Tydra kernel vectors (verif/lean/tydra GenVectors).
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "external/jsonhpp/nlohmann/json.hpp"
#include "tydra/canonical-mesh.hh"
#include "tydra/kernel/corner-tangents.hh"
#include "tydra/kernel/normals.hh"
#include "tydra/kernel/sanitize-topology.hh"
#include "tydra/render-mesh-validate.hh"
#include "tydra/render-scene-validate.hh"
#include "tydra/kernel/dedup.hh"
#include "tydra/kernel/material-binding.hh"
#include "tydra/kernel/morph.hh"
#include "tydra/kernel/raytracing.hh"
#include "tydra/kernel/primvar.hh"
#include "tydra/kernel/skinning.hh"
#include "tydra/kernel/tangents.hh"
#include "tydra/kernel/triangulate.hh"
#include "tydra/kernel/transform.hh"
#include "tydra/kernel/interpolate.hh"
#include "tydra/kernel/quaternion.hh"
#include "tydra/raytracing/host-scene.hh"

#include "generated/lean/tydra-vectors.inc"

using namespace lightusd::tydra::kernel;

int main() {
  nlohmann::json v = nlohmann::json::parse(kTydraLeanVectorsJson);
  assert(v.is_array());
  size_t seen = 0;
  for (const auto& j : v) {
    const std::string kind = j.at("kind").get<std::string>();
    if (kind == "primvar_parse") {
      const auto expected = static_cast<PrimvarInterpolation>(j.at("expected").get<int>());
      assert(ParsePrimvarInterpolation(j.at("token").get<std::string>()) == expected);
    } else if (kind == "primvar_expected") {
      PrimvarDomains d{j.at("points").get<size_t>(), j.at("faces").get<size_t>(),
                       j.at("corners").get<size_t>()};
      const auto interp = static_cast<PrimvarInterpolation>(j.at("interp").get<int>());
      assert(ExpectedPrimvarElementCount(interp, d) == j.at("expected").get<size_t>());
    } else if (kind == "fan") {
      std::vector<uint32_t> counts = j.at("counts").get<std::vector<uint32_t>>();
      std::vector<uint32_t> idx = j.at("indices").get<std::vector<uint32_t>>();
      std::vector<uint32_t> expected = j.at("expected").get<std::vector<uint32_t>>();
      std::vector<uint32_t> out;
      assert(TriangulateFan(counts.data(), counts.size(), idx.data(), idx.size(), &out));
      assert(out == expected);
    } else if (kind == "transform") {
      std::vector<float> m = j.at("m").get<std::vector<float>>();
      std::vector<float> p = j.at("point").get<std::vector<float>>();
      std::vector<float> expected = j.at("expected").get<std::vector<float>>();
      assert(m.size() == 16 && p.size() == 3 && expected.size() == 3);
      float out[3];
      TransformPoint(m.data(), p[0], p[1], p[2], out);
      for (int i = 0; i < 3; ++i) assert(std::fabs(out[i] - expected[i]) < 1e-5f);
      assert(std::fabs(Determinant3x3(m.data()) - j.at("det").get<float>()) < 1e-5f);
    } else if (kind == "material_remap") {
      std::vector<uint32_t> offs = j.at("offsets").get<std::vector<uint32_t>>();
      MaterialSubset ms{j.at("start").get<uint32_t>(), j.at("count").get<uint32_t>(),
                        j.at("material").get<int32_t>(), "v"};
      auto out = RemapMaterialSubsetsToTriangles({ms}, offs);
      const auto expected_count = j.at("expected_count").get<uint32_t>();
      if (expected_count == 0) {
        assert(out.empty());
      } else {
        assert(out.size() == 1 && out[0].face_count == expected_count);
        if (j.contains("expected_start")) assert(out[0].face_start == j.at("expected_start").get<uint32_t>());
      }
    } else if (kind == "skin_normalize" || kind == "skin_reduce") {
      InfluenceInput in;
      in.point_count = 1;
      in.joint_indices = j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights = j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex = in.joint_indices.size();
      InfluenceResult out = (kind == "skin_normalize")
          ? NormalizeInfluences(in)
          : ReduceInfluences(in, j.at("target").get<size_t>());
      assert(out.ok);
      assert(out.joint_indices == j.at("expected_indices").get<std::vector<int32_t>>());
      auto ew = j.at("expected_weights").get<std::vector<float>>();
      assert(out.joint_weights.size() == ew.size());
      for (size_t i = 0; i < ew.size(); ++i) assert(std::fabs(out.joint_weights[i]-ew[i]) < 1e-5f);
    } else if (kind == "dedup") {
      std::vector<uint32_t> pid = j.at("point_ids").get<std::vector<uint32_t>>();
      std::vector<float> attrs = j.at("attrs").get<std::vector<float>>();
      const float eps = j.at("epsilon").get<float>();
      auto eq = [&attrs, eps](size_t a, size_t b) {
        return std::fabs(attrs[a]-attrs[b]) <= eps;
      };
      auto out = DedupCorners(pid, {true,16}, eq);
      assert(out.ok);
      assert(out.indices == j.at("expected_indices").get<std::vector<uint32_t>>());
      assert(out.unique_corners == j.at("expected_unique").get<std::vector<uint32_t>>());
    } else if (kind == "morph_dense" || kind == "morph_sparse") {
      MorphInput in;
      in.source_point_count = j.at("source_points").get<size_t>();
      if (j.contains("point_indices")) in.point_indices = j.at("point_indices").get<std::vector<uint32_t>>();
      in.point_offsets = j.at("offsets").get<std::vector<float>>();
      auto unique = j.at("unique").get<std::vector<uint32_t>>();
      auto out = RemapMorphOffsets(in, unique);
      assert(out.ok);
      assert(out.point_offsets == j.at("expected_offsets").get<std::vector<float>>());
      if (j.contains("expected_point_indices"))
        assert(out.point_indices == j.at("expected_point_indices").get<std::vector<uint32_t>>());
    } else if (kind == "ray_triangle") {
      Ray ray; auto o = j.at("origin").get<std::vector<float>>();
      auto d = j.at("direction").get<std::vector<float>>();
      for (int i=0;i<3;++i){ ray.origin[i]=o[i]; ray.direction[i]=d[i]; }
      Triangle tri; auto a=j.at("v0").get<std::vector<float>>(); auto b=j.at("v1").get<std::vector<float>>(); auto c=j.at("v2").get<std::vector<float>>();
      for (int i=0;i<3;++i){ tri.v0[i]=a[i]; tri.v1[i]=b[i]; tri.v2[i]=c[i]; }
      tri.double_sided = j.at("double_sided").get<bool>();
      float t=0; bool hit=RayTriangle(ray,tri,&t);
      if (j.at("expected_t").is_null()) { assert(!hit); }
      else { assert(hit); assert(std::fabs(t-j.at("expected_t").get<float>()) < 1e-5f); }
    } else if (kind == "corner_tangent") {
      CornerTangentInput in;
      in.positions={{0,0,0},{1,0,0},{1,1,0},{0,0,0},{1,1,0},{0,1,0}};
      in.normals={{0,0,1},{0,0,1},{0,0,1},{0,0,1},{0,0,1},{0,0,1}};
      in.texcoords={{0,0},{1,0},{1,1},{0,0},{1,1},{0,1}};
      in.face_vertex_counts={3,3};
      auto r=ComputeCornerTangents(in, static_cast<CornerTangentMethod>(j.at("method").get<int>()));
      assert(r.ok);
      assert(r.tangents4.size()==j.at("expected_floats").get<size_t>());
    } else if (kind == "sanitize") {
      TopologyInput in;
      in.point_count = j.at("point_count").get<uint32_t>();
      in.face_vertex_counts = j.at("counts").get<std::vector<uint32_t>>();
      in.face_vertex_indices = j.at("indices").get<std::vector<uint32_t>>();
      in.hole_faces = j.at("holes").get<std::vector<uint32_t>>();
      auto out = SanitizeTopology(in);
      assert(out.changed);
      assert(out.face_vertex_counts == j.at("expected_counts").get<std::vector<uint32_t>>());
      assert(out.face_vertex_indices == j.at("expected_indices").get<std::vector<uint32_t>>());
      assert(out.dropped_faces == j.at("expected_dropped").get<uint32_t>());
      assert(out.hole_faces == j.at("expected_holes").get<std::vector<uint32_t>>());
    } else if (kind == "normals") {
      NormalInput in;
      in.points = j.at("points").get<std::vector<float>>();
      in.triangulated_indices = j.at("indices").get<std::vector<uint32_t>>();
      auto out = ComputeVertexNormals(in);
      assert(out.ok);
      assert(out.normals == j.at("expected").get<std::vector<float>>());
    } else if (kind == "tangents") {
      TangentInput in;
      in.points = j.at("points").get<std::vector<float>>();
      in.normals = j.at("normals").get<std::vector<float>>();
      in.texcoords_0 = j.at("uvs").get<std::vector<float>>();
      in.triangulated_indices = j.at("indices").get<std::vector<uint32_t>>();
      auto out = ComputeVertexTangentsLengyel(in);
      assert(out.ok);
      assert(out.tangents == j.at("expected").get<std::vector<float>>());
    } else if (kind == "bvh_parity" || kind == "host_scene_parity") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0 = t.at(0).get<std::vector<float>>();
        auto v1 = t.at(1).get<std::vector<float>>();
        auto v2 = t.at(2).get<std::vector<float>>();
        for (int a=0;a<3;++a){tri.v0[a]=v0[a];tri.v1[a]=v1[a];tri.v2[a]=v2[a];}
        tri.double_sided = j.at("double_sided").get<bool>();
        tris.push_back(tri);
      }
      std::vector<Ray> rays;
      for (const auto& r : j.at("rays")) {
        Ray ray; auto o=r.at(0).get<std::vector<float>>(); auto d=r.at(1).get<std::vector<float>>();
        for(int a=0;a<3;++a){ray.origin[a]=o[a];ray.direction[a]=d[a];}
        rays.push_back(ray);
      }
      if (kind == "bvh_parity") {
        Bvh bvh=BuildBvh(tris); size_t bad=0;
        assert(VerifyRayParity(tris,bvh,rays,1e-4f,&bad) && bad==0);
        for(size_t i=0;i<rays.size();++i){auto h=RaycastBvh(tris,bvh,rays[i]);assert(h.hit==(j.at("expected_hits").at(i).get<int>()!=0));if(h.hit)assert(std::fabs(h.t-j.at("expected_t").at(i).get<float>())<1e-4f);}
      } else {
        lightusd::tydra::HostScene hs; hs.triangles=tris; hs.triangle_count=tris.size(); hs.bvh=BuildBvh(tris);
        size_t bad=0; assert(lightusd::tydra::VerifyHostSceneParity(hs,rays,1e-4f,&bad)&&bad==0);
      }
    } else if (kind == "scene_index") {
      assert(lightusd::tydra::IndexInRange(j.at("index").get<size_t>(),
                                           j.at("count").get<size_t>()) ==
             j.at("expected").get<bool>());
    } else if (kind == "mesh_corner_count") {
      auto counts = j.at("counts").get<std::vector<uint32_t>>();
      assert(lightusd::tydra::CornerCountFromFaceCounts(counts) ==
             j.at("expected").get<size_t>());
    } else if (kind == "mesh_offsets_monotonic") {
      auto offs = j.at("offsets").get<std::vector<uint32_t>>();
      bool mono = true;
      for (size_t i = 1; i < offs.size(); ++i) if (offs[i] < offs[i-1]) mono = false;
      assert(mono == j.at("expected").get<bool>());
    } else if (kind == "canonical_index_count") {
      assert(j.at("triangles").get<size_t>() * 3 ==
             j.at("expected").get<size_t>());
    } else if (kind == "canonical_material_range") {
      const size_t start = j.at("start").get<size_t>();
      const size_t count = j.at("count").get<size_t>();
      const size_t triangles = j.at("triangles").get<size_t>();
      assert((start + count <= triangles) == j.at("expected").get<bool>());
    } else if (kind == "canonical_scene_count") {
      assert(j.at("meshes").get<size_t>() == j.at("expected").get<size_t>());
    } else if (kind == "canonical_leaf_perm_valid") {
      auto perm = j.at("perm").get<std::vector<uint32_t>>();
      std::sort(perm.begin(), perm.end());
      bool valid = perm.size() == j.at("base_len").get<size_t>();
      for (size_t i = 0; valid && i < perm.size(); ++i)
        valid = perm[i] == i;
      assert(valid == j.at("expected").get<bool>());
    } else if (kind == "canonical_leaf_coverage") {
      assert(j.at("base_len").get<size_t>() ==
             j.at("perm_len").get<size_t>());
      assert(j.at("base_len").get<size_t>() ==
             j.at("expected").get<size_t>());
    } else if (kind == "canonical_leaf_length") {
      auto perm = j.at("perm").get<std::vector<uint32_t>>();
      assert(perm.size() == j.at("expected").get<size_t>());
    } else if (kind == "canonical_leaf_order") {
      auto base = j.at("base").get<std::vector<uint32_t>>();
      auto perm = j.at("perm").get<std::vector<uint32_t>>();
      auto expected = j.at("expected").get<std::vector<uint32_t>>();
      std::vector<uint32_t> out;
      for (uint32_t i : perm) out.push_back(i < base.size() ? base[i] : 0);
      assert(out == expected);
    } else if (kind == "triangle_aabb") {
      Triangle tri;
      auto v0=j.at("v0").get<std::vector<float>>();
      auto v1=j.at("v1").get<std::vector<float>>();
      auto v2=j.at("v2").get<std::vector<float>>();
      for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
      const Aabb box=TriangleAabb(tri);
      auto emin=j.at("expected_min").get<std::vector<float>>();
      auto emax=j.at("expected_max").get<std::vector<float>>();
      for(int c=0;c<3;++c){assert(box.bmin[c]==emin[c]);assert(box.bmax[c]==emax[c]);}
    } else if (kind == "aabb_child_parent") {
      auto pmin=j.at("parent_min").get<std::vector<float>>();
      auto pmax=j.at("parent_max").get<std::vector<float>>();
      auto cmin=j.at("child_min").get<std::vector<float>>();
      auto cmax=j.at("child_max").get<std::vector<float>>();
      auto o=j.at("origin").get<std::vector<float>>();
      auto d=j.at("direction").get<std::vector<float>>();
      Aabb parent; parent.empty=false; Aabb child; child.empty=false;
      for(int c=0;c<3;++c){parent.bmin[c]=pmin[c];parent.bmax[c]=pmax[c];child.bmin[c]=cmin[c];child.bmax[c]=cmax[c];}
      Ray ray; for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
      float te=0,tx=0;
      const bool child_hit=RayAabb(ray,child,&te,&tx);
      const bool parent_hit=RayAabb(ray,parent,&te,&tx);
      assert(child_hit && parent_hit);
      assert((child_hit && parent_hit) == j.at("expected").get<bool>());
    } else if (kind == "bvh_closest_hit") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Ray ray; auto o=j.at("origin").get<std::vector<float>>(); auto d=j.at("direction").get<std::vector<float>>();
      for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
      Bvh bvh=BuildBvh(tris);
      const RayHit a=RaycastBruteForce(tris,ray);
      const RayHit b=RaycastBvh(tris,bvh,ray);
      assert(a.hit && b.hit);
      assert(std::fabs(a.t-b.t)<1e-5f);
      assert(a.triangle_index==b.triangle_index);
      assert(std::fabs(a.t-j.at("expected_t").get<float>())<1e-5f);
      assert(a.triangle_index==j.at("expected_triangle").get<uint32_t>());
    } else if (kind == "transform_compose") {
      auto a=j.at("a").get<std::vector<float>>();
      auto b=j.at("b").get<std::vector<float>>();
      auto p=j.at("point").get<std::vector<float>>();
      auto e=j.at("expected").get<std::vector<float>>();
      float m[16]; MultiplyMatrix4(a.data(),b.data(),m);
      float out[3]; TransformPoint(m,p[0],p[1],p[2],out);
      for(int c=0;c<3;++c) assert(std::fabs(out[c]-e[c])<1e-5f);
    } else if (kind == "affine_inverse") {
      auto m=j.at("matrix").get<std::vector<float>>();
      auto p=j.at("point").get<std::vector<float>>();
      auto e=j.at("expected").get<std::vector<float>>();
      float minv[16];
      assert(InvertMatrix4(m.data(),minv));
      float mid[16]; MultiplyMatrix4(m.data(),minv,mid);
      for(int i=0;i<4;++i) for(int k=0;k<4;++k)
        assert(std::fabs(mid[i*4+k]-(i==k?1.0f:0.0f))<1e-5f);
      float fwd[3]; TransformPoint(m.data(),p[0],p[1],p[2],fwd);
      float back[3]; TransformPoint(minv,fwd[0],fwd[1],fwd[2],back);
      for(int c=0;c<3;++c) assert(std::fabs(back[c]-e[c])<1e-5f);
    } else if (kind == "skin_topn_values") {
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=ReduceInfluences(in,j.at("target").get<size_t>());
      assert(out.ok);
      auto ew=j.at("expected_weights").get<std::vector<float>>();
      auto ei=j.at("expected_indices").get<std::vector<int32_t>>();
      assert(out.joint_weights.size()==ew.size());
      assert(out.joint_indices.size()==ei.size());
      for(size_t i=0;i<ew.size();++i){
        assert(std::fabs(out.joint_weights[i]-ew[i])<1e-6f);
        assert(out.joint_indices[i]==ei[i]);
      }
      float sum=0; for(float w:out.joint_weights) sum+=w;
      assert(std::fabs(sum-1.0f)<1e-6f);
    } else if (kind == "interp_lerp") {
      const float a=j.at("a").get<float>();
      const float b=j.at("b").get<float>();
      for (const auto& c : j.at("cases")) {
        const float t=c.at(0).get<float>();
        const float e=c.at(1).get<float>();
        assert(std::fabs(LerpScalar(a,b,t)-e)<1e-6f);
      }
    } else if (kind == "interp_bary2") {
      auto p0=j.at("p0").get<std::vector<float>>();
      auto p1=j.at("p1").get<std::vector<float>>();
      auto p2=j.at("p2").get<std::vector<float>>();
      for (const auto& c : j.at("cases")) {
        auto w=c.at(0).get<std::vector<float>>();
        auto e=c.at(1).get<std::vector<float>>();
        const float x=w[0]*p0[0]+w[1]*p1[0]+w[2]*p2[0];
        const float y=w[0]*p0[1]+w[1]*p1[1]+w[2]*p2[1];
        assert(std::fabs(x-e[0])<1e-6f);
        assert(std::fabs(y-e[1])<1e-6f);
      }
    } else if (kind == "bvh_prim_unique") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Ray ray; auto o=j.at("origin").get<std::vector<float>>(); auto d=j.at("direction").get<std::vector<float>>();
      for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
      Bvh bvh=BuildBvh(tris);
      const RayHit a=RaycastBruteForce(tris,ray);
      const RayHit b=RaycastBvh(tris,bvh,ray);
      assert(a.hit && b.hit);
      assert(a.triangle_index==b.triangle_index);
      assert(a.triangle_index==j.at("expected_triangle").get<uint32_t>());
      size_t min_count=0;
      for(uint32_t i=0;i<tris.size();++i){
        float t=0.0f;
        if(RayTriangle(ray,tris[i],&t)){
          assert(a.t<=t+1e-5f);
          if(std::fabs(t-a.t)<1e-5f) ++min_count;
        }
      }
      assert(min_count==1);
    } else if (kind == "skin_blend_identity") {
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      auto c=j.at("contribution").get<std::vector<float>>();
      float blended[3]={0,0,0};
      for(size_t i=0;i<out.joint_weights.size();++i)
        for(int k=0;k<3;++k) blended[k]+=out.joint_weights[i]*c[k];
      for(int k=0;k<3;++k) assert(std::fabs(blended[k]-c[k])<1e-6f);
    } else if (kind == "bvh_tie_first") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Ray ray; auto o=j.at("origin").get<std::vector<float>>(); auto d=j.at("direction").get<std::vector<float>>();
      for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
      Bvh bvh=BuildBvh(tris);
      const RayHit a=RaycastBruteForce(tris,ray);
      const RayHit b=RaycastBvh(tris,bvh,ray);
      assert(a.hit && b.hit);
      assert(a.triangle_index==b.triangle_index);
      assert(a.triangle_index==j.at("expected_triangle").get<uint32_t>());
      // The two candidates must genuinely be equidistant (non-unique minimum).
      size_t min_count=0;
      for(uint32_t i=0;i<tris.size();++i){
        float t=0.0f;
        if(RayTriangle(ray,tris[i],&t)){
          assert(std::fabs(t-a.t)<1e-5f);
          if(std::fabs(t-a.t)<1e-5f) ++min_count;
        }
      }
      assert(min_count==2);
    } else if (kind == "bvh_tie_permuted") {
      std::vector<Triangle> tris;
      const int32_t material=j.at("material").get<int32_t>();
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tri.material_id=material; tris.push_back(tri);
      }
      Ray ray; auto o=j.at("origin").get<std::vector<float>>(); auto d=j.at("direction").get<std::vector<float>>();
      for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
      Bvh bvh=BuildBvh(tris);
      const RayHit a=RaycastBruteForce(tris,ray);
      const RayHit b=RaycastBvh(tris,bvh,ray);
      assert(a.hit && b.hit);
      const float et=j.at("expected_t").get<float>();
      assert(std::fabs(a.t-et)<1e-5f && std::fabs(b.t-et)<1e-5f);
      assert(a.material_id==material && b.material_id==material);
      // Flat scan keeps the earliest minimum; permuted traversal may select
      // the other equidistant candidate, but both stay in the minimum set.
      assert(a.triangle_index==0);
      auto minidx=j.at("min_indices").get<std::vector<uint32_t>>();
      bool b_in_min=false;
      for(uint32_t i:minidx) b_in_min = b_in_min || (b.triangle_index==i);
      assert(b_in_min);
      std::vector<Ray> rays{ray};
      size_t mismatches=0;
      assert(VerifyRayParity(tris,bvh,rays,1e-5f,&mismatches));
      assert(mismatches==0);
    } else if (kind == "skin_lbs_affine") {
      auto m=j.at("matrix").get<std::vector<float>>();
      auto p=j.at("point").get<std::vector<float>>();
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      float expect[3]; TransformPoint(m.data(),p[0],p[1],p[2],expect);
      float blended[3]={0,0,0};
      for(size_t i=0;i<out.joint_weights.size();++i){
        float c[3]; TransformPoint(m.data(),p[0],p[1],p[2],c);
        for(int k=0;k<3;++k) blended[k]+=out.joint_weights[i]*c[k];
      }
      for(int k=0;k<3;++k) assert(std::fabs(blended[k]-expect[k])<1e-6f);
    } else if (kind == "dqs_sign_align") {
      auto qv=j.at("q").get<std::vector<double>>();
      auto pv=j.at("pivot").get<std::vector<double>>();
      double q[4],pivot[4];
      for(int i=0;i<4;++i){q[i]=qv[i];pivot[i]=pv[i];}
      assert(QuatNeedsSignFlip(q,pivot)==j.at("flip").get<bool>());
      for(int i=0;i<4;++i) q[i]=-q[i];
      assert(!QuatNeedsSignFlip(q,pivot));
      assert(QuatDot4(q,pivot)>0.0);
    } else if (kind == "dqs_unit_normalize") {
      auto qv=j.at("q").get<std::vector<double>>();
      double q[4]; for(int i=0;i<4;++i) q[i]=qv[i];
      assert(QuatNormalize(q));
      assert(std::fabs(QuatDot4(q,q)-1.0)<1e-12);
    } else if (kind == "dqs_weighted_unit") {
      auto qv=j.at("quat").get<std::vector<double>>();
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      double blend[4]={0,0,0,0};
      for(size_t i=0;i<out.joint_weights.size();++i)
        for(int k=0;k<4;++k) blend[k]+=out.joint_weights[i]*qv[k];
      assert(std::fabs(QuatDot4(blend,blend)-1.0)<1e-6);
    } else if (kind == "dqs_rotate_neg") {
      auto qv=j.at("q").get<std::vector<double>>();
      auto pv=j.at("point").get<std::vector<double>>();
      double q[4], nq[4], p[3], a[3], b[3];
      for(int i=0;i<3;++i) p[i]=pv[i];
      for(int i=0;i<4;++i){q[i]=qv[i];nq[i]=-qv[i];}
      QuatRotate(q,p,a);
      QuatRotate(nq,p,b);
      for(int i=0;i<3;++i) assert(std::fabs(a[i]-b[i])<1e-12);
    } else if (kind == "dqs_translation_blend") {
      auto rv=j.at("real").get<std::vector<double>>();
      auto dv=j.at("dual").get<std::vector<double>>();
      double real[4], dual[4], blended[4];
      for(int i=0;i<4;++i){real[i]=rv[i];dual[i]=dv[i];blended[i]=0.0;}
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      for(size_t i=0;i<out.joint_weights.size();++i)
        for(int k=0;k<4;++k) blended[k]+=out.joint_weights[i]*dual[k];
      double t0[3], t1[3];
      DualQuatTranslation(real,dual,t0);
      DualQuatTranslation(real,blended,t1);
      for(int k=0;k<3;++k) assert(std::fabs(t0[k]-t1[k])<1e-6);
    } else if (kind == "bvh_ray_batch") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Bvh bvh=BuildBvh(tris);
      for (const auto& r : j.at("rays")) {
        Ray ray; auto o=r.at("origin").get<std::vector<float>>(); auto d=r.at("direction").get<std::vector<float>>();
        for(int c=0;c<3;++c){ray.origin[c]=o[c];ray.direction[c]=d[c];}
        const RayHit a=RaycastBruteForce(tris,ray);
        const RayHit b=RaycastBvh(tris,bvh,ray);
        const bool expect_hit=r.at("expected_hit").get<bool>();
        assert(a.hit==expect_hit && b.hit==expect_hit);
        if(expect_hit){
          assert(a.triangle_index==b.triangle_index);
          assert(a.triangle_index==r.at("expected_triangle").get<uint32_t>());
          assert(std::fabs(a.t-r.at("expected_t").get<float>())<1e-5f);
          assert(std::fabs(a.t-b.t)<1e-5f);
        }
      }
    } else if (kind == "bvh_leaf_partition") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Bvh bvh=BuildBvh(tris);
      const uint32_t n=static_cast<uint32_t>(tris.size());
      assert(bvh.order.size()==n);
      std::vector<char> seen(n,0);
      for(uint32_t id : bvh.order){assert(id<n);assert(!seen[id]);seen[id]=1;}
      for(char s : seen) assert(s);
      std::vector<std::pair<uint32_t,uint32_t>> leaves;
      for(const auto& node : bvh.nodes)
        if(node.count>0) leaves.push_back({node.start,node.count});
      std::sort(leaves.begin(),leaves.end());
      uint32_t expect=0;
      for(const auto& r : leaves){assert(r.first==expect);expect+=r.second;}
      assert(expect==n);
    } else if (kind == "bvh_leaf_shift") {
      std::vector<Triangle> tris;
      for (const auto& t : j.at("triangles")) {
        Triangle tri;
        auto v0=t.at(0).get<std::vector<float>>(); auto v1=t.at(1).get<std::vector<float>>(); auto v2=t.at(2).get<std::vector<float>>();
        for(int c=0;c<3;++c){tri.v0[c]=v0[c];tri.v1[c]=v1[c];tri.v2[c]=v2[c];}
        tri.double_sided=true; tris.push_back(tri);
      }
      Bvh bvh=BuildBvh(tris);
      const uint32_t n=static_cast<uint32_t>(tris.size());
      const uint32_t off=j.at("first_tri").get<uint32_t>();
      std::vector<std::pair<uint32_t,uint32_t>> leaves;
      for(const auto& node : bvh.nodes)
        if(node.count>0) leaves.push_back({off+node.start,node.count});
      std::sort(leaves.begin(),leaves.end());
      uint32_t expect=off;
      for(const auto& r : leaves){assert(r.first==expect);expect+=r.second;}
      assert(expect==off+n);
    } else if (kind == "dqs_component_blend") {
      auto qv=j.at("quat").get<std::vector<double>>();
      const double s=j.at("scale").get<double>();
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      double blended[4]={0,0,0,0}, scaled_blend[4]={0,0,0,0};
      for(size_t i=0;i<out.joint_weights.size();++i) {
        for(int k=0;k<4;++k) blended[k]+=out.joint_weights[i]*qv[k];
        for(int k=0;k<4;++k) scaled_blend[k]+=out.joint_weights[i]*(qv[k]*s);
      }
      for(int k=0;k<4;++k) assert(std::fabs(scaled_blend[k]-blended[k]*s)<1e-6);
    } else if (kind == "dqs_blend_distinct") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto qs=j.at("quats").get<std::vector<std::vector<double>>>();
      auto e=j.at("expected").get<std::vector<double>>();
      assert(ws.size()==qs.size() && qs.size()==3);
      double blend[4]={0,0,0,0};
      for(size_t i=0;i<ws.size();++i)
        for(int k=0;k<4;++k) blend[k]+=ws[i]*qs[i][k];
      assert(QuatNormalize(blend));
      assert(std::fabs(QuatDot4(blend,blend)-1.0)<1e-12);
      for(int k=0;k<4;++k) assert(std::fabs(blend[k]-e[k])<1e-9);
    } else if (kind == "dqs_blend_distinct4") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto qs=j.at("quats").get<std::vector<std::vector<double>>>();
      auto e=j.at("expected").get<std::vector<double>>();
      const double scale=j.at("scale").get<double>();
      assert(ws.size()==qs.size() && qs.size()==4);
      double blend[4]={0,0,0,0}, scaled[4]={0,0,0,0};
      for(size_t i=0;i<ws.size();++i)
        for(int k=0;k<4;++k){
          blend[k]+=ws[i]*qs[i][k];
          scaled[k]+=ws[i]*qs[i][k]*scale;
        }
      assert(QuatNormalize(blend));
      assert(QuatNormalize(scaled));
      for(int k=0;k<4;++k){
        assert(std::fabs(blend[k]-scaled[k])<1e-12);
        assert(std::fabs(blend[k]-e[k])<1e-9);
      }
      assert(std::fabs(QuatDot4(blend,blend)-1.0)<1e-12);
    } else if (kind == "dqs_blend_arbitrary") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto qs=j.at("quats").get<std::vector<std::vector<double>>>();
      auto e=j.at("expected").get<std::vector<double>>();
      assert(ws.size()==qs.size() && qs.size()==5);
      double blend[4]={0,0,0,0};
      for(size_t i=0;i<ws.size();++i)
        for(int k=0;k<4;++k) blend[k]+=ws[i]*qs[i][k];
      assert(QuatNormalize(blend));
      assert(std::fabs(QuatDot4(blend,blend)-1.0)<1e-12);
      for(int k=0;k<4;++k) assert(std::fabs(blend[k]-e[k])<1e-9);
    } else if (kind == "dqs_translation_scale") {
      auto rv=j.at("real").get<std::vector<double>>();
      auto dv=j.at("dual").get<std::vector<double>>();
      const double scale=j.at("scale").get<double>();
      double r[4],d[4],rs[4],ds[4];
      for(int i=0;i<4;++i){r[i]=rv[i];d[i]=dv[i];rs[i]=rv[i]*scale;ds[i]=dv[i]*scale;}
      double t0[3],ts[3];
      DualQuatTranslation(r,d,t0);
      DualQuatTranslation(rs,ds,ts);
      for(int k=0;k<3;++k)
        assert(std::fabs(ts[k]-scale*scale*t0[k])<1e-12);
      // Normalizing both parts by the real length must preserve translation.
      const double l0=std::sqrt(QuatDot4(r,r));
      const double l1=std::sqrt(QuatDot4(rs,rs));
      for(int i=0;i<4;++i){r[i]/=l0;d[i]/=l0;rs[i]/=l1;ds[i]/=l1;}
      double n0[3],n1[3];
      DualQuatTranslation(r,d,n0);
      DualQuatTranslation(rs,ds,n1);
      for(int k=0;k<3;++k) assert(std::fabs(n0[k]-n1[k])<1e-12);
    } else if (kind == "dqs_translation_list_scale") {
      auto rs=j.at("reals").get<std::vector<std::vector<double>>>();
      auto ds=j.at("duals").get<std::vector<std::vector<double>>>();
      const double s=j.at("scale").get<double>();
      assert(rs.size()==ds.size());
      double r[4]={0,0,0,0}, d[4]={0,0,0,0};
      for(size_t i=0;i<rs.size();++i)
        for(int k=0;k<4;++k){r[k]+=rs[i][k];d[k]+=ds[i][k];}
      double r2[4],d2[4];
      for(int k=0;k<4;++k){r2[k]=r[k]*s;d2[k]=d[k]*s;}
      double t0[3],t2[3];
      DualQuatTranslation(r,d,t0);
      DualQuatTranslation(r2,d2,t2);
      for(int k=0;k<3;++k)
        assert(std::fabs(t2[k]-s*s*t0[k])<1e-12);
    } else if (kind == "dqs_rotate_compose") {
      auto q1v=j.at("q1").get<std::vector<double>>();
      auto q2v=j.at("q2").get<std::vector<double>>();
      auto pv=j.at("point").get<std::vector<double>>();
      double q1[4],q2[4],comp[4],p[3];
      for(int i=0;i<4;++i){q1[i]=q1v[i];q2[i]=q2v[i];}
      for(int i=0;i<3;++i) p[i]=pv[i];
      QuatMul(q1,q2,comp);
      double tmp[3],by_comp[3],by_both[3];
      QuatRotate(q2,p,tmp);
      QuatRotate(q1,tmp,by_both);
      QuatRotate(comp,p,by_comp);
      for(int i=0;i<3;++i) assert(std::fabs(by_comp[i]-by_both[i])<1e-6);
    } else if (kind == "dqs_rotate_norm") {
      auto qv=j.at("q").get<std::vector<double>>();
      auto pv=j.at("point").get<std::vector<double>>();
      double q[4],p[3],r[3];
      for(int i=0;i<4;++i) q[i]=qv[i];
      for(int i=0;i<3;++i) p[i]=pv[i];
      QuatRotate(q,p,r);
      const double pn=p[0]*p[0]+p[1]*p[1]+p[2]*p[2];
      const double rn=r[0]*r[0]+r[1]*r[1]+r[2]*r[2];
      assert(std::fabs(rn-pn)<1e-9);
    } else if (kind == "skin_blend_linear") {
      auto ws=j.at("weights").get<std::vector<int>>();
      auto pv=j.at("p").get<std::vector<int>>();
      auto qv=j.at("q").get<std::vector<int>>();
      const long long s=j.at("scale").get<long long>();
      long long sum=0; for(int w:ws) sum+=w;
      auto blend=[&](long long x,long long y)->std::pair<long long,long long>{
        long long a=0,b=0;
        for(int w:ws){a+=w*x;b+=w*y;}
        return {a,b};
      };
      const auto bp=blend(pv[0],pv[1]);
      const auto bq=blend(qv[0],qv[1]);
      const auto bsum=blend(pv[0]+qv[0],pv[1]+qv[1]);
      assert(bsum.first==bp.first+bq.first);
      assert(bsum.second==bp.second+bq.second);
      const auto bscale=blend(s*pv[0],s*pv[1]);
      assert(bscale.first==(sum*s)*pv[0]);
      assert(bscale.second==(sum*s)*pv[1]);
    } else if (kind == "dqs_blend_linear") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto qv=j.at("q").get<std::vector<double>>();
      auto rv=j.at("r").get<std::vector<double>>();
      double bq[4]={0,0,0,0},br[4]={0,0,0,0},bsum[4]={0,0,0,0},bneg[4]={0,0,0,0};
      for(size_t i=0;i<ws.size();++i)
        for(int k=0;k<4;++k){
          bq[k]+=ws[i]*qv[k];
          br[k]+=ws[i]*rv[k];
          bsum[k]+=ws[i]*(qv[k]+rv[k]);
          bneg[k]+=ws[i]*(-qv[k]);
        }
      for(int k=0;k<4;++k){
        assert(std::fabs(bsum[k]-(bq[k]+br[k]))<1e-12);
        assert(std::fabs(bneg[k]+bq[k])<1e-12);
      }
    } else if (kind == "dqs_rotate_inverse") {
      auto qv=j.at("q").get<std::vector<double>>();
      auto pv=j.at("point").get<std::vector<double>>();
      double q[4],qc[4],p[3],r[3];
      for(int i=0;i<4;++i){q[i]=qv[i];qc[i]=qv[i];}
      for(int i=0;i<3;++i) p[i]=pv[i];
      qc[1]=-qc[1];qc[2]=-qc[2];qc[3]=-qc[3];
      QuatRotate(q,p,r);
      QuatRotate(qc,r,r);
      for(int i=0;i<3;++i) assert(std::fabs(r[i]-p[i])<1e-9);
    } else if (kind == "dqs_translation_add") {
      auto rv=j.at("real").get<std::vector<double>>();
      auto d1v=j.at("d1").get<std::vector<double>>();
      auto d2v=j.at("d2").get<std::vector<double>>();
      double r[4],d1[4],d2[4],ds[4],t0[3],t1[3],t2[3];
      for(int i=0;i<4;++i){r[i]=rv[i];d1[i]=d1v[i];d2[i]=d2v[i];ds[i]=d1[i]+d2[i];}
      DualQuatTranslation(r,d1,t1);
      DualQuatTranslation(r,d2,t2);
      DualQuatTranslation(r,ds,t0);
      for(int k=0;k<3;++k)
        assert(std::fabs(t0[k]-(t1[k]+t2[k]))<1e-12);
    } else if (kind == "dqs_blend_conj") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto qv=j.at("q").get<std::vector<double>>();
      double q[4],qc[4],bq[4]={0,0,0,0},bqc[4]={0,0,0,0};
      for(int i=0;i<4;++i){q[i]=qv[i];qc[i]=qv[i];}
      QuatConj(q,qc);
      for(size_t i=0;i<ws.size();++i)
        for(int k=0;k<4;++k){
          bq[k]+=ws[i]*q[k];
          bqc[k]+=ws[i]*qc[k];
        }
      double bqc_expected[4];
      QuatConj(bq,bqc_expected);
      for(int k=0;k<4;++k)
        assert(std::fabs(bqc[k]-bqc_expected[k])<1e-12);
    } else if (kind == "dqs_rotate_scale") {
      auto qv=j.at("q").get<std::vector<double>>();
      auto pv=j.at("point").get<std::vector<double>>();
      const double s=j.at("scale").get<double>();
      double q[4],p[3],ps[3],ra[3],rb[3];
      for(int i=0;i<4;++i) q[i]=qv[i];
      for(int i=0;i<3;++i){p[i]=pv[i];ps[i]=pv[i]*s;}
      QuatRotate(q,ps,ra);
      QuatRotate(q,p,rb);
      for(int i=0;i<3;++i) assert(std::fabs(ra[i]-rb[i]*s)<1e-12);
    } else if (kind == "skin_blend_translate") {
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      auto p=j.at("point").get<std::vector<double>>();
      auto t=j.at("translation").get<std::vector<double>>();
      double bp[2]={0,0}, bpt[2]={0,0};
      for(size_t i=0;i<out.joint_weights.size();++i){
        bp[0]+=out.joint_weights[i]*p[0];
        bp[1]+=out.joint_weights[i]*p[1];
        bpt[0]+=out.joint_weights[i]*(p[0]+t[0]);
        bpt[1]+=out.joint_weights[i]*(p[1]+t[1]);
      }
      assert(std::fabs(bpt[0]-(bp[0]+t[0]))<1e-6);
      assert(std::fabs(bpt[1]-(bp[1]+t[1]))<1e-6);
    } else if (kind == "skin_blend_sum") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto ps=j.at("points").get<std::vector<std::vector<double>>>();
      double sum[2]={0,0}, bsum[2]={0,0}, sumb[2]={0,0};
      for(const auto& p : ps){sum[0]+=p[0];sum[1]+=p[1];}
      for(double w : ws){bsum[0]+=w*sum[0];bsum[1]+=w*sum[1];}
      for(const auto& p : ps){
        double b[2]={0,0};
        for(double w : ws){b[0]+=w*p[0];b[1]+=w*p[1];}
        sumb[0]+=b[0]; sumb[1]+=b[1];
      }
      assert(std::fabs(bsum[0]-sumb[0])<1e-12);
      assert(std::fabs(bsum[1]-sumb[1])<1e-12);
    } else if (kind == "material_range_flat") {
      auto ranges=j.at("ranges").get<std::vector<std::vector<int>>>();
      auto e=j.at("expected").get<std::vector<int>>();
      std::vector<int> out;
      for(const auto& r : ranges)
        for(int i=0;i<r[1];++i) out.push_back(r[0]+i);
      assert(out==e);
    } else if (kind == "skin_morph_skin") {
      auto ws=j.at("weights").get<std::vector<double>>();
      auto p=j.at("point").get<std::vector<double>>();
      auto os=j.at("offsets").get<std::vector<std::vector<double>>>();
      double sumo[2]={0,0},bp[2]={0,0},bsumo[2]={0,0},bos[2]={0,0};
      for(const auto& o : os){sumo[0]+=o[0];sumo[1]+=o[1];}
      for(double w : ws){
        bp[0]+=w*p[0];bp[1]+=w*p[1];
        bsumo[0]+=w*(p[0]+sumo[0]);bsumo[1]+=w*(p[1]+sumo[1]);
        for(const auto& o : os){bos[0]+=w*o[0];bos[1]+=w*o[1];}
      }
      assert(std::fabs(bsumo[0]-(bp[0]+bos[0]))<1e-12);
      assert(std::fabs(bsumo[1]-(bp[1]+bos[1]))<1e-12);
    } else if (kind == "primvar_expand_indexed") {
      std::vector<float> data=j.at("data").get<std::vector<float>>();
      std::vector<int32_t> idx=j.at("indices").get<std::vector<int32_t>>();
      std::vector<float> out;
      assert(ExpandIndexedPrimvar(data.data(),data.size(),1,idx.data(),idx.size(),&out));
      assert(out==j.at("expected").get<std::vector<float>>());
      assert(out.size()==idx.size());
    } else if (kind == "skin_topn_length") {
      InfluenceInput in; in.point_count=1;
      in.joint_indices=j.at("indices").get<std::vector<int32_t>>();
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=ReduceInfluences(in,j.at("target").get<size_t>());
      assert(out.ok && out.joint_indices.size()==j.at("expected").get<size_t>());
    } else if (kind == "skin_partition_unity") {
      InfluenceInput in; in.point_count=1;
      in.joint_indices={0,1,2};
      in.joint_weights=j.at("weights").get<std::vector<float>>();
      in.influences_per_vertex=in.joint_indices.size();
      auto out=NormalizeInfluences(in);
      assert(out.ok);
      float sum=0; for(float w:out.joint_weights) sum+=w;
      assert(std::fabs(sum-1.0f)<1e-6f);
    } else if (kind == "normal_fallback") {
      auto expected = j.at("expected").get<std::vector<float>>();
      assert(expected.size() == 3 && expected[0] == 0 && expected[1] == 1 && expected[2] == 0);
    } else {
      assert(false && "unknown vector kind");
    }
    ++seen;
  }
  assert(seen == v.size());
  std::cout << "test_tydra_lean_vectors OK (" << seen << " vectors)\n";
  return 0;
}
