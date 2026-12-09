# Mass properties from collider shapes (`usd-mass-props`)

Closes the gaps the [sim-readiness lint](simready-lint.md) reports as `simready.mass.missing` and
`simready.inertia.missing`: for every `PhysicsRigidBodyAPI` body it integrates the collider shapes, combines them with
the parallel-axis theorem, diagonalizes the inertia tensor, and writes `physics:mass`, `physics:centerOfMass`,
`physics:diagonalInertia` and `physics:principalAxes` as an override layer.

```
usd-mass-props ROBOT.usd[a|c|z] [-o mass.usda] [--json] [--density KG_M3] [--overwrite] [--all-shapes]
```

`-o` writes a layer of `over` prims (with `PhysicsMassAPI` applied) to sublayer on top of the asset. `--json` prints every
body with mass, volume, center of mass, principal moments, principal axes and which attributes the layer writes. The C++
entry point is `tydra::ComputeMassProperties` (`src/tydra/mass-properties.hh`).

## What is computed

- Sphere, cube, capsule and cylinder (any axis, any scale including non-uniform) are integrated in closed form.
- A mesh is integrated exactly as signed tetrahedra against the origin, so it needs no convexity, only a closed
  surface. An open mesh still gets values but the body is flagged `approximate` (the integral then depends on the
  reference point) and a warning names the mesh.
- Density per shape: authored `physics:mass` on the shape (density = mass / volume), else `physics:density` on the shape,
  else `physics:density` on the body, else `--density` (default 1000). A shape density of 0 means the shape carries no
  mass; the MJCF importer authors it that way for MJCF geoms with `density="0"`, which is how Menagerie marks visual
  geoms.
- Only enabled `PhysicsCollisionAPI` shapes count: `physics:collisionEnabled = false` removes a shape, and a body with
  `physics:rigidBodyEnabled = false` gets no mass properties, its colliders going to the nearest enabled body above
  (UsdPhysics 26.11). `--all-shapes` counts every shape under the body, which is what
  MuJoCo does when it computes inertia from geoms.

Values already authored on a body are kept. A body with mass and inertia is skipped; one with only a mass keeps that mass
and gets the inertia of the same distribution scaled to it; a body with an authored `physics:centerOfMass` keeps it and
the inertia is taken about that point. `--overwrite` recomputes everything.

Plane shapes and bodies without a usable shape are skipped. The tool reads authored values and never simulates.

## Verification

- `tests/core/test_mass_properties.cc` (`core_test_mass_properties`): closed forms for the cube, sphere, cylinder and
  capsule; a mesh equal to the same cube; the parallel-axis theorem for two cubes; a non-uniform scale; authored
  mass / density handling; the override layer parses.
- `tests/mass-properties-mujoco.py` (`tool-mass-properties`, skipped without the Menagerie checkout and the MuJoCo
  wheel): converts each scene, exports it with `usd-to-mjcf`, removes the `<inertial>` of every body that has a
  mass-bearing geom, lets MuJoCo recompute mass, center of mass and principal moments from the geoms, and compares them
  with this tool. All 72 Menagerie scenes (570 bodies) agree to a relative error of 2e-5, mass, center of mass and
  sorted principal moments.

The oracle is MuJoCo's `inertia="exact"` mesh mode. MuJoCo's default mode (`legacy`) and `convex` weigh a collision
mesh differently (the Menagerie `unitree_g1` pelvis collider is 1.65 kg legacy, 1.31 kg convex, 0.082 kg exact, which
is the true volume), so a model that relies on MuJoCo computing a mesh's mass in the default mode will not match the
physically integrated value. Meshes that MuJoCo rejects in exact mode (open surfaces) and bodies that carry only such
meshes are excluded from the comparison.

The importer marks non-colliding MJCF meshes `inertia="shell"` when exporting; in the oracle those geoms are made
massless, because they are not USD colliders.

## Instancing

Instanced geometry counts for every instance. A body *below* a native instance is reported and skipped: OpenUSD ignores
opinions authored there, so no override can give it mass properties.
