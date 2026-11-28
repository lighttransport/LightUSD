import Tydra.TransformAffine

/- Skin weight normalization invariants. No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def clamp (w : Int) : Int := max w 0

theorem clamp_nonneg (w : Int) : 0 ≤ clamp w := by
  exact Int.le_max_right w 0

/-- Zero-sum fallback: first influence = 1, the rest = 0. -/
def zeroSumFallbackWeights (n : Nat) : List Int :=
  1 :: List.replicate (n - 1) 0

theorem zeroSumFallbackWeights_sum (n : Nat) : (zeroSumFallbackWeights n).sum = 1 := by
  cases n with
  | zero => rfl
  | succ k =>
      simp [zeroSumFallbackWeights, List.sum_replicate_int]

/-- Stable top-N reduction keeps at most `target` influences. -/
def reduceTopN (ws : List Int) (target : Nat) : List Int := ws.take target

theorem reduceTopN_length (ws : List Int) (target : Nat) :
    (reduceTopN ws target).length = min target ws.length := by
  simp [reduceTopN, List.length_take]

theorem reduceTopN_target_le_length (ws : List Int) (target : Nat) :
    (reduceTopN ws target).length ≤ target := by
  rw [reduceTopN_length]
  exact Nat.min_le_left _ _

#print axioms clamp_nonneg
#print axioms zeroSumFallbackWeights_sum
#print axioms reduceTopN_length
#print axioms reduceTopN_target_le_length

end Tydra

namespace Tydra

/-- Normalize rational weights by their positive total. -/
def normalizeWeights (ws : List Rat) (total : Rat) : List Rat :=
  ws.map fun w => w * total⁻¹

theorem sum_map_mul_inv (ws : List Rat) (total : Rat) :
    (normalizeWeights ws total).sum = ws.sum * total⁻¹ := by
  induction ws with
  | nil => simp [normalizeWeights]
  | cons w ws ih =>
      simp only [normalizeWeights, List.map_cons, List.sum_cons]
      change w * total⁻¹ + (normalizeWeights ws total).sum =
        (w + ws.sum) * total⁻¹
      rw [ih, Rat.add_mul]

/-- Partition of unity: normalized weights sum to 1 when the total is nonzero. -/
theorem normalizeWeights_sum (ws : List Rat) (h : ws.sum ≠ 0) :
    (normalizeWeights ws ws.sum).sum = 1 := by
  rw [sum_map_mul_inv, Rat.mul_inv_cancel _ h]

#print axioms normalizeWeights_sum

end Tydra

namespace Tydra

/-- Top-N reduction as a prefix of the ranked influence list. -/
def reducePrefix {α : Type} (ws : List α) (target : Nat) : List α := ws.take target

/-- Value-level reduction: the k-th kept influence is exactly the k-th
    ranked influence, for every k below the target. -/
theorem reducePrefix_get? {α : Type} (ws : List α) (target k : Nat)
    (hk : k < target) : (reducePrefix ws target)[k]? = ws[k]? := by
  simp [reducePrefix, hk]

theorem reducePrefix_length {α : Type} (ws : List α) (target : Nat) :
    (reducePrefix ws target).length = min target ws.length := by
  simp [reducePrefix]

/-- Value-level normalized reduction: normalizing the kept prefix keeps the
    per-vertex partition of unity whenever the kept total is nonzero. -/
theorem reducePrefix_normalized_sum (ws : List Rat) (target : Nat)
    (h : (reducePrefix ws target).sum ≠ 0) :
    (normalizeWeights (reducePrefix ws target)
      (reducePrefix ws target).sum).sum = 1 :=
  normalizeWeights_sum _ h

#print axioms reducePrefix_get?
#print axioms reducePrefix_length
#print axioms reducePrefix_normalized_sum

end Tydra

namespace Tydra

/-- Weighted sum of a single scalar contribution. -/
def weightedSum (ws : List Rat) (c : Rat) : Rat :=
  (ws.map fun w => w * c).sum

theorem sum_map_mul (ws : List Rat) (c : Rat) :
    (ws.map fun w => w * c).sum = ws.sum * c := by
  induction ws with
  | nil => simp
  | cons w ws ih =>
      simp only [List.map_cons, List.sum_cons]
      rw [ih, Rat.add_mul]

/-- Blend identity: when the normalized weights are a partition of unity,
    identical joint contributions preserve the vertex value. -/
theorem weightedSum_const (ws : List Rat) (c : Rat) (h : ws.sum = 1) :
    weightedSum ws c = c := by
  simp [weightedSum, sum_map_mul, h]

#print axioms weightedSum_const

end Tydra


namespace Tydra

/-- Integer weighted blend of a 2D point. -/
def blendZ (ws : List Int) (p : Int × Int) : Int × Int :=
  ((ws.map fun w => w * p.1).sum, (ws.map fun w => w * p.2).sum)

theorem int_sum_map_mul (ws : List Int) (c : Int) :
    (ws.map fun w => w * c).sum = ws.sum * c := by
  induction ws with
  | nil => simp
  | cons w ws ih =>
      simp only [List.map_cons, List.sum_cons]
      rw [ih, Int.add_mul]

/-- Unit-weight blend preserves a point. -/
theorem blendZ_identity (ws : List Int) (h : ws.sum = 1) (p : Int × Int) :
    blendZ ws p = p := by
  ext <;> simp [blendZ, int_sum_map_mul, h]

/-- Linear-blend skinning invariant: if every joint applies the same affine
    transform, blending the identical contributions returns that transform of
    the vertex. -/
theorem blendZ_same_affine (ws : List Int) (h : ws.sum = 1)
    (m : Affine2Z) (p : Int × Int) :
    blendZ ws (affineApplyZ m p) = affineApplyZ m p :=
  blendZ_identity ws h _

#print axioms blendZ_identity
#print axioms blendZ_same_affine

end Tydra

namespace Tydra

theorem sum_map_add (ws : List Int) (a b : Int) :
    (ws.map fun w => w * a + w * b).sum =
      (ws.map fun w => w * a).sum + (ws.map fun w => w * b).sum := by
  induction ws with
  | nil => simp
  | cons w ws ih =>
      simp only [List.map_cons, List.sum_cons]
      rw [ih]
      omega

/-- Linear-blend skinning is linear in the vertex position. -/
theorem blendZ_add (ws : List Int) (p q : Int × Int) :
    blendZ ws (p.1 + q.1, p.2 + q.2) =
      ((blendZ ws p).1 + (blendZ ws q).1,
       (blendZ ws p).2 + (blendZ ws q).2) := by
  ext <;> simp [blendZ, Int.mul_add, sum_map_add]

theorem sum_map_mul_scale (ws : List Int) (c s : Int) :
    (ws.map fun w => w * (c * s)).sum = (ws.map fun w => w * c).sum * s := by
  induction ws with
  | nil => simp
  | cons w ws ih =>
      simp only [List.map_cons, List.sum_cons]
      rw [ih, Int.add_mul, Int.mul_assoc]

/-- Scaling the vertex scales the blend by the total influence weight. -/
theorem blendZ_scale (ws : List Int) (s : Int) (p : Int × Int) :
    blendZ ws (s * p.1, s * p.2) =
      ((ws.sum * s) * p.1, (ws.sum * s) * p.2) := by
  ext <;> simp [blendZ, sum_map_mul_scale, int_sum_map_mul, Int.mul_assoc]

#print axioms blendZ_add
#print axioms blendZ_scale

end Tydra

namespace Tydra

/-- Unit-sum LBS commutes with a rigid translation: blending `p + t` equals
    blending `p` plus `t`. -/
theorem blendZ_translate (ws : List Int) (h : ws.sum = 1)
    (p t : Int × Int) :
    blendZ ws (p.1 + t.1, p.2 + t.2) =
      ((blendZ ws p).1 + t.1, (blendZ ws p).2 + t.2) := by
  rw [blendZ_add, blendZ_identity ws h t]

#print axioms blendZ_translate

end Tydra

namespace Tydra

def ptSum : List (Int × Int) → Int × Int
  | [] => (0, 0)
  | p :: ps => (p.1 + (ptSum ps).1, p.2 + (ptSum ps).2)

theorem sum_map_neg (ws : List Int) (a : Int) :
    (ws.map fun w => w * (-a)).sum = -((ws.map fun w => w * a).sum) := by
  induction ws with
  | nil => simp
  | cons w ws ih =>
      simp only [List.map_cons, List.sum_cons]
      rw [ih, Int.mul_neg]
      omega

theorem sum_map_zero (ws : List Int) :
    (ws.map fun _ => (0 : Int)).sum = 0 := by
  induction ws with
  | nil => simp
  | cons w ws ih => simp [ih]

theorem blendZ_zero (ws : List Int) : blendZ ws (0, 0) = (0, 0) := by
  ext <;> simp [blendZ, sum_map_zero]

/-- LBS superposition: blending a sum of points equals the sum of their
    blended images. -/
theorem blendZ_sum (ws : List Int) (ps : List (Int × Int)) :
    blendZ ws (ptSum ps) = ptSum (ps.map fun p => blendZ ws p) := by
  induction ps with
  | nil => simp [ptSum, blendZ_zero]
  | cons p ps ih =>
      simp only [ptSum, List.map_cons]
      rw [blendZ_add, ih]

#print axioms blendZ_sum

end Tydra

namespace Tydra

/-- Morph-then-skin linearity: blending a rest point plus a sum of morph
    offsets equals the skinned rest point plus the sum of the skinned offsets. -/
theorem blendZ_morph (ws : List Int) (p : Int × Int)
    (offsets : List (Int × Int)) :
    blendZ ws (p.1 + (ptSum offsets).1, p.2 + (ptSum offsets).2) =
      ((blendZ ws p).1 + (ptSum (offsets.map fun o => blendZ ws o)).1,
       (blendZ ws p).2 + (ptSum (offsets.map fun o => blendZ ws o)).2) := by
  rw [blendZ_add, blendZ_sum]

#print axioms blendZ_morph

end Tydra
