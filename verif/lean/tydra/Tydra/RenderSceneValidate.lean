/- Pure RenderScene index/linkage invariants.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def indexInRange (index count : Nat) : Bool := index < count

theorem indexInRange_zero_one : indexInRange 0 1 = true := by decide
theorem indexInRange_one_one : indexInRange 1 1 = false := by decide
theorem indexInRange_missing : indexInRange 9 1 = false := by decide

/-- A root node must resolve into the node array. -/
def rootResolves (root nodeCount : Nat) : Bool := indexInRange root nodeCount

theorem rootResolves_zero_one : rootResolves 0 1 = true := by decide
theorem rootResolves_one_one : rootResolves 1 1 = false := by decide

#print axioms indexInRange_zero_one
#print axioms indexInRange_one_one
#print axioms indexInRange_missing
#print axioms rootResolves_zero_one
#print axioms rootResolves_one_one

end Tydra
