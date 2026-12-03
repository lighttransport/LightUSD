# usd-randomize: domain randomization layers

`usd-randomize` draws seeded multiplicative factors for authored physics parameters and writes one compact override
layer per sample, plus a CSV parameter matrix for vectorized simulators.

```
usd-randomize robot.usda -o out/rand --seed 3 --count 64 \
    --mass 0.8:1.2 --friction 0.7:1.3 --damping 0.5:2 --stiffness 0.9:1.1 --gravity 0.95:1.05 [--log]
```

Output: `out/rand_0000.usda` ... (sublayer each over the asset: `subLayers = [@out/rand_0007.usda@, @robot.usda@]`) and
`out/rand.csv` (header rows: prim path, attribute, base value; then one row per sample with the absolute values).

| Option | Scales |
| --- | --- |
| `--mass` | `physics:mass`, `physics:density` and `physics:diagonalInertia` of one prim share one factor |
| `--friction` | `physics:dynamicFriction` and `staticFriction` of one material share one factor |
| `--restitution` | `physics:restitution`, clamped to [0, 1] |
| `--damping` `--stiffness` `--force` | `drive:<axis>:physics:damping` / `stiffness` / `maxForce` of every `PhysicsDriveAPI` |
| `--gravity` | `physics:gravityMagnitude` of the PhysicsScene |

Guarantees (tested in `tests/core/test_domain_randomize.cc`):

- Deterministic: each factor is a hash of (seed, sample, prim path, parameter group), so the layers are identical across
  platforms and runs, and adding an unrelated prim does not move the other draws.
- Only authored, non-zero values are touched; nothing is invented and a zero stays unset.
- Re-reading a layer through a composed stage reproduces the CSV values.

Library entry point: `tydra::RandomizePhysics` (`src/tydra/domain-randomize.hh`) returns the same matrix and layer
texts, so a binding can hand `values` to NumPy without touching the files. Not covered yet: lighting and texture
randomization, and the NumPy binding itself.
