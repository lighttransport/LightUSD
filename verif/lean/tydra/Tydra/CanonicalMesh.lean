/- Pure canonical mesh accounting. No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

/-- A canonical triangle view has exactly 3 indices per triangle. -/
def canonicalIndexCount (triangles : Nat) : Nat := triangles * 3

theorem canonicalIndexCount_zero : canonicalIndexCount 0 = 0 := by rfl
theorem canonicalIndexCount_quad : canonicalIndexCount 2 = 6 := by decide
theorem canonicalIndexCount_tri : canonicalIndexCount 1 = 3 := by decide

/-- Material ranges in triangle space must end at or before the triangle count. -/
def materialRangeValid (start count triangles : Nat) : Bool :=
  decide (start + count ≤ triangles)

theorem materialRangeValid_full : materialRangeValid 0 2 2 = true := by decide
theorem materialRangeValid_oob : materialRangeValid 1 2 2 = false := by decide

/-- Scene canonicalization preserves the mesh count. -/
def canonicalSceneMeshCount (meshes : Nat) : Nat := meshes

theorem canonicalSceneMeshCount_zero : canonicalSceneMeshCount 0 = 0 := by rfl
theorem canonicalSceneMeshCount_two : canonicalSceneMeshCount 2 = 2 := by decide

/-- Refit maps original source ids through the canonical leaf permutation. -/
def composeLeafOrder (base perm : List Nat) : List Nat :=
  perm.map fun i => base.getD i 0

theorem composeLeafOrder_example :
    composeLeafOrder [10, 20, 30] [2, 0, 1] = [30, 10, 20] := by decide
theorem composeLeafOrder_length (base perm : List Nat) :
    (composeLeafOrder base perm).length = perm.length := by
  simp [composeLeafOrder]

theorem composeLeafOrder_empty (base : List Nat) :
    composeLeafOrder base [] = [] := by rfl

/-- Canonical leaf permutation preserves the emitted triangle count. -/
def canonicalTriangleCoverage (base perm : List Nat) : Nat :=
  (composeLeafOrder base perm).length

theorem canonicalTriangleCoverage_eq (base perm : List Nat) :
    canonicalTriangleCoverage base perm = perm.length := by
  simp [canonicalTriangleCoverage, composeLeafOrder]

/-- If `perm` is a permutation of `0..base.length-1`, the canonical leaf
    composition covers every triangle exactly once (same length). -/
theorem composeLeafOrder_coverage (base perm : List Nat)
    (h : perm.Perm (List.range base.length)) :
    (composeLeafOrder base perm).length = base.length := by
  rw [composeLeafOrder_length, h.length_eq, List.length_range]

/-- A permutation of 0..n-1 makes the composed output a permutation of the
    source triangles (exact index coverage, no loss/duplication). -/
theorem map_getD_range (base : List Nat) :
    (List.range base.length).map (fun i => base.getD i 0) = base := by
  apply List.ext_getElem?
  intro i
  rw [List.getElem?_map]
  by_cases h : i < base.length
  · rw [List.getElem?_range h]
    simp [List.getD_eq_getElem?_getD, List.getElem?_eq_getElem h]
  · have hr : (List.range base.length)[i]? = none := by
      rw [List.getElem?_eq_none_iff]
      simpa using h
    rw [hr]
    simp only [Option.map_none]
    symm
    rw [List.getElem?_eq_none_iff]
    simpa using h

theorem composeLeafOrder_perm (base perm : List Nat)
    (h : perm.Perm (List.range base.length)) :
    (composeLeafOrder base perm).Perm base := by
  unfold composeLeafOrder
  have hmap := h.map (fun i => base.getD i 0)
  rw [map_getD_range] at hmap
  exact hmap

#print axioms canonicalIndexCount_zero
#print axioms canonicalIndexCount_quad
#print axioms canonicalIndexCount_tri
#print axioms materialRangeValid_full
#print axioms materialRangeValid_oob
#print axioms canonicalSceneMeshCount_zero
#print axioms canonicalSceneMeshCount_two
#print axioms composeLeafOrder_example
#print axioms composeLeafOrder_empty
#print axioms composeLeafOrder_length
#print axioms canonicalTriangleCoverage_eq
#print axioms composeLeafOrder_coverage
#print axioms composeLeafOrder_perm

end Tydra

namespace Tydra

/-- BVH shape with explicit leaf `(start, count)` ranges, matching the
    `kernel::BvhNode` fields consumed by `BuildPrototypeRtBvh`. -/
inductive RangeBvh where
  | leaf (start count : Nat)
  | node (left right : RangeBvh)

def rangeBvhRanges : RangeBvh → List (Nat × Nat)
  | .leaf s c => [(s, c)]
  | .node l r => rangeBvhRanges l ++ rangeBvhRanges r

/-- A range BVH covers `[s, s+c)` exactly once. -/
def RangeCovers : RangeBvh → Nat → Nat → Prop
  | .leaf s c, s0, c0 => s = s0 ∧ c = c0
  | .node l r, s0, c0 =>
      ∃ m, m ≤ c0 ∧ RangeCovers l s0 m ∧ RangeCovers r (s0 + m) (c0 - m)

def rangeLeafIndices (b : RangeBvh) : List Nat :=
  (rangeBvhRanges b).flatMap fun r => List.range' r.1 r.2

/-- Leaf `(start, count)` ranges partition the full triangle order: flattening
    them yields exactly `[s, s+c)` with no gap or overlap. -/
theorem rangeLeafIndices_eq_range' : ∀ (b : RangeBvh) (s c : Nat),
    RangeCovers b s c → rangeLeafIndices b = List.range' s c := by
  intro b
  induction b with
  | leaf s0 c0 =>
      intro s c h
      simp [RangeCovers] at h
      obtain ⟨rfl, rfl⟩ := h
      simp [rangeLeafIndices, rangeBvhRanges]
  | node l r ihl ihr =>
      intro s c h
      simp [RangeCovers] at h
      obtain ⟨m, hm, hl, hr⟩ := h
      rw [rangeLeafIndices, rangeBvhRanges, List.flatMap_append]
      rw [← rangeLeafIndices, ihl s m hl]
      rw [← rangeLeafIndices, ihr (s + m) (c - m) hr]
      have hc : m + (c - m) = c := Nat.add_sub_of_le hm
      have hright : List.range' s c = List.range' s (m + (c - m)) := by rw [hc]
      rw [hright]
      simp

/-- The canonical leaf order used by the adapter is a permutation of all
    triangle indices: no duplicates. -/
theorem leafOrder_nodup (perm : List Nat) (n : Nat)
    (h : perm.Perm (List.range n)) : perm.Nodup := by
  have hr : (List.range n).Nodup := List.nodup_range
  exact (h.nodup_iff).mpr hr

/-- Every index in the canonical leaf order is a valid triangle index. -/
theorem leafOrder_lt (perm : List Nat) (n : Nat)
    (h : perm.Perm (List.range n)) : ∀ x ∈ perm, x < n := by
  intro x hx
  have hxr : x ∈ List.range n := h.mem_iff.mp hx
  exact List.mem_range.mp hxr

theorem leafOrder_length (perm : List Nat) (n : Nat)
    (h : perm.Perm (List.range n)) : perm.length = n := by
  rw [h.length_eq, List.length_range]

#print axioms rangeLeafIndices_eq_range'
#print axioms leafOrder_nodup
#print axioms leafOrder_lt
#print axioms leafOrder_length

end Tydra

namespace Tydra

/-- Leaf index ranges shifted by the adapter's `first_tri` base. -/
def rangeLeafIndicesShift (b : RangeBvh) (off : Nat) : List Nat :=
  (rangeBvhRanges b).flatMap fun r => List.range' (r.1 + off) r.2

theorem range'_map_add (s n off : Nat) :
    (List.range' s n).map (fun x => x + off) = List.range' (s + off) n := by
  induction n generalizing s with
  | zero => simp
  | succ n ih =>
      rw [List.range'_succ, List.map_cons]
      rw [ih (s + 1)]
      rw [List.range'_succ]
      congr 1
      ac_rfl

theorem flatMap_shift (rs : List (Nat × Nat)) (off : Nat) :
    rs.flatMap (fun r => (List.range' r.1 r.2).map (fun i => i + off)) =
      (rs.flatMap (fun r => List.range' r.1 r.2)).map (fun i => i + off) := by
  induction rs with
  | nil => simp
  | cons r rs ih =>
      simp only [List.flatMap_cons]
      rw [List.map_append, ih]

theorem rangeLeafIndicesShift_eq (b : RangeBvh) (off : Nat) :
    rangeLeafIndicesShift b off =
      (rangeLeafIndices b).map (fun i => i + off) := by
  unfold rangeLeafIndicesShift rangeLeafIndices
  simp only [← range'_map_add]
  exact flatMap_shift (rangeBvhRanges b) off

/-- `BuildPrototypeRtBvh` rebases every leaf by `first_tri`: the shifted leaf
    ranges partition `[s+first_tri, s+first_tri+c)` with no gaps or overlaps. -/
theorem rangeLeafIndicesShift_eq_range' (b : RangeBvh) (s c off : Nat)
    (h : RangeCovers b s c) :
    rangeLeafIndicesShift b off = List.range' (s + off) c := by
  rw [rangeLeafIndicesShift_eq, rangeLeafIndices_eq_range' b s c h,
    range'_map_add]

#print axioms rangeLeafIndicesShift_eq
#print axioms rangeLeafIndicesShift_eq_range'

end Tydra

namespace Tydra

/-- Triangle-space material ranges, as `(start, count)` pairs. -/
abbrev MaterialRange := Nat × Nat

/-- A list of ranges is contiguous from `s` with no gaps/overlaps. -/
def contiguousFrom : List MaterialRange → Nat → Prop
  | [], _ => True
  | (a, c) :: rest, s => a = s ∧ contiguousFrom rest (s + c)

def materialRangeTotal : List MaterialRange → Nat
  | [] => 0
  | (_, c) :: rest => c + materialRangeTotal rest

def materialRangeIndices (rs : List MaterialRange) : List Nat :=
  rs.flatMap fun r => List.range' r.1 r.2

/-- Contiguous material ranges tile exactly `[s, s + total)`. -/
theorem materialRanges_flat_range (rs : List MaterialRange) :
    ∀ s, contiguousFrom rs s →
      materialRangeIndices rs = List.range' s (materialRangeTotal rs) := by
  induction rs with
  | nil =>
      intro s h
      simp [materialRangeIndices, materialRangeTotal]
  | cons r rs ih =>
      intro s h
      cases r with
      | mk a c =>
        simp only [contiguousFrom] at h
        obtain ⟨haeq, hrest⟩ := h
        subst a
        simp only [materialRangeIndices, materialRangeTotal, List.flatMap_cons]
        change List.range' s c ++ materialRangeIndices rs =
          List.range' s (c + materialRangeTotal rs)
        rw [ih (s + c) hrest]
        have hc : s + 1 * c = s + c := by omega
        rw [← hc, List.range'_append]

#print axioms materialRanges_flat_range

end Tydra
