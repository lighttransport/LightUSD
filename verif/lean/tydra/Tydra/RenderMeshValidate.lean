/- Pure RenderMesh topology invariants.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def cornerCount (counts : List Nat) : Nat := counts.foldl (· + ·) 0

theorem cornerCount_nil : cornerCount [] = 0 := by rfl
theorem cornerCount_tri : cornerCount [3] = 3 := by rfl
theorem cornerCount_mixed : cornerCount [3, 4, 5] = 12 := by rfl

def offsetsMonotonic : List Nat → Bool
  | [] => true
  | [_] => true
  | a :: b :: rest => decide (a ≤ b) && offsetsMonotonic (b :: rest)

theorem offsetsMonotonic_ok : offsetsMonotonic [0, 1, 3] = true := by decide
theorem offsetsMonotonic_bad : offsetsMonotonic [0, 2, 1] = false := by decide

theorem offsetsMonotonic_single (n : Nat) : offsetsMonotonic [n] = true := by rfl

#print axioms cornerCount_nil
#print axioms cornerCount_tri
#print axioms cornerCount_mixed
#print axioms offsetsMonotonic_ok
#print axioms offsetsMonotonic_bad
#print axioms offsetsMonotonic_single

end Tydra
