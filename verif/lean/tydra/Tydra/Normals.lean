/- Pure normals model scaffolding for `lightusd::tydra::kernel::ComputeVertexNormals`.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def safeIndex (n i : Nat) : Option Nat :=
  if i < n then some i else none

/-- Out-of-range triangle corners are skipped by the C++ accumulator. -/
theorem safeIndex_oob (n i : Nat) (h : ¬ i < n) : safeIndex n i = none := by
  simp [safeIndex, h]

theorem safeIndex_in (n i : Nat) (h : i < n) : safeIndex n i = some i := by
  simp [safeIndex, h]

/-- Zero-length accumulated normal falls back to +Y. -/
def normalFallback : Float × Float × Float := (0.0, 1.0, 0.0)

theorem normalFallback_eq : normalFallback = (0.0, 1.0, 0.0) := by rfl

#print axioms safeIndex_oob
#print axioms safeIndex_in
#print axioms normalFallback_eq

end Tydra
