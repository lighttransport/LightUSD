# Tydra Lean-generated vectors

`tydra-vectors.inc` is **GENERATED** by `verif/lean/tydra/GenVectors.lean`
via the `tydra-gen` executable. Do not edit by hand.

Regenerate:

```sh
cd verif/lean/tydra
~/.elan/bin/lake build tydra-gen
./.lake/build/bin/tydra-gen > ../../../tests/tydra/generated/lean/tydra-vectors.inc
```

Vectors: primvar parse/expected counts, `TriangulateFan`, transform
point/determinant, material-subset remap, skin normalize/reduce, dedup, morph dense/sparse, ray/triangle, corner tangent, sanitize-topology,
normals, Lengyel tangents, BVH/HostScene parity, normal fallback.

Replayed by `tests/tydra/test_tydra_lean_vectors.cc`
(`core_tydra_lean_vectors`). Reflected by `src/tydra/lean-reflection.hh`
(`core_tydra_lean_reflection`).
