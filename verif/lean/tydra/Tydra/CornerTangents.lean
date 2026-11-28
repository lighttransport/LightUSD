/- Pure corner-expanded tangent method model.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

inductive CornerTangentMethod where
  | mikkTSpace | fastMikkTSpace | hybrid
  deriving Repr, DecidableEq

def methodCode : CornerTangentMethod → Nat
  | .mikkTSpace => 0
  | .fastMikkTSpace => 1
  | .hybrid => 2

/-- One xyzw tangent frame per face-vertex corner. -/
def frameFloatCount (corners : Nat) : Nat := corners * 4

theorem methodCode_mikk : methodCode .mikkTSpace = 0 := by rfl
theorem methodCode_fast : methodCode .fastMikkTSpace = 1 := by rfl
theorem methodCode_hybrid : methodCode .hybrid = 2 := by rfl
theorem frameCount_tri : frameFloatCount 3 = 12 := by decide
theorem frameCount_quad : frameFloatCount 6 = 24 := by decide

#print axioms methodCode_mikk
#print axioms methodCode_fast
#print axioms methodCode_hybrid
#print axioms frameCount_tri
#print axioms frameCount_quad

end Tydra
