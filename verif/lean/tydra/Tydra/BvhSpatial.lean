/- Per-triangle AABB containment: the spatial invariant BVH leaves rely on.
   No `sorry`, no `partial`, no `unsafe`. -/
namespace Tydra

structure Aabb where
  lo : Int
  hi : Int

structure Aabb3 where
  x : Aabb
  y : Aabb
  z : Aabb

def contains (a : Aabb) (x : Int) : Prop := a.lo ≤ x ∧ x ≤ a.hi

def triangleAabb (a b c : Int) : Aabb :=
  ⟨min (min a b) c, max (max a b) c⟩

def triAabb3 (a b c : Int × Int × Int) : Aabb3 :=
  ⟨triangleAabb a.1 b.1 c.1,
   triangleAabb a.2.1 b.2.1 c.2.1,
   triangleAabb a.2.2 b.2.2 c.2.2⟩

def contains3 (a : Aabb3) (p : Int × Int × Int) : Prop :=
  contains a.x p.1 ∧ contains a.y p.2.1 ∧ contains a.z p.2.2

theorem triAabb3_contains_v0 (a b c : Int × Int × Int) :
    contains3 (triAabb3 a b c) a := by
  simp [contains3, triAabb3, contains, triangleAabb]
  omega

theorem triAabb3_contains_v1 (a b c : Int × Int × Int) :
    contains3 (triAabb3 a b c) b := by
  simp [contains3, triAabb3, contains, triangleAabb]
  omega

theorem triAabb3_contains_v2 (a b c : Int × Int × Int) :
    contains3 (triAabb3 a b c) c := by
  simp [contains3, triAabb3, contains, triangleAabb]
  omega

#print axioms triAabb3_contains_v0
#print axioms triAabb3_contains_v1
#print axioms triAabb3_contains_v2

end Tydra

namespace Tydra

/-- Nested AABBs: a query overlapping the child also overlaps the parent. -/
def aabbContains (parent child : Aabb) : Prop :=
  parent.lo ≤ child.lo ∧ child.hi ≤ parent.hi

def overlaps (a b : Aabb) : Prop :=
  a.lo ≤ b.hi ∧ b.lo ≤ a.hi

theorem child_overlap_parent (parent child query : Aabb)
    (h : aabbContains parent child) (hc : overlaps child query) :
    overlaps parent query := by
  unfold aabbContains at h
  unfold overlaps at hc ⊢
  omega

inductive Bvh where
  | leaf (tris : List Nat)
  | node (left right : Bvh)

namespace Bvh

theorem Perm.min?_eq_nat {xs ys : List Nat} (h : xs.Perm ys) :
    xs.min? = ys.min? := by
  cases hx : xs.min? with
  | none =>
      have hxs : xs = [] := List.min?_eq_none_iff.1 hx
      subst xs
      have hys : ys = [] := h.symm.eq_nil
      subst ys
      rfl
  | some a =>
      have hxa : a ∈ xs ∧ ∀ b, b ∈ xs → a ≤ b :=
        (List.min?_eq_some_iff.mp hx)
      have hya : a ∈ ys ∧ ∀ b, b ∈ ys → a ≤ b :=
        ⟨h.subset hxa.1, fun b hb => hxa.2 b (h.symm.subset hb)⟩
      exact (List.min?_eq_some_iff.mpr hya).symm

def flat : Bvh → List Nat
  | leaf ts => ts
  | node l r => flat l ++ flat r

def anyHit (hit : Nat → Bool) : Bvh → Bool
  | leaf ts => ts.any hit
  | node l r => anyHit hit l || anyHit hit r

theorem anyHit_flat (hit : Nat → Bool) (b : Bvh) :
    b.anyHit hit = b.flat.any hit := by
  induction b with
  | leaf ts => rfl
  | node l r ihl ihr =>
      simp [anyHit, flat, List.any_append, ihl, ihr]

/-- Closest-hit candidate set: recursive traversal produces the same hit
    multiset as the flattened triangle list (so the minimum t is identical). -/
def hits (hit : Nat → Option Nat) : Bvh → List Nat
  | leaf ts => ts.filterMap hit
  | node l r => hits hit l ++ hits hit r

theorem hits_flat_perm (hit : Nat → Option Nat) (b : Bvh) :
    (b.hits hit).Perm (b.flat.filterMap hit) := by
  induction b with
  | leaf ts => rfl
  | node l r ihl ihr =>
      simp [hits, flat, List.filterMap_append]
      exact ihl.append ihr

/-- Closest-hit t parity: recursive traversal and flat scan have the same
    minimum candidate value. -/
theorem closestT_eq (hit : Nat → Option Nat) (b : Bvh) :
    (b.hits hit).min? = (b.flat.filterMap hit).min? :=
  Perm.min?_eq_nat (hits_flat_perm hit b)

end Bvh

#print axioms child_overlap_parent
#print axioms Bvh.anyHit_flat
#print axioms Bvh.hits_flat_perm
#print axioms Bvh.closestT_eq

end Tydra


namespace Tydra
namespace Bvh

/-- Closest-hit candidate: strict `<` replacement during a left-to-right scan
    means the earliest candidate at the minimum `t` wins. -/
abbrev Cand := Nat × Nat

def choose : List Cand → Option Cand
  | [] => none
  | c :: cs =>
      match choose cs with
      | none => some c
      | some b => if b.1 < c.1 then some b else some c

theorem choose_eq_none : ∀ cs : List Cand, choose cs = none → cs = [] := by
  intro cs
  cases cs with
  | nil => intro _; rfl
  | cons c cs =>
      intro h
      cases hcs : choose cs with
      | none => simp [choose, hcs] at h
      | some b =>
          by_cases hlt : b.1 < c.1 <;> simp [choose, hcs, hlt] at h

theorem choose_mem : ∀ (cs : List Cand) (c : Cand),
    choose cs = some c → c ∈ cs := by
  intro cs
  induction cs with
  | nil => intro c h; simp [choose] at h
  | cons x xs ih =>
      intro c h
      cases hcs : choose xs with
      | none =>
          simp [choose, hcs] at h
          subst c
          exact List.mem_cons_self ..
      | some b =>
          by_cases hlt : b.1 < x.1
          · simp [choose, hcs, hlt] at h
            subst c
            exact List.mem_cons_of_mem _ (ih b hcs)
          · simp [choose, hcs, hlt] at h
            subst c
            exact List.mem_cons_self ..

theorem choose_min : ∀ (cs : List Cand) (c : Cand),
    choose cs = some c → ∀ d, d ∈ cs → c.1 ≤ d.1 := by
  intro cs
  induction cs with
  | nil => intro c h; simp [choose] at h
  | cons x xs ih =>
      intro c h d hd
      cases hcs : choose xs with
      | none =>
          simp [choose, hcs] at h
          subst c
          have hx : xs = [] := choose_eq_none xs hcs
          subst hx
          simp at hd
          subst d
          exact Nat.le_refl _
      | some b =>
          by_cases hlt : b.1 < x.1
          · simp [choose, hcs, hlt] at h
            subst c
            rcases List.mem_cons.mp hd with rfl | hd
            · exact Nat.le_of_lt hlt
            · exact ih b hcs d hd
          · simp [choose, hcs, hlt] at h
            subst c
            rcases List.mem_cons.mp hd with rfl | hd
            · exact Nat.le_refl _
            · exact Nat.le_trans (Nat.le_of_not_lt hlt) (ih b hcs d hd)

/-- Primitive identity beyond minimum-`t`: if the minimum-`t` candidate is
    unique, then any permutation of the candidate list (i.e. any BVH traversal
    order versus a flat scan) selects the same primitive. -/
theorem choose_prim_eq_of_perm (xs ys : List Cand) (h : xs.Perm ys)
    {cx cy : Cand} (hx : choose xs = some cx) (hy : choose ys = some cy)
    (huniq : ∀ d, d ∈ xs → d.1 = cx.1 → d.2 = cx.2) :
    cy.2 = cx.2 := by
  have hcx_mem : cx ∈ xs := choose_mem xs cx hx
  have hcy_mem_ys : cy ∈ ys := choose_mem ys cy hy
  have hcy_mem_xs : cy ∈ xs := h.symm.subset hcy_mem_ys
  have h1 : cx.1 ≤ cy.1 := choose_min xs cx hx cy hcy_mem_xs
  have h2 : cy.1 ≤ cx.1 := choose_min ys cy hy cx (h.subset hcx_mem)
  have hteq : cy.1 = cx.1 := Nat.le_antisymm h2 h1
  exact huniq cy hcy_mem_xs hteq

/-- Deterministic tie-break: when the head candidate is already at the
    minimum `t` (ties allowed), the left-to-right strict scan keeps the head. -/
theorem choose_head_min (c : Cand) (cs : List Cand)
    (h : ∀ d, d ∈ cs → c.1 ≤ d.1) : choose (c :: cs) = some c := by
  simp only [choose]
  cases hcs : choose cs with
  | none => simp
  | some b =>
      have hb : b ∈ cs := choose_mem cs b hcs
      have hle : c.1 ≤ b.1 := h b hb
      have hnot : ¬ b.1 < c.1 := Nat.not_lt.mpr hle
      simp [hnot]

/-- Non-unique minimum: two equidistant candidates select the earlier one. -/
theorem choose_tie_pair (c d : Cand) (hd : d.1 = c.1) :
    choose [c, d] = some c := by
  apply choose_head_min
  intro e he
  simp at he
  subst e
  exact Nat.le_of_eq hd.symm

/-- Under any traversal-order permutation (e.g. BVH node order versus a flat
    scan), the selected hit `t` is invariant. -/
theorem choose_t_eq_of_perm (xs ys : List Cand) (h : xs.Perm ys)
    {cx cy : Cand} (hx : choose xs = some cx) (hy : choose ys = some cy) :
    cy.1 = cx.1 := by
  have hcx_mem : cx ∈ xs := choose_mem xs cx hx
  have hcy_mem_ys : cy ∈ ys := choose_mem ys cy hy
  have hcy_mem_xs : cy ∈ xs := h.symm.subset hcy_mem_ys
  have h1 : cx.1 ≤ cy.1 := choose_min xs cx hx cy hcy_mem_xs
  have h2 : cy.1 ≤ cx.1 := choose_min ys cy hy cx (h.subset hcx_mem)
  exact Nat.le_antisymm h2 h1

/-- The primitive selected in a permuted order is still one of the original
    candidates (and is at the invariant minimum `t`). -/
theorem choose_perm_mem (xs ys : List Cand) (h : xs.Perm ys)
    {cx cy : Cand} (hx : choose xs = some cx) (hy : choose ys = some cy) :
    cy ∈ xs :=
  h.symm.subset (choose_mem ys cy hy)

/-- Ties are order-dependent: swapping two equidistant distinct candidates
    swaps the selected primitive, while `choose_t_eq_of_perm` keeps `t` fixed. -/
theorem choose_flip_prim (c d : Cand) (ht : d.1 = c.1) (hp : d.2 ≠ c.2) :
    choose [c, d] = some c ∧ choose [d, c] = some d := by
  constructor
  · exact choose_tie_pair c d ht
  · exact choose_tie_pair d c ht.symm

#print axioms choose_mem
#print axioms choose_min
#print axioms choose_prim_eq_of_perm
#print axioms choose_head_min
#print axioms choose_tie_pair
#print axioms choose_t_eq_of_perm
#print axioms choose_perm_mem
#print axioms choose_flip_prim

end Bvh
end Tydra
