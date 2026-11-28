/- Pure blend-shape offset remap model (sparse slot resolution).
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def sparseSlot : List Nat → Nat → Option Nat
  | [], _ => none
  | x :: xs, p => if x = p then some 0 else (sparseSlot xs p).map (· + 1)

theorem sparseSlot_nil (p : Nat) : sparseSlot [] p = none := by rfl
theorem sparseSlot_head (x p : Nat) (h : x = p) : sparseSlot (x :: []) p = some 0 := by
  simp [sparseSlot, h]
theorem sparseSlot_miss (x p : Nat) (h : x ≠ p) : sparseSlot [x] p = none := by
  simp [sparseSlot, h]

/-- Dense remap emits one element per requested unique point. -/
def denseElementCount (uniquePoints : Nat) : Nat := uniquePoints

theorem denseElementCount_zero : denseElementCount 0 = 0 := by rfl
theorem denseElementCount_two : denseElementCount 2 = 2 := by rfl

#print axioms sparseSlot_nil
#print axioms sparseSlot_head
#print axioms sparseSlot_miss
#print axioms denseElementCount_zero
#print axioms denseElementCount_two

end Tydra
