/- Value-level scalar and barycentric interpolation identities.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- Linear interpolation numerator scaled by the denominator: for
    `t = num / den` this is `den * lerp a b t`. Endpoint identities avoid
    division so they hold over the integers. -/
def lerpScaled (a b num den : Int) : Int := a * (den - num) + b * num

theorem lerpScaled_zero (a b den : Int) : lerpScaled a b 0 den = a * den := by
  simp [lerpScaled]

theorem lerpScaled_den (a b den : Int) : lerpScaled a b den den = b * den := by
  simp [lerpScaled]

theorem lerpScaled_half (a b : Int) : lerpScaled a b 1 2 = a + b := by
  simp [lerpScaled]

/-- Vertex barycentric combination of a 2D point. -/
def bary2 (w0 w1 w2 : Int) (p0 p1 p2 : Int × Int) : Int × Int :=
  (w0 * p0.1 + w1 * p1.1 + w2 * p2.1,
   w0 * p0.2 + w1 * p1.2 + w2 * p2.2)

theorem bary2_v0 (p0 p1 p2 : Int × Int) :
    bary2 1 0 0 p0 p1 p2 = p0 := by
  ext <;> simp [bary2]

theorem bary2_v1 (p0 p1 p2 : Int × Int) :
    bary2 0 1 0 p0 p1 p2 = p1 := by
  ext <;> simp [bary2]

theorem bary2_v2 (p0 p1 p2 : Int × Int) :
    bary2 0 0 1 p0 p1 p2 = p2 := by
  ext <;> simp [bary2]

#print axioms lerpScaled_zero
#print axioms lerpScaled_den
#print axioms lerpScaled_half
#print axioms bary2_v0
#print axioms bary2_v1
#print axioms bary2_v2

end Tydra
