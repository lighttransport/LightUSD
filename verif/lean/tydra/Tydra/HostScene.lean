/- Shared Tydra HostScene accounting model.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- World triangles emitted for one canonical mesh instance. -/
def instancedTriangleCount (sourceTriangles instances : Nat) : Nat :=
  sourceTriangles * instances

theorem instancedTriangleCount_one (n : Nat) : instancedTriangleCount n 1 = n := by
  simp [instancedTriangleCount]

theorem instancedTriangleCount_zero (n : Nat) : instancedTriangleCount n 0 = 0 := by
  simp [instancedTriangleCount]

theorem instancedTriangleCount_two (n : Nat) : instancedTriangleCount n 2 = n * 2 := by
  simp [instancedTriangleCount]

/-- Column-major translation in element 12/13/14 (Tydra/DrawScene world). -/
def worldPointX (localX translationX : Int) : Int := localX + translationX

theorem worldPointX_identity (x : Int) : worldPointX x 0 = x := by
  simp [worldPointX]

theorem worldPointX_translate (x t : Int) : worldPointX x t = x + t := by
  rfl

#print axioms instancedTriangleCount_one
#print axioms instancedTriangleCount_zero
#print axioms instancedTriangleCount_two
#print axioms worldPointX_identity
#print axioms worldPointX_translate

end Tydra
