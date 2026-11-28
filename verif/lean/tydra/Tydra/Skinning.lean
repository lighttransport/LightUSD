/- Pure skin weight normalization / reduction model.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

def clampWeight (w : Int) : Int := if w > 0 then w else 0

theorem clamp_negative : clampWeight (-3) = 0 := by rfl
theorem clamp_positive : clampWeight 7 = 7 := by rfl
theorem clamp_zero : clampWeight 0 = 0 := by rfl

/-- Zero-sum normalization fallback: first influence gets 1, rest 0. -/
def zeroSumFallback (width : Nat) : List Int :=
  match width with
  | 0 => []
  | _ => 1 :: List.replicate (width - 1) 0

theorem zeroSumFallback_two : zeroSumFallback 2 = [1, 0] := by rfl
theorem zeroSumFallback_three : zeroSumFallback 3 = [1, 0, 0] := by rfl

#print axioms clamp_negative
#print axioms clamp_positive
#print axioms clamp_zero
#print axioms zeroSumFallback_two
#print axioms zeroSumFallback_three

end Tydra
