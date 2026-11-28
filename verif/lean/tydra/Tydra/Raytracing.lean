/- Pure ray/BVH parity model scaffolding.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- Möller–Trumbore hit must be strictly inside the ray interval. -/
def hitRange (tmin tmax t : Float) : Bool := decide (tmin < t ∧ t < tmax)

theorem hitRange_inside : hitRange 0.0 2.0 1.0 = true := by decide
theorem hitRange_at_min : hitRange 0.0 2.0 0.0 = false := by decide
theorem hitRange_at_max : hitRange 0.0 2.0 2.0 = false := by decide

/-- Double-sided accepts either determinant sign; front-only only positive. -/
def acceptDet (doubleSided : Bool) (det : Float) : Bool :=
  if doubleSided then decide (det ≠ 0.0) else decide (det > 0.0)

theorem acceptDet_front_positive : acceptDet false 1.0 = true := by decide
theorem acceptDet_front_negative : acceptDet false (-1.0) = false := by decide
theorem acceptDet_double_negative : acceptDet true (-1.0) = true := by decide

#print axioms hitRange_inside
#print axioms hitRange_at_min
#print axioms hitRange_at_max
#print axioms acceptDet_front_positive
#print axioms acceptDet_front_negative
#print axioms acceptDet_double_negative

end Tydra
