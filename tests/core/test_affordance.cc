// SPDX-License-Identifier: Apache-2.0
// Unit test for src/tydra/affordance.cc: listing, structural rules, geometric checks (approach, closing span) against
// a box collider, and an override layer round trip.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

#include "load-usd.hh"
#include "stage/stage.hh"
#include "tydra/affordance.hh"

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, const std::string& detail = {}) {
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
  }
}

const char* kStage = R"(#usda 1.0
(
    defaultPrim = "World"
)
def Xform "World"
{
    def Xform "box" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
        def Cube "shape" (prepend apiSchemas = ["PhysicsCollisionAPI"])
        {
            double size = 0.1
        }
    }
    def Xform "door" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
    }
    def PhysicsRevoluteJoint "hinge"
    {
    }
    def PhysicsFixedJoint "weld"
    {
    }
}
)";

lightusd::tydra::Affordance Make(const std::string& prim, const std::string& name, const std::string& type) {
  lightusd::tydra::Affordance a;
  a.prim = prim;
  a.name = name;
  a.type = type;
  a.has_pose = true;
  return a;
}

size_t Count(const lightusd::tydra::AffordanceReport& r, const std::string& rule, const std::string& name) {
  size_t n = 0;
  for (const auto& i : r.issues)
    if (i.rule == rule && i.path.find("#" + name) != std::string::npos) ++n;
  return n;
}
}  // namespace

int main() {
  using namespace lightusd::tydra;
  std::ofstream("test_aff_base.usda", std::ios::binary) << kStage;
  lightusd::Stage base;
  std::string warn, err;
  Check(lightusd::LoadUSDComposed("test_aff_base.usda", &base, &warn, &err), "load", err);

  std::vector<Affordance> set;
  Affordance good = Make("/World/box", "good", "grasp");
  good.width = 0.1, good.has_width = true, good.quality = 0.9, good.label = "box grasp";
  set.push_back(good);
  Affordance wide = Make("/World/box", "wide", "grasp");
  wide.width = 0.2, wide.has_width = true;
  set.push_back(wide);
  Affordance miss = Make("/World/box", "miss", "grasp");
  miss.width = 0.1, miss.has_width = true;
  miss.pose[14] = 5;  // origin 5 m up: the +Z approach ray moves away from the box
  set.push_back(miss);
  Affordance badtype = Make("/World/box", "badtype", "wave");
  set.push_back(badtype);
  Affordance nowidth = Make("/World/box", "nowidth", "grasp");
  set.push_back(nowidth);
  Affordance scaled = Make("/World/box", "scaled", "handle");
  scaled.pose[0] = 2;
  set.push_back(scaled);
  Affordance open_nojoint = Make("/World/door", "open_nojoint", "open");
  set.push_back(open_nojoint);
  Affordance open_ok = Make("/World/door", "open_ok", "open");
  open_ok.joint = "/World/hinge";
  set.push_back(open_ok);
  Affordance open_fixed = Make("/World/door", "open_fixed", "press");
  open_fixed.joint = "/World/weld";
  set.push_back(open_fixed);
  Affordance q = Make("/World/door", "q", "push");
  q.quality = 1.5;
  set.push_back(q);

  std::ofstream("test_aff_layer.usda", std::ios::binary) << AffordancesToUsda(set);
  std::ofstream("test_aff_root.usda", std::ios::binary) << "#usda 1.0\n(\n    subLayers = [@./test_aff_layer.usda@, @./test_aff_base.usda@]\n)\n";
  lightusd::Stage st;
  Check(lightusd::LoadUSDComposed("test_aff_root.usda", &st, &warn, &err), "load composed", err);

  std::vector<Affordance> listed;
  ListAffordances(st, &listed);
  Check(listed.size() == set.size(), "all affordances re-read", std::to_string(listed.size()));
  bool found = false;
  for (const Affordance& a : listed)
    if (a.name == "good") {
      found = true;
      Check(a.type == "grasp" && a.has_width && std::fabs(a.width - 0.1) < 1e-6 && std::fabs(a.quality - 0.9) < 1e-6 && a.label == "box grasp" &&
                a.owner_body == "/World/box",
            "values round trip");
    }
  Check(found, "good found");

  AffordanceReport r;
  Check(ValidateAffordances(st, AffordanceOptions(), &r, &err), "validate", err);
  Check(r.issues.empty() == false, "issues found");
  size_t good_issues = 0;
  for (const auto& i : r.issues) good_issues += i.path.find("#good") != std::string::npos;
  Check(good_issues == 0, "valid grasp is clean");
  Check(Count(r, "affordance.span", "wide") == 1, "wrong width flagged");
  Check(Count(r, "affordance.approach", "miss") == 1, "approach miss flagged");
  Check(Count(r, "affordance.type", "badtype") == 1, "unknown type flagged");
  Check(Count(r, "affordance.width", "nowidth") == 1, "missing width flagged");
  Check(Count(r, "affordance.pose", "scaled") == 1, "non-rigid pose flagged");
  Check(Count(r, "affordance.joint", "open_nojoint") == 1, "open without joint flagged");
  Check(Count(r, "affordance.joint", "open_ok") == 0, "revolute joint accepted");
  Check(Count(r, "affordance.joint", "open_fixed") == 1, "fixed joint rejected");
  Check(Count(r, "affordance.quality", "q") == 1, "quality range flagged");
  Check(r.errors >= 5 && r.warnings >= 3, "counts", std::to_string(r.errors) + "/" + std::to_string(r.warnings));

  // push / press / support geometry and joint connectivity
  {
    std::ofstream("test_aff_geo.usda", std::ios::binary) << R"(#usda 1.0
(
    upAxis = "Z"
)
def Xform "World"
{
    def Xform "table" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
        def Cube "top"
        {
            double size = 1
        }
    }
    def Xform "other" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
    }
    def Xform "leaf" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
    }
    def PhysicsRevoluteJoint "hinge"
    {
        rel physics:body0 = </World/other>
        rel physics:body1 = </World/leaf>
    }
}
)";
    std::vector<Affordance> geo;
    // +Z down (rotation by 180 degrees about X), origin just above the top face: a support seen from above
    Affordance sup = Make("/World/table", "sup", "support");
    sup.pose[5] = -1, sup.pose[10] = -1, sup.pose[14] = 0.5, sup.approach_distance = 0.2;
    geo.push_back(sup);
    Affordance side = Make("/World/table", "side", "support");  // approaching along +X reaches a vertical face
    side.pose[0] = 0, side.pose[2] = -1, side.pose[8] = 1, side.pose[10] = 0, side.pose[12] = -0.5, side.approach_distance = 0.2;
    geo.push_back(side);
    Affordance push = Make("/World/table", "push", "push");
    push.pose[14] = 3;  // above the table pointing up: nothing there
    geo.push_back(push);
    Affordance wrong = Make("/World/table", "wrongjoint", "open");
    wrong.joint = "/World/hinge";
    geo.push_back(wrong);
    std::ofstream("test_aff_geo_layer.usda", std::ios::binary) << AffordancesToUsda(geo);
    std::ofstream("test_aff_geo_root.usda", std::ios::binary)
        << "#usda 1.0\n(\n    upAxis = \"Z\"\n    subLayers = [@./test_aff_geo_layer.usda@, @./test_aff_geo.usda@]\n)\n";
    lightusd::Stage gs;
    Check(lightusd::LoadUSDComposed("test_aff_geo_root.usda", &gs, &warn, &err), "load geo", err);
    AffordanceReport gr;
    Check(ValidateAffordances(gs, AffordanceOptions(), &gr, &err), "validate geo", err);
    Check(Count(gr, "affordance.support", "sup") == 0 && Count(gr, "affordance.approach", "sup") == 0, "support from above is clean");
    Check(Count(gr, "affordance.support", "side") == 1, "vertical face is not a support");
    Check(Count(gr, "affordance.approach", "push") == 1, "push approach miss flagged");
    Check(Count(gr, "affordance.joint", "wrongjoint") == 1, "joint not connected to the body flagged");
    std::remove("test_aff_geo.usda");
    std::remove("test_aff_geo_layer.usda");
    std::remove("test_aff_geo_root.usda");
  }

  // sites written by the exporter come back as affordances
  {
    std::ofstream("test_aff_sites.usda", std::ios::binary) << R"(#usda 1.0
def Xform "World"
{
    def Xform "mug" (prepend apiSchemas = ["PhysicsRigidBodyAPI"])
    {
        def Sphere "aff_grasp__side" (prepend apiSchemas = ["MjcSiteAPI"])
        {
            double radius = 0.02
            matrix4d xformOp:transform = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0.1, 0.2, 0.3, 1))
            uniform token[] xformOpOrder = ["xformOp:transform"]
        }
        def Sphere "aff_push__back" (prepend apiSchemas = ["MjcSiteAPI"])
        {
            double radius = 0.001
        }
        def Sphere "tip" (prepend apiSchemas = ["MjcSiteAPI"])
        {
        }
    }
}
)";
    lightusd::Stage ss;
    Check(lightusd::LoadUSDComposed("test_aff_sites.usda", &ss, &warn, &err), "load sites", err);
    std::vector<Affordance> back;
    AffordancesFromSites(ss, &back);
    Check(back.size() == 2, "two annotation sites", std::to_string(back.size()));
    for (const Affordance& a : back) {
      Check(a.prim == "/World/mug" && a.owner_body == "/World/mug", "attached to the body");
      if (a.name == "side")
        Check(a.type == "grasp" && a.has_width && std::fabs(a.width - 0.04) < 1e-9 && std::fabs(a.pose[13] - 0.2) < 1e-9, "grasp recovered");
      else
        Check(a.type == "push" && !a.has_width, "push without width recovered");
    }
    std::remove("test_aff_sites.usda");
  }

  AffordanceOptions no_geo;
  no_geo.geometry = false;
  AffordanceReport r2;
  Check(ValidateAffordances(st, no_geo, &r2, &err) && Count(r2, "affordance.span", "wide") == 0, "geometry checks can be disabled");

  std::remove("test_aff_base.usda");
  std::remove("test_aff_layer.usda");
  std::remove("test_aff_root.usda");
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("affordance tests passed");
  return 0;
}
