/- Pure corner-dedup bucket policy model.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- A point bucket accepts a new candidate while below its cap. -/
def bucketAccept (size cap : Nat) : Bool := size < cap

theorem bucketAccept_zero : bucketAccept 0 16 = true := by decide
theorem bucketAccept_full : bucketAccept 16 16 = false := by decide
theorem bucketAccept_over : bucketAccept 17 16 = false := by decide

/-- First-seen corner wins: the unique->source table is strictly increasing. -/
def StrictlyIncreasing : List Nat → Prop
  | [] => True
  | [_] => True
  | a :: b :: rest => a < b ∧ StrictlyIncreasing (b :: rest)

theorem strictlyIncreasing_single (a : Nat) : StrictlyIncreasing [a] := by
  simp [StrictlyIncreasing]

theorem strictlyIncreasing_pair (a b : Nat) (h : a < b) :
    StrictlyIncreasing [a, b] := by
  simp [StrictlyIncreasing, h]

#print axioms bucketAccept_zero
#print axioms bucketAccept_full
#print axioms bucketAccept_over
#print axioms strictlyIncreasing_single
#print axioms strictlyIncreasing_pair

end Tydra
