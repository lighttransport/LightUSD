/- Rational-valued normalization and interpolation identities.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

structure QuatR where
  w : Rat
  x : Rat
  y : Rat
  z : Rat

def dotR (a b : QuatR) : Rat :=
  a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z

/-- Rational normalization identity: dividing a squared norm by the same
    nonzero value gives 1 (the division form of unit normalization). -/
theorem rat_norm_unit (q : QuatR) (r : Rat) (hr : r ≠ 0)
    (h : dotR q q = r) : dotR q q / r = 1 := by
  rw [h, Rat.div_def, Rat.mul_inv_cancel r hr]

/-- Linear interpolation over rationals, written as `a + t*(b-a)` so that
    endpoint identities are exact. -/
def lerpR (a b t : Rat) : Rat := a + t * (b - a)

theorem lerpR_zero (a b : Rat) : lerpR a b 0 = a := by
  simp [lerpR, Rat.add_zero]

theorem lerpR_one (a b : Rat) : lerpR a b 1 = b := by
  simp only [lerpR, Rat.one_mul, Rat.sub_eq_add_neg]
  calc
    a + (b + -a) = (a + -a) + b := by ac_rfl
    _ = b := by rw [Rat.add_neg_cancel, Rat.zero_add]

#print axioms rat_norm_unit
#print axioms lerpR_zero
#print axioms lerpR_one

end Tydra
