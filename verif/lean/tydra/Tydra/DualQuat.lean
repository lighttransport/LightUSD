/- Dual-quaternion / quaternion blend invariants.
   Integer model; no `sorry`, no `partial`, no `unsafe`. -/
import Tydra.SkinWeights

namespace Tydra

/-- Integer quaternion `(w, x, y, z)`. -/
structure QuatZ where
  w : Int
  x : Int
  y : Int
  z : Int

def dotZ (a b : QuatZ) : Int :=
  a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z

def negZ (q : QuatZ) : QuatZ := ⟨-q.w, -q.x, -q.y, -q.z⟩

def scaleZ (q : QuatZ) (s : Int) : QuatZ :=
  ⟨q.w * s, q.x * s, q.y * s, q.z * s⟩

/-- Pivot sign alignment: negating a quaternion with negative dot product
    against the pivot makes the dot product positive. -/
theorem quat_sign_align (q pivot : QuatZ) (h : dotZ q pivot < 0) :
    0 < dotZ (negZ q) pivot := by
  simp [dotZ, negZ, Int.neg_mul, Int.mul_neg] at h ⊢
  omega

theorem quat_dot_neg_both (a b : QuatZ) :
    dotZ (negZ a) (negZ b) = dotZ a b := by
  simp [dotZ, negZ, Int.neg_mul, Int.mul_neg]

/-- Scaling a quaternion scales its squared norm by `s^2`. -/
theorem quat_dot_scale (q : QuatZ) (s : Int) :
    dotZ (scaleZ q s) (scaleZ q s) = dotZ q q * (s * s) := by
  simp [dotZ, scaleZ, Int.mul_add, Int.mul_assoc, Int.mul_comm]
  ac_rfl

/-- Unit-norm preservation: if `n` scaled by an exact nonzero norm `s` has
    squared norm `s^2`, then `n` itself is unit. (This is the integer form of
    `q / ||q||` having unit norm.) -/
theorem quat_unit_of_exact_scale (n : QuatZ) (s : Int) (hs : s ≠ 0)
    (h : dotZ (scaleZ n s) (scaleZ n s) = s * s) : dotZ n n = 1 := by
  rw [quat_dot_scale] at h
  have hss : s * s ≠ 0 := Int.mul_ne_zero hs hs
  have h' : s * s * dotZ n n = s * s * 1 := by
    rw [Int.mul_comm (s * s) (dotZ n n)]
    simpa using h
  exact Int.eq_of_mul_eq_mul_left hss h'

/-- Weighted blend of a quaternion (per component). -/
def blendQuatZ (ws : List Int) (q : QuatZ) : QuatZ :=
  ⟨(ws.map fun w => w * q.w).sum,
   (ws.map fun w => w * q.x).sum,
   (ws.map fun w => w * q.y).sum,
   (ws.map fun w => w * q.z).sum⟩

/-- Weighted normalization with unit total weight leaves an identical
    quaternion unchanged. -/
theorem blendQuatZ_const (ws : List Int) (h : ws.sum = 1) (q : QuatZ) :
    blendQuatZ ws q = q := by
  cases q with
  | mk w x y z => simp [blendQuatZ, int_sum_map_mul, h]

/-- Weighted normalization preserves unit norm for identical joint rotations. -/
theorem blendQuatZ_unit (ws : List Int) (h : ws.sum = 1) (q : QuatZ)
    (hunit : dotZ q q = 1) :
    dotZ (blendQuatZ ws q) (blendQuatZ ws q) = 1 := by
  rw [blendQuatZ_const ws h q, hunit]

#print axioms quat_sign_align
#print axioms quat_dot_neg_both
#print axioms quat_unit_of_exact_scale
#print axioms blendQuatZ_const
#print axioms blendQuatZ_unit

end Tydra

namespace Tydra

/-- Hamilton product `(w, x, y, z)`. -/
def mulZ (a b : QuatZ) : QuatZ :=
  { w := a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    x := a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
    y := a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
    z := a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w }

def conjZ (q : QuatZ) : QuatZ := ⟨q.w, -q.x, -q.y, -q.z⟩

theorem mulZ_neg_left (a b : QuatZ) : mulZ (negZ a) b = negZ (mulZ a b) := by
  simp [mulZ, negZ, Int.neg_mul, Int.sub_eq_add_neg]
  omega

theorem mulZ_neg_right (a b : QuatZ) : mulZ a (negZ b) = negZ (mulZ a b) := by
  simp [mulZ, negZ, Int.mul_neg, Int.sub_eq_add_neg]
  omega

theorem mulZ_neg_neg (a b : QuatZ) : mulZ (negZ a) (negZ b) = mulZ a b := by
  rw [mulZ_neg_left, mulZ_neg_right]
  simp [negZ]

theorem conjZ_neg (q : QuatZ) : conjZ (negZ q) = negZ (conjZ q) := by
  simp [conjZ, negZ]

/-- Hamilton rotation `q p q*` (with `p` a pure quaternion). -/
def rotateZ (q p : QuatZ) : QuatZ := mulZ (mulZ q p) (conjZ q)

/-- Sign invariance of quaternion rotation: `q` and `-q` produce the same
    rotated point (two Hamilton-product sign flips cancel). -/
theorem rotateZ_neg (q p : QuatZ) : rotateZ (negZ q) p = rotateZ q p := by
  simp only [rotateZ, mulZ_neg_left, conjZ_neg]
  rw [mulZ_neg_right]
  simp [negZ]

#print axioms mulZ_neg_left
#print axioms mulZ_neg_right
#print axioms mulZ_neg_neg
#print axioms rotateZ_neg

end Tydra

namespace Tydra

/-- Extensionality for integer quaternions (fieldwise equality). -/
@[ext] theorem quatZ_ext (a b : QuatZ) (hw : a.w = b.w) (hx : a.x = b.x)
    (hy : a.y = b.y) (hz : a.z = b.z) : a = b := by
  cases a; cases b; simp_all

theorem scaleZ_scale (q : QuatZ) (s t : Int) :
    scaleZ (scaleZ q s) t = scaleZ (scaleZ q t) s := by
  ext <;> simp [scaleZ] <;> ac_rfl

theorem mulZ_scale_left (a b : QuatZ) (s : Int) :
    mulZ (scaleZ a s) b = scaleZ (mulZ a b) s := by
  ext <;>
    simp [mulZ, scaleZ, Int.mul_sub, Int.mul_add, Int.mul_comm,
      Int.mul_left_comm] <;>
    omega

theorem mulZ_scale_right (a b : QuatZ) (s : Int) :
    mulZ a (scaleZ b s) = scaleZ (mulZ a b) s := by
  ext <;>
    simp [mulZ, scaleZ, Int.mul_sub, Int.mul_add, Int.mul_comm,
      Int.mul_left_comm] <;>
    omega

/-- Rotation part of the translation extracted from a dual quaternion:
    `2 * (dual * conj(real))` (its imaginary part is the translation). -/
def duquatTranslationZ (r d : QuatZ) : QuatZ :=
  scaleZ (mulZ d (conjZ r)) 2

/-- Linearity of DQS translation in the dual part. -/
theorem duquatTranslationZ_scale (r d : QuatZ) (s : Int) :
    duquatTranslationZ r (scaleZ d s) =
      scaleZ (duquatTranslationZ r d) s := by
  simp [duquatTranslationZ, mulZ_scale_left, scaleZ_scale]

/-- Dual-part translation blending: unit-total weights leave the extracted
    translation of identical dual quaternions unchanged. -/
theorem duquatTranslationZ_blend (ws : List Int) (h : ws.sum = 1)
    (r d : QuatZ) :
    duquatTranslationZ (blendQuatZ ws r) (blendQuatZ ws d) =
      duquatTranslationZ r d := by
  rw [blendQuatZ_const ws h r, blendQuatZ_const ws h d]

#print axioms mulZ_scale_left
#print axioms mulZ_scale_right
#print axioms duquatTranslationZ_scale
#print axioms duquatTranslationZ_blend

end Tydra

namespace Tydra

/-- Componentwise blend is linear in a uniformly scaled quaternion. -/
theorem blendQuatZ_scale (ws : List Int) (q : QuatZ) (s : Int) :
    blendQuatZ ws (scaleZ q s) = scaleZ (blendQuatZ ws q) s := by
  ext <;> simp [blendQuatZ, scaleZ, sum_map_mul_scale]

#print axioms blendQuatZ_scale

end Tydra

namespace Tydra

/-- Weighted sum of three quaternions (distinct contributions). -/
def weightedQuat3 (w1 w2 w3 : Int) (q1 q2 q3 : QuatZ) : QuatZ :=
  ⟨w1 * q1.w + w2 * q2.w + w3 * q3.w,
   w1 * q1.x + w2 * q2.x + w3 * q3.x,
   w1 * q1.y + w2 * q2.y + w3 * q3.y,
   w1 * q1.z + w2 * q2.z + w3 * q3.z⟩

def qW : QuatZ := ⟨1, 0, 0, 0⟩
def qX : QuatZ := ⟨0, 1, 0, 0⟩
def qY : QuatZ := ⟨0, 0, 1, 0⟩

theorem qW_unit : dotZ qW qW = 1 := by decide
theorem qX_unit : dotZ qX qX = 1 := by decide
theorem qY_unit : dotZ qY qY = 1 := by decide

/-- Normalized blend of **distinct** unit rotations: weights `(1,2,2)` over
    `(1,0,0,0)`, `(0,1,0,0)`, `(0,0,1,0)` blend to `(1,2,2,0)`, whose squared
    norm is `3^2`; dividing by 3 therefore yields a unit quaternion. -/
theorem distinctUnitBlend_unit :
    dotZ (weightedQuat3 1 2 2 qW qX qY) (weightedQuat3 1 2 2 qW qX qY) =
      3 * 3 := by
  decide

#print axioms qW_unit
#print axioms qX_unit
#print axioms qY_unit
#print axioms distinctUnitBlend_unit

end Tydra

namespace Tydra

/-- Cross-multiplied form of "`b` divided by `s` has unit norm":
    `dot b b = s^2` (with `s ≠ 0`). Avoids rational `1/s`. -/
def NormalizedUnitCross (b : QuatZ) (s : Int) : Prop := dotZ b b = s * s

/-- Normalization is scale-invariant: `(t·b)/(t·s)` is unit exactly when
    `b/s` is unit. -/
theorem normalizedUnitCross_scale (b : QuatZ) (s t : Int) (ht : t ≠ 0) :
    NormalizedUnitCross (scaleZ b t) (s * t) ↔ NormalizedUnitCross b s := by
  unfold NormalizedUnitCross
  rw [quat_dot_scale]
  constructor
  · intro h
    have ht2 : t * t ≠ 0 := Int.mul_ne_zero ht ht
    have hnorm : (s * t) * (s * t) = (t * t) * (s * s) := by ac_rfl
    rw [hnorm] at h
    rw [Int.mul_comm (dotZ b b) (t * t)] at h
    exact Int.eq_of_mul_eq_mul_left ht2 h
  · intro h
    rw [h]
    ac_rfl

/-- Weighted sum of four quaternions. -/
def weightedQuat4 (w1 w2 w3 w4 : Int) (q1 q2 q3 q4 : QuatZ) : QuatZ :=
  ⟨w1 * q1.w + w2 * q2.w + w3 * q3.w + w4 * q4.w,
   w1 * q1.x + w2 * q2.x + w3 * q3.x + w4 * q4.x,
   w1 * q1.y + w2 * q2.y + w3 * q3.y + w4 * q4.y,
   w1 * q1.z + w2 * q2.z + w3 * q3.z + w4 * q4.z⟩

def qZ : QuatZ := ⟨0, 0, 0, 1⟩

theorem qZ_unit : dotZ qZ qZ = 1 := by decide

/-- Four **distinct** unit rotations with weights `(1,2,2,4)` blend to
    `(1,2,2,4)`, whose squared norm is `5^2`. -/
theorem distinctUnitBlend4_unit :
    dotZ (weightedQuat4 1 2 2 4 qW qX qY qZ)
      (weightedQuat4 1 2 2 4 qW qX qY qZ) = 5 * 5 := by
  decide

#print axioms normalizedUnitCross_scale
#print axioms qZ_unit
#print axioms distinctUnitBlend4_unit

end Tydra

namespace Tydra

/-- General symbolic normalization: any quaternion `b` whose squared norm is
    `s^2` becomes unit after scaling the numerator by `s` and the denominator
    by `s^2` (cross-multiplied `(s·b)/s^2 = b/s`). -/
theorem normalizedUnitCross_supplied (b : QuatZ) (s : Int)
    (h : dotZ b b = s * s) :
    NormalizedUnitCross (scaleZ b s) (s * s) := by
  unfold NormalizedUnitCross
  rw [quat_dot_scale, h]

/-- Weighted sum of five quaternions. -/
def weightedQuat5 (w1 w2 w3 w4 w5 : Int)
    (q1 q2 q3 q4 q5 : QuatZ) : QuatZ :=
  ⟨w1 * q1.w + w2 * q2.w + w3 * q3.w + w4 * q4.w + w5 * q5.w,
   w1 * q1.x + w2 * q2.x + w3 * q3.x + w4 * q4.x + w5 * q5.x,
   w1 * q1.y + w2 * q2.y + w3 * q3.y + w4 * q4.y + w5 * q5.y,
   w1 * q1.z + w2 * q2.z + w3 * q3.z + w4 * q4.z + w5 * q5.z⟩

def qNegZ : QuatZ := ⟨0, 0, 0, -1⟩

theorem qNegZ_unit : dotZ qNegZ qNegZ = 1 := by decide

/-- Five distinct unit rotations with weights `(1,2,2,2,2)` blend to
    `(1,2,2,0)`, squared norm `3^2`; `normalizedUnitCross_supplied` then gives
    unit norm after normalization. -/
theorem distinctUnitBlend5_norm :
    dotZ (weightedQuat5 1 2 2 2 2 qW qX qY qZ qNegZ)
      (weightedQuat5 1 2 2 2 2 qW qX qY qZ qNegZ) = 3 * 3 := by
  decide

#print axioms normalizedUnitCross_supplied
#print axioms qNegZ_unit
#print axioms distinctUnitBlend5_norm

end Tydra

namespace Tydra

theorem conjZ_scale (q : QuatZ) (s : Int) :
    conjZ (scaleZ q s) = scaleZ (conjZ q) s := by
  ext <;> simp [conjZ, scaleZ, Int.neg_mul]

theorem scaleZ_scale_mul (q : QuatZ) (s : Int) :
    scaleZ (scaleZ q s) s = scaleZ q (s * s) := by
  ext <;> simp [scaleZ, Int.mul_assoc]

/-- Consistent real/dual rescaling scales the extracted translation by `s^2`.
    Dividing both parts by that same factor (normalization) therefore
    preserves the translation. -/
theorem duquatTranslationZ_scale_both (r d : QuatZ) (s : Int) :
    duquatTranslationZ (scaleZ r s) (scaleZ d s) =
      scaleZ (duquatTranslationZ r d) (s * s) := by
  unfold duquatTranslationZ
  rw [conjZ_scale, mulZ_scale_right, mulZ_scale_left, scaleZ_scale_mul,
    scaleZ_scale]

/-- Unit-real normalized DQS translation: if the real numerator has squared
    norm `s^2`, the consistently rescaled pair's translation is exactly `s^2`
    times the original, so normalization by `s^2` is translation-preserving. -/
theorem duquatTranslationZ_normalized (r d : QuatZ) (s : Int)
    (hunit : dotZ r r = s * s) :
    duquatTranslationZ (scaleZ r s) (scaleZ d s) =
      scaleZ (duquatTranslationZ r d) (dotZ r r) := by
  rw [duquatTranslationZ_scale_both, hunit]

#print axioms conjZ_scale
#print axioms duquatTranslationZ_scale_both
#print axioms duquatTranslationZ_normalized

end Tydra

namespace Tydra

def zeroZ : QuatZ := ⟨0, 0, 0, 0⟩

def addZ (a b : QuatZ) : QuatZ :=
  ⟨a.w + b.w, a.x + b.x, a.y + b.y, a.z + b.z⟩

def qsum : List QuatZ → QuatZ
  | [] => zeroZ
  | q :: qs => addZ q (qsum qs)

theorem addZ_scale (a b : QuatZ) (s : Int) :
    addZ (scaleZ a s) (scaleZ b s) = scaleZ (addZ a b) s := by
  ext <;> simp [addZ, scaleZ, Int.add_mul]

/-- A general blend of **arbitrary distinct** quaternions scales linearly:
    summing scale(q_i, s) equals scale(sum q_i, s). -/
theorem qsum_scale (qs : List QuatZ) (s : Int) :
    qsum (qs.map fun q => scaleZ q s) = scaleZ (qsum qs) s := by
  induction qs with
  | nil => simp [qsum, zeroZ, scaleZ]
  | cons q qs ih =>
      simp only [List.map_cons, qsum]
      rw [ih, addZ_scale]

/-- DQS translation for an arbitrary list of distinct real/dual terms: scaling
    every term by `s` scales the extracted translation by `s^2`. -/
theorem duquatTranslationZ_qsum_scale (rs ds : List QuatZ) (s : Int) :
    duquatTranslationZ (qsum (rs.map fun q => scaleZ q s))
      (qsum (ds.map fun q => scaleZ q s)) =
      scaleZ (duquatTranslationZ (qsum rs) (qsum ds)) (s * s) := by
  rw [qsum_scale, qsum_scale, duquatTranslationZ_scale_both]

#print axioms qsum_scale
#print axioms duquatTranslationZ_qsum_scale

end Tydra

namespace Tydra

/-- Hamilton-product associativity. -/
theorem mulZ_assoc (a b c : QuatZ) :
    mulZ (mulZ a b) c = mulZ a (mulZ b c) := by
  ext <;>
    simp only [mulZ, Int.mul_add, Int.add_mul, Int.sub_eq_add_neg,
      Int.mul_neg, Int.neg_mul, Int.neg_mul_neg, Int.mul_assoc,
      Int.mul_comm, Int.mul_left_comm] <;>
    omega

/-- Conjugation reverses a Hamilton product. -/
theorem conjZ_mul (a b : QuatZ) :
    conjZ (mulZ a b) = mulZ (conjZ b) (conjZ a) := by
  ext <;> simp [mulZ, conjZ, Int.mul_neg, Int.neg_mul, Int.neg_mul_neg,
    Int.mul_comm, Int.mul_left_comm] <;> omega

/-- Quaternion rotation composes: rotating by `q·r` equals rotating by `r`
    then `q`. This is the skinning-relevant composition law. -/
theorem rotateZ_comp (q r p : QuatZ) :
    rotateZ (mulZ q r) p = rotateZ q (rotateZ r p) := by
  unfold rotateZ
  rw [conjZ_mul]
  simp only [mulZ_assoc]

#print axioms mulZ_assoc
#print axioms conjZ_mul
#print axioms rotateZ_comp

end Tydra

namespace Tydra

/-- Quaternion norm is multiplicative: `|a·b|^2 = |a|^2 |b|^2`. -/
theorem quat_dot_mul (a b : QuatZ) :
    dotZ (mulZ a b) (mulZ a b) = dotZ a a * dotZ b b := by
  simp [dotZ, mulZ, Int.mul_add, Int.sub_eq_add_neg, Int.mul_neg,
    Int.neg_mul_neg, Int.mul_assoc, Int.mul_comm, Int.mul_left_comm]
  omega

theorem quat_dot_conj (q : QuatZ) :
    dotZ (conjZ q) (conjZ q) = dotZ q q := by
  simp [dotZ, conjZ, Int.neg_mul_neg]

/-- Rotation scales the squared norm by `|q|^4`. -/
theorem rotateZ_norm (q p : QuatZ) :
    dotZ (rotateZ q p) (rotateZ q p) =
      dotZ q q * dotZ q q * dotZ p p := by
  unfold rotateZ
  rw [quat_dot_mul, quat_dot_mul, quat_dot_conj]
  ac_rfl

/-- Unit quaternions preserve the rotated point's squared norm. -/
theorem rotateZ_unit_norm (q p : QuatZ) (h : dotZ q q = 1) :
    dotZ (rotateZ q p) (rotateZ q p) = dotZ p p := by
  rw [rotateZ_norm, h]
  simp

#print axioms quat_dot_mul
#print axioms quat_dot_conj
#print axioms rotateZ_norm
#print axioms rotateZ_unit_norm

end Tydra

namespace Tydra

/-- Componentwise blend is additive in the quaternion argument. -/
theorem blendQuatZ_add (ws : List Int) (q r : QuatZ) :
    blendQuatZ ws (addZ q r) = addZ (blendQuatZ ws q) (blendQuatZ ws r) := by
  ext <;> simp [blendQuatZ, addZ, Int.mul_add, sum_map_add]

/-- Componentwise blend commutes with quaternion negation (sign handling). -/
theorem blendQuatZ_neg (ws : List Int) (q : QuatZ) :
    blendQuatZ ws (negZ q) = negZ (blendQuatZ ws q) := by
  ext <;> simp [blendQuatZ, negZ, sum_map_neg]

#print axioms blendQuatZ_add
#print axioms blendQuatZ_neg

end Tydra

namespace Tydra

def oneZ : QuatZ := ⟨1, 0, 0, 0⟩

theorem conjZ_invol (q : QuatZ) : conjZ (conjZ q) = q := by
  ext <;> simp [conjZ]

theorem mulZ_one (a : QuatZ) : mulZ a oneZ = a := by
  ext <;> simp [mulZ, oneZ, Int.mul_comm]

theorem mulZ_one_left (a : QuatZ) : mulZ oneZ a = a := by
  ext <;> simp [mulZ, oneZ, Int.one_mul, Int.mul_comm]

/-- `conj(q) · q = |q|²` as a real quaternion. -/
theorem conjZ_mul_self (q : QuatZ) :
    mulZ (conjZ q) q = scaleZ oneZ (dotZ q q) := by
  ext <;> simp [mulZ, conjZ, oneZ, scaleZ, dotZ, Int.mul_neg,
    Int.neg_mul, Int.neg_mul_neg, Int.mul_comm, Int.mul_left_comm] <;> omega

/-- Inverse rotation: for a unit quaternion, rotating by `conj q` undoes `q`. -/
theorem rotateZ_conj (q p : QuatZ) (h : dotZ q q = 1) :
    rotateZ (conjZ q) (rotateZ q p) = p := by
  unfold rotateZ
  rw [conjZ_invol]
  rw [← mulZ_assoc, ← mulZ_assoc]
  rw [conjZ_mul_self, h]
  simp [oneZ, scaleZ]
  change mulZ (mulZ (mulZ oneZ p) (conjZ q)) q = p
  rw [mulZ_one_left]
  rw [mulZ_assoc, conjZ_mul_self, h]
  simp [oneZ, scaleZ]
  change mulZ p oneZ = p
  exact mulZ_one p

#print axioms conjZ_invol
#print axioms conjZ_mul_self
#print axioms rotateZ_conj

end Tydra

namespace Tydra

theorem mulZ_add_left (a b c : QuatZ) :
    mulZ (addZ a b) c = addZ (mulZ a c) (mulZ b c) := by
  ext <;> simp [mulZ, addZ, Int.add_mul, Int.sub_eq_add_neg] <;> omega

theorem scaleZ_add (a b : QuatZ) (s : Int) :
    scaleZ (addZ a b) s = addZ (scaleZ a s) (scaleZ b s) := by
  ext <;> simp [scaleZ, addZ, Int.add_mul]

/-- DQS translation is additive in the dual part (dual-blend linearity). -/
theorem duquatTranslationZ_add (r d1 d2 : QuatZ) :
    duquatTranslationZ r (addZ d1 d2) =
      addZ (duquatTranslationZ r d1) (duquatTranslationZ r d2) := by
  simp [duquatTranslationZ, mulZ_add_left, scaleZ_add]

#print axioms mulZ_add_left
#print axioms duquatTranslationZ_add

end Tydra

namespace Tydra

/-- Component blend commutes with quaternion conjugation. -/
theorem blendQuatZ_conj (ws : List Int) (q : QuatZ) :
    blendQuatZ ws (conjZ q) = conjZ (blendQuatZ ws q) := by
  ext <;> simp [blendQuatZ, conjZ, sum_map_neg]

#print axioms blendQuatZ_conj

end Tydra

namespace Tydra

/-- Rotation is linear in the point: scaling the point scales the rotation. -/
theorem rotateZ_scale (q p : QuatZ) (s : Int) :
    rotateZ q (scaleZ p s) = scaleZ (rotateZ q p) s := by
  unfold rotateZ
  rw [mulZ_scale_right, mulZ_scale_left]

#print axioms rotateZ_scale

end Tydra
