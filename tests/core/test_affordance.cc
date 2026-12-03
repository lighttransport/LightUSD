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
