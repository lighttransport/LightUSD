/- Pure Lengyel tangent frame model scaffolding.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- Degenerate tangent direction falls back to +X. -/
def tangentFallback : Float × Float × Float := (1.0, 0.0, 0.0)

theorem tangentFallback_eq : tangentFallback = (1.0, 0.0, 0.0) := by rfl

/-- Handedness is ±1; the C++ frame stores it in `.w`. -/
def handednessSign (dotNB : Float) : Float :=
  if dotNB < 0.0 then -1.0 else 1.0

theorem handedness_negative : handednessSign (-1.0) = -1.0 := by rfl
theorem handedness_nonnegative : handednessSign 0.0 = 1.0 := by rfl

#print axioms tangentFallback_eq
#print axioms handedness_negative
#print axioms handedness_nonnegative

end Tydra
