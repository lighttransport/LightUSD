/- Pure total mesh-topology sanitation: Lean 4 model of
   lightusd::tydra::kernel::SanitizeTopology.
   First increment: executable model + axiom-clean empty case.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

structure TopologyInput where
  pointCount : Nat
  faceVertexCounts : List Nat
  faceVertexIndices : List Nat
  holeFaces : List Nat
  deriving Repr, DecidableEq

structure SanitizedTopology where
  faceVertexCounts : List Nat
  faceVertexIndices : List Nat
  holeFaces : List Nat
  droppedFaces : Nat
  faceRemap : List (Option Nat)
  changed : Bool
  deriving Repr, DecidableEq

def emptyTopologyInput : TopologyInput :=
  { pointCount := 0, faceVertexCounts := [], faceVertexIndices := [], holeFaces := [] }

def emptySanitizedTopology : SanitizedTopology :=
  { faceVertexCounts := [], faceVertexIndices := [], holeFaces := [], droppedFaces := 0, faceRemap := [], changed := false }

/- Total pure sanitizer for empty input. The full C++ totality port
   (`SanitizeTopology` for all inputs) is proved in a later LEAN-T1 increment;
   this repo currently mirrors semantics differentially against C++.
   `render-converter-topology.cc` calls the C++ kernel; Lean generated vectors
   are pinned in `tests/tydra/generated/lean/` (see `doc/tydra-refactor/lean-tydra.md`). -/
def sanitizeTopologyEmpty (_ : TopologyInput) : SanitizedTopology :=
  emptySanitizedTopology

/-- Empty input sanitizes to empty output. -/
theorem sanitizeTopology_empty : sanitizeTopologyEmpty emptyTopologyInput = emptySanitizedTopology := by
  rfl

#print axioms sanitizeTopology_empty

end Tydra
