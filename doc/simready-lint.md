# Sim-readiness lint (`simready-lint`)

`usd-validation` (and `lusdchecker`) answer "is this valid USD Physics?". The sim-readiness lint answers the next
question: "can a physics engine run this robot without surprises?" It reads the composed stage, never simulates, and
reports findings under stable `simready.*` rule ids with a severity (`error`, `warning`, `info`), a prim path and a
0-100 score.

```
simready-lint ROBOT.usd[a|c|z] [--json] [--max-per-rule N] [--fail-under SCORE] [--strict]
```

Exit status: 0 clean, 1 errors (or score below `--fail-under`, or any warning with `--strict`), 2 usage, 3 load error.
The same lint runs inside the MCP server: `physics_validate` with `simready: true` adds a `simready` object (score,
counts and the most severe issues first) for the session stage. The C++ entry point is
`tydra::LintSimReady` in `src/tydra/simready-lint.hh`.

## Rules

| Rule | Severity | What it flags |
|------|----------|---------------|
| `simready.stage.upAxis` | warning | `upAxis` not authored |
| `simready.stage.metersPerUnit` | warning / info | not authored (warning); not 1.0 (info: SI engines expect meters) |
| `simready.stage.kilogramsPerUnit` | info | not authored, or not 1.0 |
| `simready.scene.missing` | error / info | rigid bodies but no `PhysicsScene` (error); more than one scene (info) |
| `simready.body.noCollider` | warning / info | dynamic body without a collider and without mass (warning); with authored mass it is a virtual link (info) |
| `simready.mass.invalid` | error | `physics:mass` negative or not finite |
| `simready.mass.missing` | warning | dynamic body with no `physics:mass` and no `physics:density` on it or its colliders |
| `simready.mass.density` | warning | mass / collider volume outside 5..30000 kg/m^3 (units, or a collider that does not match the link). Closed meshes and primitives only; open meshes and planes are skipped |
| `simready.mass.ratio` | warning | two bodies on a movable joint differ in mass by more than 1000x (ill-conditioned articulation). Fixed joints merge their bodies and are skipped |
| `simready.inertia.invalid` | error | `diagonalInertia` has a non-positive moment or breaks the triangle inequality (`Ixx + Iyy >= Izz` and permutations) |
| `simready.inertia.missing` | warning | mass authored without `diagonalInertia`: the inertia comes from collider shapes, which other engines and exporters cannot reproduce |
| `simready.joint.bodies` | error / warning | no `physics:body1`, a target that is not a rigid body, body0 == body1 (errors); a body0 that is not a rigid body, treated as the world (warning) |
| `simready.joint.limits` | error / warning / info | lower > upper (error); one side only, or an unlimited prismatic joint (warning); an unlimited revolute joint (info, it is continuous) |
| `simready.drive.gains` | error / warning | a `PhysicsDriveAPI` with zero stiffness and damping (applies no force), or a negative gain |
| `simready.control.none` | warning | movable joints but no drive and no `MjcActuator` anywhere |
| `simready.articulation.root` | error / warning / info | a movable joint tree without `PhysicsArticulationRootAPI` (warning); more than one root covering it (error); a root covering nothing (info) |
| `simready.articulation.loop` | warning | a joint closing a kinematic loop (reduced-coordinate articulations cannot contain loops; use a constraint). Joints that implement MJCF `connect`/`weld` equalities are exempt |
| `simready.collision.dynamicMesh` | warning | a triangle-mesh collider (`approximation` `none` or `meshSimplification`) on a dynamic body |
| `simready.collision.heavyMesh` | warning | a triangle-mesh collider over 5000 triangles |
| `simready.collision.scale` | warning / info | a sphere, capsule or cylinder with a non-uniform world scale (warning: one radius cannot express it); a mirrored scale on any collider (info) |
| `simready.collision.adjacent` | warning | jointed bodies whose colliders overlap, whose joint explicitly enables collision (`physics:collisionEnabled = true`) and that no `physics:filteredPairs` excludes |
| `simready.material.default` | info | colliders without a physics material binding (engine default friction) |

`UsdPhysicsJoint.physics:collisionEnabled` falls back to false, so jointed bodies do not collide unless a joint says so;
that is why `simready.collision.adjacent` only fires for an explicit `true`.

`simready.mass.missing` and `simready.inertia.missing` are fixed by [`usd-mass-props`](mass-properties.md), which
computes the values from the collider shapes and writes them as an override layer.

## Score

Per rule, `weight x count` capped: errors 20 each (at most 40 per rule), warnings 4 (at most 12), infos 0.5 (at most 2).
The score is 100 minus the sum, floored at 0. The caps keep a long robot with one repeated finding from scoring 0 and
make the score comparable across robots of different size. Use `--fail-under` to gate a pipeline on it.

## Verification

- `tests/core/test_simready_lint.cc` (`core_test_simready_lint`): a clean two-link robot has no errors or warnings, and
  one planted defect per rule reports exactly that rule (and the same stage without the defect does not).
- `tests/simready-lint-corpus.py` (`tool-menagerie-simready-lint`, skipped without `-DLIGHTUSD_MENAGERIE_DIR`): converts
  the Menagerie scenes and requires no errors and a score floor. The full dataset (72 scenes, newton profile) gives a
  mean score of 96, 59 scenes at 90 or more and no errors. What remains is real: bodies without any mass source
  (`franka_fr3` base), colliders that are far smaller than their link's mass implies (`unitree_g1` pelvis, a 1 kg table
  with a 0.6 m^3 collider), and a one-sided joint limit.
- The lint ran against the importer's output while it was being written; rules that fired on legitimate MJCF
  conventions were narrowed (virtual links, box and mesh scale, fixed-joint mass ratios, convex mesh weight).

## Limits

Mesh volume assumes a closed, consistently wound surface; open meshes are skipped rather than guessed. Collider
overlap uses axis-aligned bounds of the collider shapes, so a diagonal link can be reported when its boxes touch but
the shapes do not. The lint reads authored values: engine-specific fallbacks (PhysX default density, MuJoCo's
geom-derived inertia) are described in messages, not simulated.

## Affordance rules (opt-in)

`simready-lint --affordances` (`SimReadyOptions::check_affordances`) adds `simready.affordance.invalid` (findings of the
affordance validator, see [affordance.md](affordance.md)) and `simready.affordance.missing` (info: a dynamic body with a
collider and mass at or below `max_graspable_mass`, 2 kg by default, that carries no `grasp` affordance).
