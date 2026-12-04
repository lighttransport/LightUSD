// SPDX-License-Identifier: Apache-2.0
#include "validation-context.hh"
#include "usd-validation-internal.hh"
#include "eval/xform-eval.hh"
#include <algorithm>
#include <cmath>
#include <limits>

namespace lightusd {
namespace {
using namespace validation_detail;
bool Api(const PrimSpec& p, const std::string& name) {
  for (const auto& api : p.meta().apiSchemas()) if (api == name) return true;
  return false;
}
bool Boolean(const PrimSpec& p, const std::string& name, bool fallback) {
  const Value* value = p.property_value(name);
  return value && value->type_id() == TypeId::Bool ? *value->as_bool() : fallback;
}
std::string Parent(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == 0 || slash == std::string::npos ? "/" : path.substr(0, slash);
}
bool HasArcs(const PrimSpec& p) {
  const auto& m = p.meta();
  return !m.references.empty() || !m.payloads.empty() || !m.inherits.empty() ||
         !m.specializes.empty() || !m.variantSets().empty() || !m.variantSelections().empty();
}
// True when an ancestor of `path` in `layer` carries a composition arc, i.e. the
// prim at `path` could be defined by composition rather than by this layer.
bool UnderCompositionArc(const Layer& layer, std::string path) {
  while (path.size() > 1) {
    path = Parent(path);
    if (path == "/") break;
    const PrimSpec* a = layer.prim_at_path(path);
    if (a && HasArcs(*a)) return true;
  }
  return false;
}
// True when the stage's default traversal may reach `path`; OpenUSD's physics
// validators see no other prim. A `class` or inactive spec on the way rules it
// out, and so does an `over` that no arc or sublayer could define.
bool OnStage(const Layer& layer, std::string path) {
  const bool sublayered = !layer.meta().subLayers.empty();
  for (; path.size() > 1; path = Parent(path)) {
    const PrimSpec* spec = layer.prim_at_path(path);
    if (!spec) continue;
    if (spec->specifier() == PrimSpecifier::Class || !spec->meta().active) return false;
    if (spec->specifier() == PrimSpecifier::Over && !sublayered && !HasArcs(*spec) &&
        !UnderCompositionArc(layer, path))
      return false;
  }
  return true;
}
}
void ValidateRegisteredPhysics(const Layer& layer, const ValidationOptions& options,
                               USDValidationResult* result) {
  if (!options.physics) return;
  const auto& registry = options.registry ? *options.registry : GetBuiltinValidationRegistry();
  Stage stage;
  stage.SetRootLayer(layer.Clone());
  for (const auto& p : layer.prims()) {
    if (!OnStage(layer, p.path().str())) continue;
    const bool body = Api(p, "PhysicsRigidBodyAPI");
    const bool collider = Api(p, "PhysicsCollisionAPI") && registry.InheritsFrom(p.type_name(), "Gprim");
    const bool articulation = Api(p, "PhysicsArticulationRootAPI");
    const auto error = [&](const char* rule, const std::string& message) {
      AddError(result, rule, p.path().str(), message);
    };
    if (body && !registry.InheritsFrom(p.type_name(), "Xformable"))
      error("physics.rigidBody.xformable", "RigidBodyAPI requires an Xformable prim");
    if (body && Boolean(p, "physics:rigidBodyEnabled", true) && !Boolean(p, "physics:kinematicEnabled", false)) {
      for (std::string path = Parent(p.path().str()); path != "/"; path = Parent(path)) {
        const auto* parent = layer.prim_at_path(path);
        if (parent && parent->meta().instanceable) {
          error("physics.rigidBody.instanceProxy", "Enabled dynamic rigid body is an instance-proxy descendant");
          break;
        }
      }
    }
    if (articulation && body && !Boolean(p, "physics:rigidBodyEnabled", true))
      error("physics.articulation.staticBody", "Articulation root cannot be a disabled rigid body");
    if (body || collider) {
      double matrix[16];
      if (ComputeWorldTransform(stage, stage.GetPrimAtPath(p.path()), matrix,
                                std::numeric_limits<double>::quiet_NaN())) {
        // A*A^T is diagonal exactly when scale has no nontrivial orientation.
        // Uniform scale is a scalar multiple of identity, independent of rotation.
        double gram[3][3] = {};
        for (size_t i = 0; i < 3; ++i) for (size_t j = 0; j < 3; ++j)
          for (size_t k = 0; k < 3; ++k) gram[i][j] += matrix[i*4+k] * matrix[j*4+k];
        const double scale = std::max({std::abs(gram[0][0]), std::abs(gram[1][1]), std::abs(gram[2][2]), 1e-30});
        const bool oriented = std::abs(gram[0][1]) > 1e-5 * scale ||
                              std::abs(gram[0][2]) > 1e-5 * scale ||
                              std::abs(gram[1][2]) > 1e-5 * scale;
        const bool uniform = !oriented && std::abs(gram[0][0] - gram[1][1]) <= 2e-5 * scale &&
                             std::abs(gram[0][0] - gram[2][2]) <= 2e-5 * scale;
        if (body && oriented)
          error("physics.rigidBody.scaleOrientation", "Rigid bodies do not support oriented nonuniform scale");
        // UsdGeomPlane colliders are static or kinematic only: flag one whose nearest enabled body (itself or an
        // ancestor) is simulated. Like OpenUSD, regardless of the plane's own collisionEnabled.
        if (collider && registry.InheritsFrom(p.type_name(), "Plane")) {
          for (std::string path = p.path().str(); path != "/"; path = Parent(path)) {
            const auto* owner = layer.prim_at_path(path);
            if (!owner || !Api(*owner, "PhysicsRigidBodyAPI") || !Boolean(*owner, "physics:rigidBodyEnabled", true))
              continue;
            if (!Boolean(*owner, "physics:kinematicEnabled", false))
              error("physics.collider.planeDynamic", "A Plane collider cannot be attached to a simulated rigid body <" + path + ">");
            break;
          }
        }
        if (collider && !uniform) for (const char* type : {"Sphere", "Capsule", "Capsule_1", "Cylinder", "Cylinder_1", "Cone", "Points"})
          if (registry.InheritsFrom(p.type_name(), type)) {
            error("physics.collider.nonUniformScale", "Collider requires uniform world scale"); break;
          }
      }
      if (Api(p, "PhysicsMassAPI")) {
        double value = 0;
        // NaN and infinity are not masses either (a plain `< 0` lets NaN pass).
        if (GetNumericScalarProperty(p, "physics:mass", &value) &&
            !(value >= 0 && std::isfinite(value)))
          error("physics.mass", "Mass must be finite and non-negative");
        if (GetNumericScalarProperty(p, "physics:density", &value) &&
            !(value >= 0 && std::isfinite(value)))
          error("physics.density", "Density must be finite and non-negative");
        const Value* axes = p.property_value("physics:principalAxes");
        // MassAPI inertia and orientation have independent fallback sentinels.
        // OpenUSD's mass-property computation resolves each independently.
        if (axes) {
          std::array<double, 4> q{};
          if (ValueToQuat(*axes, &q)) {
            const double norm = q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3];
            if (norm != 0 && std::abs(std::sqrt(norm) - 1) > 1e-5)
              error("physics.inertia", "Non-fallback principal axes must have unit length");
          }
        }
      }
    }
    if (collider && registry.InheritsFrom(p.type_name(), "Points")) {
      size_t points = 0;
      std::vector<float> widths;
      std::vector<int32_t> selectors;
      const auto has_authored_value = [&](const char* name) {
        const auto* samples = GetTimeSamplesOf(p, name);
        return GetAttrValue(p, name) || (samples && !samples->empty());
      };
      const bool have_primvar = has_authored_value("primvars:widths");
      const bool indexed = have_primvar && has_authored_value("primvars:widths:indices");
      const PropMeta* meta = p.property_meta("primvars:widths");
      const int authored_size = meta && (meta->authored & PropMeta::kElementSize)
          ? meta->elementSize : 1;
      const size_t group_size = authored_size > 0 ? static_cast<size_t>(authored_size) : 1;
      const auto valid_width = [](float width) {
        return std::isfinite(width) && width >= 0.0f;
      };
      const auto valid_group = [&](int32_t index) {
        if (index < 0 || static_cast<size_t>(index) >= widths.size() / group_size)
          return false;
        const auto first = widths.cbegin() + static_cast<size_t>(index) * group_size;
        return std::all_of(first, first + group_size, valid_width);
      };
      if (!GetPoint3ArrayLen(p, "points", &points) ||
          !GetFloatArrayProperty(p, have_primvar ? "primvars:widths" : "widths", &widths) ||
          (indexed && !GetIntArrayProperty(p, "primvars:widths:indices", &selectors)) ||
          points == 0 ||
          (indexed ? authored_size <= 0 || points % group_size != 0 ||
                         selectors.size() != points / group_size
                   : widths.size() != points)) {
        error("physics.collider.points", "Points collider needs nonempty matching widths and positions");
      } else if (indexed ? !std::all_of(selectors.begin(), selectors.end(), valid_group)
                         : !std::all_of(widths.begin(), widths.end(), valid_width)) {
        error("physics.collider.points",
              "Points collider widths must resolve to finite, non-negative diameters");
      }
    }
    if (registry.InheritsFrom(p.type_name(), "PhysicsJoint")) {
      // usdPhysicsValidators:PhysicsJointChecker.JointNoEnabledRigidBody: at least one
      // of the first body targets must be, or sit below, an enabled rigid body.
      {
        bool enabled_body = false, undecidable = false;
        for (const char* rel : {"physics:body0", "physics:body1"}) {
          const auto* targets = p.relationship(rel);
          if (!targets || targets->empty()) continue;
          const std::string target = targets->front().str();
          // An uncomposed layer may supply the target (or its body) through an arc.
          if (UnderCompositionArc(layer, target)) { undecidable = true; continue; }
          // Like OpenUSD, a target with no prim has no body, whatever lies above
          // it. (A typeless `over` is a prim: the search starts there.)
          if (!layer.prim_at_path(target)) continue;
          for (std::string path = target; path != "/" && !path.empty(); path = Parent(path)) {
            const auto* candidate = layer.prim_at_path(path);
            if (candidate && Api(*candidate, "PhysicsRigidBodyAPI") &&
                Boolean(*candidate, "physics:rigidBodyEnabled", true)) {
              enabled_body = true;
              break;
            }
            if (candidate && HasArcs(*candidate)) undecidable = true;
          }
        }
        if (!enabled_body && !undecidable)
          error("physics.joint.noEnabledRigidBody",
                "Joint must have at least one body relationship pointing to a prim with an enabled RigidBodyAPI");
      }
      for (const char* rel : {"physics:body0", "physics:body1"}) {
        const auto* targets = p.relationship(rel);
        if (!targets) continue;
        if (targets->size() > 1)
          error("physics.joint.bodyCount", "Joint body relationship must have at most one target");
        // The OpenUSD physics importer looks up the authored target as a prim.
        // A forwarding relationship is not a direct body endpoint.
        for (const auto& target : *targets) {
          const auto* target_prim = layer.prim_at_path(target.str());
          // An `over` with no type never defines a prim: the composed stage has
          // no prim there, so the target is as unresolved as a missing path.
          const bool undefined = target_prim && target_prim->specifier() == PrimSpecifier::Over &&
                                 target_prim->type_name().empty();
          if (!target_prim || undefined) {
            // On an uncomposed layer the target may be introduced by an arc
            // (reference, payload, inherit, specialize, variant) on an ancestor:
            // composition decides, so report only when no ancestor can supply it.
            if (UnderCompositionArc(layer, target.str())) continue;
            error("physics.joint.bodyTarget", std::string("Joint body target does not resolve to a ") +
                                                   (undefined ? "defined prim (only an `over`): " : "prim: ") +
                                                   target.str());
          } else if (!registry.InheritsFrom(target_prim->type_name(), "Xformable")) {
            error("physics.joint.bodyTarget", "Joint body target must be Xformable: " + target.str());
          }
        }
      }
    }
  }
}
 }
