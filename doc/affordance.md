# Affordance annotations

Grasp poses, handles and articulated-part roles authored on prims as multi-apply `LusdAffordanceAPI:<name>` instances.
Engine-neutral; the MJCF exporter turns grasp and handle poses into hidden sites so MuJoCo planners can use them.

| Attribute (`affordance:<name>:`) | Type | Meaning |
| --- | --- | --- |
| `type` | token | `grasp`, `handle`, `push`, `open`, `press`, `support` (required) |
| `pose` | matrix4d | frame in the prim's local space: origin = grasp center, +Z = approach direction, +X = closing axis |
| `width` | float | span between the closing surfaces along +X, meters (required for `grasp`) |
| `approachDistance` | float | standoff the gripper starts from along -Z (default 0.1) |
| `quality` | float | 0..1 |
| `joint` | rel | revolute or prismatic joint the affordance operates (required for `open`, `press`) |
| `label` | token | human readable name |

The pose is in the prim's frame, so it follows the part when the body moves.

## Tool

```
usd-affordance list STAGE [--json]
usd-affordance validate STAGE [--json] [--no-geometry] [--time T]     # exit 1 on errors
usd-affordance add STAGE SPEC.json -o over.usda                        # override layer to sublayer over the asset
```

SPEC.json: `{"affordances":[{"prim":"/World/mug","name":"handle","type":"grasp","translate":[0,0,0],"rotate":[1,0,0,0],
"width":0.03,"quality":0.9,"approachDistance":0.1,"joint":"/World/hinge","label":"mug handle"}]}` (rotate = quaternion w x y z).

## Validation rules

| Rule | Severity | Meaning |
| --- | --- | --- |
| `affordance.type` | error | unknown type |
| `affordance.pose` | error | missing, non-finite, not orthonormal or left-handed |
| `affordance.width` | error / warning | grasp without a positive width / non-positive width elsewhere |
| `affordance.joint` | error | joint is not a revolute/prismatic joint, or `open`/`press` has none |
| `affordance.quality` | warning | outside [0, 1] |
| `affordance.approach` | warning | the ray from the standoff point along +Z does not reach the owning body |
| `affordance.span` | warning | the part's thickness along the closing axis differs from `width` by more than 10% |

The last two are geometric checks with the `usd-sensors` ray caster (grasp and handle only): the closing rays start
outside the part on both sides and the first surface of the owning body decides the span.

## Integrations

- `simready-lint --affordances`: `simready.affordance.invalid` (validation findings) and `simready.affordance.missing`
  (light dynamic bodies with no grasp).
- `usd-sensors camera` writes `_affordance.pgm` (id of the prim or ancestor carrying affordances) and the legend.
- `usd-to-mjcf` writes each grasp / handle as `<site name="aff_<prim>_<name>" group="4">` on the owning body.
- MCP `physics_validate` with `affordances: true`.

Tested in `tests/core/test_affordance.cc`.
