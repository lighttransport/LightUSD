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

namespace LightUSD
-- A positive list fits either the remaining space or a fresh block.
-- Larger lists take the dedicated allocation path.
theorem specSpanFits (used len : Nat) (h : used ≤ 32) (n : len ≤ 32) :
    let start := if len ≤ 32 - used then used else 0
    start + len ≤ 32 ∧ (start = used ∨ start = 0) := by
  dsimp
  split <;> omega

-- Model ordinary sources eligible for sealing. An absent opinion cannot
-- win. Authored zero and false remain in their original strength order.
theorem sealOpinions {α : Type} (xs : List (Option α)) :
    strongest (xs.filter Option.isSome) = strongest xs := by
  induction xs with
  | nil => rfl
  | cons x xs ih =>
    cases x with
    | none => exact ih
    | some _ => rfl

theorem fillUseExclusive (visits : Nat) :
    min visits 2 = 1 ↔ visits = 1 := by omega
end LightUSD

namespace LightUSD
-- USDC worker replay visits runs in wire order, including explicit items.
def crateRuns (h : Nat) :=
  [2, 4, 32, 64, 8, 16].map fun bit => h / bit % 2 == 1

theorem crateEditRuns (add pre post del ord : Bool) :
    crateRuns (4 * add.toNat + 32 * pre.toNat + 64 * post.toNat +
               8 * del.toNat + 16 * ord.toNat) =
    [false, add, pre, post, del, ord] := by
  cases add <;> cases pre <;> cases post <;> cases del <;> cases ord <;> rfl

theorem crateExplicitRuns (items : Bool) :
    crateRuns (1 + 2 * items.toNat) =
    [items, false, false, false, false, false] := by
  cases items <;> rfl
end LightUSD

namespace LightUSD
-- Three reversals exchange the runs without changing order within either.
theorem mergeRotation {α : Type} (left right : List α) :
    (left.reverse ++ right.reverse).reverse = right ++ left := by simp

theorem mergeSplit (a mid b : Nat) (ha : a ≤ mid) (hb : mid ≤ b) :
    let split := a + (b - mid)
    a ≤ split ∧ split ≤ b ∧ b - split = mid - a := by
  dsimp
  omega
end LightUSD

namespace LightUSD
-- Each worker reports (resource failure, decode failure). A failed charge
-- can set both flags. The resource error must win regardless of order.
inductive ReadOutcome where
  | ok | invalid | limit

def readOutcome (rows : List (Bool × Bool)) : ReadOutcome :=
  if rows.any Prod.fst then .limit
  else if rows.any Prod.snd then .invalid else .ok

theorem workerLimitWins (before after : List (Bool × Bool)) (decode : Bool) :
    readOutcome (before ++ (true, decode) :: after) = .limit := by
  simp [readOutcome]
end LightUSD
