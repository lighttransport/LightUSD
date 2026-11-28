/- Pure primvar interpolation/domain model for
   `lightusd::tydra::kernel::Primvar*`. No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

inductive PrimvarInterpolation where
  | constant | uniform | faceVarying | vertex | varying
  deriving Repr, DecidableEq

structure PrimvarDomains where
  points : Nat
  faces : Nat
  corners : Nat
  deriving Repr

def parsePrimvarInterpolation : String → PrimvarInterpolation
  | "constant" => .constant
  | "uniform" => .uniform
  | "faceVarying" => .faceVarying
  | "varying" => .varying
  | _ => .vertex

def expectedPrimvarElements : PrimvarInterpolation → PrimvarDomains → Nat
  | .constant, _ => 1
  | .uniform, d => d.faces
  | .faceVarying, d => d.corners
  | .vertex, d => d.points
  | .varying, d => d.points

theorem parse_constant : parsePrimvarInterpolation "constant" = .constant := by rfl
theorem parse_unknown_is_vertex : parsePrimvarInterpolation "bogus" = .vertex := by rfl
theorem expected_constant (d : PrimvarDomains) : expectedPrimvarElements .constant d = 1 := by rfl
theorem expected_faceVarying (d : PrimvarDomains) : expectedPrimvarElements .faceVarying d = d.corners := by rfl

#print axioms parse_constant
#print axioms parse_unknown_is_vertex
#print axioms expected_constant
#print axioms expected_faceVarying

end Tydra

namespace Tydra

/-- Scalar indexed-primvar expansion. -/
def expandIndexed1 (data indices : List Nat) : List Nat :=
  indices.map fun i => data.getD i 0

theorem expandIndexed1_length (data indices : List Nat) :
    (expandIndexed1 data indices).length = indices.length := by
  simp [expandIndexed1]

theorem expandIndexed1_mem (data indices : List Nat) {x : Nat}
    (h : x ∈ expandIndexed1 data indices) :
    ∃ i, i ∈ indices ∧ x = data.getD i 0 := by
  simp [expandIndexed1] at h
  obtain ⟨i, hi, rfl⟩ := h
  exact ⟨i, hi, rfl⟩

theorem expandIndexed1_nil (data : List Nat) :
    expandIndexed1 data [] = [] := rfl

/-- Value-level preservation: output element k is exactly data[indices[k]]. -/
theorem expandIndexed1_getElem (data indices : List Nat) (k : Nat)
    (hk : k < indices.length) :
    (expandIndexed1 data indices)[k]'(by simpa [expandIndexed1] using hk) =
      data.getD (indices[k]) 0 := by
  simp [expandIndexed1]

#print axioms expandIndexed1_length
#print axioms expandIndexed1_mem
#print axioms expandIndexed1_nil
#print axioms expandIndexed1_getElem

end Tydra
