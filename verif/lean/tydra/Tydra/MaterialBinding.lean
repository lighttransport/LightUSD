/- Pure material subset remap (face -> triangle space) model.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

structure Subset where
  start : Nat
  count : Nat
  material : Nat
  deriving Repr, DecidableEq

/-- Triangle count for a face range through a monotonic prefix table. -/
def remapCount (offsets : List Nat) (start count : Nat) : Nat :=
  let nfaces := if offsets.length == 0 then 0 else offsets.length - 1
  let s := min start nfaces
  let e := min (start + count) nfaces
  (offsets.getD e 0) - (offsets.getD s 0)

theorem remapCount_single : remapCount [0,2,5] 0 1 = 2 := by decide
theorem remapCount_span : remapCount [0,2,5] 0 2 = 5 := by decide
theorem remapCount_hole : remapCount [0,2,2,4] 1 1 = 0 := by decide
theorem remapCount_empty : remapCount [] 0 1 = 0 := by decide

#print axioms remapCount_single
#print axioms remapCount_span
#print axioms remapCount_hole
#print axioms remapCount_empty

end Tydra
