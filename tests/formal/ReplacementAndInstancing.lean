-- SPDX-License-Identifier: Apache-2.0
import Std

namespace LightUSD

-- Each candidate names a directory entry. Occupied includes dangling links.
def acquire (occupied : Nat → Bool) : List Nat → Option Nat
  | [] => none
  | p :: ps => if occupied p then acquire occupied ps else some p

theorem exclusive (occupied : Nat → Bool) (ps : List Nat) (p : Nat)
    (h : acquire occupied ps = some p) : occupied p = false := by
  induction ps with
  | nil => contradiction
  | cons q qs ih =>
    cases e : occupied q <;> simp [acquire, e] at h
    · exact h ▸ e
    · exact ih h

-- Contents are opaque. Only a staged write and successful close/rename publish.
def publish {α : Type} (old new : α) (stage : Option Nat) (ok : Bool) :=
  match stage with
  | none => old
  | some _ => if ok then new else old

theorem preserved {α : Type} (old new : α) (stage : Option Nat) (ok : Bool)
    (h : stage = none ∨ ok = false) : publish old new stage ok = old := by
  rcases h with rfl | rfl
  · rfl
  · cases stage <;> rfl

def reserveRun (used run cap : Nat) := used + min run (cap - used)

theorem drawBudget (resident limit stride used run : Nat)
    (fit : resident ≤ limit) (prior : used ≤ (limit - resident) / stride) :
    resident + reserveRun used run ((limit - resident) / stride) * stride ≤ limit := by
  have bound : reserveRun used run ((limit - resident) / stride) ≤
      (limit - resident) / stride := by unfold reserveRun; omega
  have := Nat.le_trans (Nat.mul_le_mul_right stride bound)
    (Nat.div_mul_le_self (limit - resident) stride)
  omega

-- Counts are scalar entries of the five 32-bit buffers.
def charge (p n t i j : Nat) (mirror : Bool) :=
  4 * (p + n + t + if mirror then i + j else 0)

theorem mirroredFits (resident limit p n t i j : Nat)
    (ok : resident + charge p n t i j true ≤ limit) :
    resident + charge p n t i j false + 4*i + 4*j ≤ limit := by
  simp [charge] at *
  omega

-- Structured key before formatting as a resource path.
def key (source owner : String) (outer placement : Nat) :=
  (source, owner, outer, placement)

theorem distinct (s a b : String) (i j p q : Nat) (h : a ≠ b ∨ p ≠ q) :
    key s a i p ≠ key s b j q := by
  simp [key]
  grind

-- Abstract matrices by their 16 scalar values.
abbrev Table := List Nat × List (List Nat)
def send (related : Bool) (a b : Table) := related || decide (a ≠ b)

theorem propagate (r : Bool) (a b : Table)
    (h : a.1 ≠ b.1 ∨ a.2 ≠ b.2) : send r a b = true := by
  have diff : a ≠ b := by intro e; subst b; simp at h
  simp [send, diff]

-- Distances measured in units of TP_EPSILON. Direction is already B-to-A.
def contact {α : Type} (distance : Nat) (normalized fallback : α) :=
  if distance > 1 then normalized else fallback

theorem reliable {α : Type} (d : Nat) (n f : α) (h : 1 < d) :
    contact d n f = n := by simp [contact, h]

example : contact 50 (-1 : Int) 0 = -1 := by decide

end LightUSD
