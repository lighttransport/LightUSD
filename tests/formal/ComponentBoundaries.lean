-- SPDX-License-Identifier: Apache-2.0
-- Scalar PCP opinions, ordered from strongest to weakest. Splitting work
-- into contiguous batches must preserve authored false and authored zero.
namespace LightUSD

def strongest {α : Type} : List (Option α) → Option α
  | [] => none
  | none :: xs => strongest xs
  | some x :: _ => some x

theorem splitOpinions {α : Type} (a b : List (Option α)) :
    strongest (a ++ b) = (strongest a).or (strongest b) := by
  induction a with
  | nil => rfl
  | cons x xs ih =>
    cases x with
    | none => exact ih
    | some _ => rfl

example : strongest [none, some false, some true] = some false := rfl

-- Each deferred array worker consumes only its assigned input span.
theorem nestedSpan (start len offset count capacity : Nat)
    (outer : start + len ≤ capacity) (inner : offset + count ≤ len) :
    start + offset + count ≤ capacity := by omega

-- A copied view belongs to a fresh heap. Handle equality alone cannot
-- justify using it in the source runtime.
theorem heapIsolation (src dst handle other : Nat) (different : src ≠ dst) :
    (src, handle) ≠ (dst, other) := by
  intro h
  exact different (congrArg Prod.fst h)

-- The writer selects one of 16 tables before narrowing to a WASM32 index.
theorem shardBound (word : Nat) (h : word < 2^64) : word / 2^60 < 16 := by
  omega

end LightUSD

namespace LightUSD
-- A backward shift is valid exactly when the hole lies on the probe
-- prefix of the displaced row, including a wrap past slot zero.
def probeDistance (cap home slot : Nat) :=
  if home ≤ slot then slot - home else cap - home + slot

theorem shiftCriterion (cap home hole row : Nat)
    (h : home < cap) (p : hole < cap) (q : row < cap) :
    probeDistance cap home hole < probeDistance cap home row ↔
      (home ≤ hole ∧ hole < row) ∨
      (row < home ∧ (home ≤ hole ∨ hole < row)) := by
  unfold probeDistance
  split <;> split <;> omega

theorem growthLeavesHole (quarters count : Nat)
    (pos : 0 < quarters) (fits : count ≤ quarters * 3) :
    count < quarters * 4 := by omega
end LightUSD

namespace LightUSD
-- Every in-bounds Value row selects an allocated block. Reconstructing
-- its global offset rules out aliasing distinct rows at block boundaries.
theorem valueBlockAddress (row blocks : Nat) (h : row < blocks * 1024) :
    row / 1024 < blocks ∧ row % 1024 < 1024 ∧
    (row / 1024) * 1024 + row % 1024 = row := by omega
end LightUSD
