/- Pure triangulation + corner map: Lean 4 model scaffolding for
   `lightusd::tydra::kernel::Triangulate`. No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- Pure triangle fan from ring `v0 :: rest`. -/
def triangulateFan (v0 : Nat) : List Nat → List Nat
  | [] => []
  | [_] => []
  | _ :: _ :: [] => []
  | x :: y :: z :: rest => v0 :: x :: y :: triangulateFan v0 (y :: z :: rest)

/-- Empty ring produces no triangles. -/
theorem triangulateFan_nil (v0 : Nat) : triangulateFan v0 [] = [] := by rfl

/-- Singleton ring produces no triangles. -/
theorem triangulateFan_single (v0 x : Nat) : triangulateFan v0 [x] = [] := by rfl

/-- Three-ring is one triangle. -/
theorem triangulateFan_triple (v0 x y z : Nat) : triangulateFan v0 [x, y, z] = [v0, x, y] := by rfl

#print axioms triangulateFan_nil
#print axioms triangulateFan_single
#print axioms triangulateFan_triple

end Tydra
