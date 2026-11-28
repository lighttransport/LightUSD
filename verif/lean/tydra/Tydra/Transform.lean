/- Pure row-major 4x4 transform model (identity/point/determinant) for
   `lightusd::tydra::kernel::transform`. No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

structure Vec3 where
  x : Int
  y : Int
  z : Int
  deriving Repr, DecidableEq

structure Mat4 where
  r0c0 : Int
  r0c1 : Int
  r0c2 : Int
  r0c3 : Int
  r1c0 : Int
  r1c1 : Int
  r1c2 : Int
  r1c3 : Int
  r2c0 : Int
  r2c1 : Int
  r2c2 : Int
  r2c3 : Int
  r3c0 : Int
  r3c1 : Int
  r3c2 : Int
  r3c3 : Int
  deriving Repr

def identity : Mat4 :=
  { r0c0 := 1, r0c1 := 0, r0c2 := 0, r0c3 := 0,
    r1c0 := 0, r1c1 := 1, r1c2 := 0, r1c3 := 0,
    r2c0 := 0, r2c1 := 0, r2c2 := 1, r2c3 := 0,
    r3c0 := 0, r3c1 := 0, r3c2 := 0, r3c3 := 1 }

/-- Tydra row-vector convention: translation in row 3. -/
def transformPoint (m : Mat4) (v : Vec3) : Vec3 :=
  { x := v.x*m.r0c0 + v.y*m.r1c0 + v.z*m.r2c0 + m.r3c0,
    y := v.x*m.r0c1 + v.y*m.r1c1 + v.z*m.r2c1 + m.r3c1,
    z := v.x*m.r0c2 + v.y*m.r1c2 + v.z*m.r2c2 + m.r3c2 }

def determinant3 (m : Mat4) : Int :=
  m.r0c0*(m.r1c1*m.r2c2 - m.r2c1*m.r1c2) -
  m.r0c1*(m.r1c0*m.r2c2 - m.r2c0*m.r1c2) +
  m.r0c2*(m.r1c0*m.r2c1 - m.r2c0*m.r1c1)

theorem transformPoint_identity (x y z : Int) :
    transformPoint identity ⟨x,y,z⟩ = ⟨x,y,z⟩ := by
  simp [transformPoint, identity]

theorem determinant_identity : determinant3 identity = 1 := by
  decide

theorem determinant_negative_scale :
    determinant3 { r0c0 := -1, r0c1 := 0, r0c2 := 0, r0c3 := 0,
                   r1c0 := 0, r1c1 := 1, r1c2 := 0, r1c3 := 0,
                   r2c0 := 0, r2c1 := 0, r2c2 := 1, r2c3 := 0,
                   r3c0 := 0, r3c1 := 0, r3c2 := 0, r3c3 := 1 } = -1 := by
  decide

#print axioms transformPoint_identity
#print axioms determinant_identity
#print axioms determinant_negative_scale

end Tydra
