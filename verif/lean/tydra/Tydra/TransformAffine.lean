/- Affine transform composition/inverse invariants. No `sorry`, no `partial`,
   no `unsafe`. -/
namespace Tydra

structure Affine2 where
  a : Int
  b : Int
  c : Int
  d : Int
  e : Int
  f : Int

def affineApply (m : Affine2) (p : Int × Int) : Int × Int :=
  (m.a * p.1 + m.b * p.2 + m.c,
   m.d * p.1 + m.e * p.2 + m.f)

def affineCompose (g h : Affine2) : Affine2 :=
  { a := g.a * h.a + g.b * h.d,
    b := g.a * h.b + g.b * h.e,
    c := g.a * h.c + g.b * h.f + g.c,
    d := g.d * h.a + g.e * h.d,
    e := g.d * h.b + g.e * h.e,
    f := g.d * h.c + g.e * h.f + g.f }

theorem affineCompose_apply (g h : Affine2) (p : Int × Int) :
    affineApply (affineCompose g h) p = affineApply g (affineApply h p) := by
  ext <;> simp [affineCompose, affineApply, Int.mul_add, Int.add_mul] <;> ac_rfl

structure Translate where
  x : Int
  y : Int

def translateApply (t : Translate) (p : Int × Int) : Int × Int :=
  (p.1 + t.x, p.2 + t.y)

def translateCompose (a b : Translate) : Translate :=
  ⟨a.x + b.x, a.y + b.y⟩

def translateNeg (t : Translate) : Translate :=
  ⟨-t.x, -t.y⟩

theorem translateCompose_apply (a b : Translate) (p : Int × Int) :
    translateApply (translateCompose a b) p =
      translateApply a (translateApply b p) := by
  ext <;> simp [translateCompose, translateApply] <;> omega

theorem translate_inverse (t : Translate) (p : Int × Int) :
    translateApply (translateCompose t (translateNeg t)) p = p := by
  ext <;> simp [translateCompose, translateNeg, translateApply] <;> omega

#print axioms affineCompose_apply
#print axioms translateCompose_apply
#print axioms translate_inverse

end Tydra

namespace Tydra

/-- 2D affine transform with integer entries:
    `[[a, b, tx], [c, d, ty], [0, 0, 1]]`. -/
structure Affine2Z where
  a : Int
  b : Int
  tx : Int
  c : Int
  d : Int
  ty : Int

def affineApplyZ (m : Affine2Z) (p : Int × Int) : Int × Int :=
  (m.a * p.1 + m.b * p.2 + m.tx,
   m.c * p.1 + m.d * p.2 + m.ty)

def affineDetZ (m : Affine2Z) : Int := m.a * m.d - m.b * m.c

/-- Adjugate of the upper 2x2 block together with the translated inverse
    numerator. Dividing by `affineDetZ` yields the inverse when the
    determinant is nonzero. -/
def affineAdjZ (m : Affine2Z) : Affine2Z :=
  { a := m.d, b := -m.b, tx := m.b * m.ty - m.d * m.tx,
    c := -m.c, d := m.a, ty := m.c * m.tx - m.a * m.ty }

/-- General affine inverse identity: applying the adjugate after `m`
    rescales the point by `det m`. No determinant nonzeroness is needed. -/
theorem affineAdjZ_apply (m : Affine2Z) (p : Int × Int) :
    affineApplyZ (affineAdjZ m) (affineApplyZ m p) =
      (affineDetZ m * p.1, affineDetZ m * p.2) := by
  ext <;>
    simp [affineApplyZ, affineAdjZ, affineDetZ, Int.mul_add, Int.add_mul,
      Int.mul_neg, Int.neg_mul, Int.sub_eq_add_neg, Int.mul_assoc,
      Int.mul_comm, Int.mul_left_comm] <;>
    omega

/-- Unit-determinant corollary: the adjugate is the exact affine inverse. -/
theorem affineAdjZ_inverse_of_det_one (m : Affine2Z)
    (h : affineDetZ m = 1) (p : Int × Int) :
    affineApplyZ (affineAdjZ m) (affineApplyZ m p) = p := by
  rw [affineAdjZ_apply, h]
  simp

#print axioms affineAdjZ_apply
#print axioms affineAdjZ_inverse_of_det_one

end Tydra
