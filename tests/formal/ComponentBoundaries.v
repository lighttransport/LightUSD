(* SPDX-License-Identifier: Apache-2.0 *)
From Stdlib Require Import List Lia.
From Stdlib Require Import ZArith.
Import ListNotations.

(* Strongest authored scalar opinion over contiguous PCP batches. *)
Fixpoint strongest {A : Type} (opinions : list (option A)) :=
  match opinions with
  | [] => None
  | None :: rest => strongest rest
  | Some x :: _ => Some x
  end.

Lemma split_opinions {A : Type} (a b : list (option A)) :
  strongest (a ++ b) =
    match strongest a with Some x => Some x | None => strongest b end.
Proof.
  induction a as [|x xs IH]. reflexivity.
  destruct x. reflexivity. exact IH.
Qed.

Example authored_false : strongest [None; Some false; Some true] = Some false.
Proof. reflexivity. Qed.

Lemma nested_span (start len offset count capacity : nat) :
  start + len <= capacity -> offset + count <= len ->
  start + offset + count <= capacity.
Proof. lia. Qed.

Lemma heap_isolation (src dst handle other : nat) :
  src <> dst -> (src, handle) <> (dst, other).
Proof. intros H E. inversion E. contradiction. Qed.

(* The top four bits of a 64-bit source range hash fit in the shard table. *)
Lemma shard_bound (word : Z) :
  (0 <= word < 2^64 -> 0 <= word / 2^60 < 16)%Z.
Proof. intros H. split. apply Z.div_pos; lia. apply Z.div_lt_upper_bound; lia. Qed.

(* Backward shift across a circular probe cluster. *)
Definition probe_distance (cap home slot : nat) :=
  if le_dec home slot then slot - home else cap - home + slot.

Lemma shift_criterion (cap home hole row : nat) :
  home < cap -> hole < cap -> row < cap ->
  (probe_distance cap home hole < probe_distance cap home row <->
    (home <= hole /\ hole < row) \/
    (row < home /\ (home <= hole \/ hole < row))).
Proof.
  unfold probe_distance. destruct (le_dec home hole), (le_dec home row); lia.
Qed.

Lemma growth_leaves_hole (quarters count : nat) :
  0 < quarters -> count <= quarters * 3 -> count < quarters * 4.
Proof. lia. Qed.

Lemma value_block_address (row blocks : nat) :
  row < blocks * 1024 ->
  row / 1024 < blocks /\ row mod 1024 < 1024 /\
  row / 1024 * 1024 + row mod 1024 = row.
Proof.
  intros H. split.
  - pose proof (Nat.div_mod row 1024 ltac:(lia)). lia.
  - split. apply Nat.mod_upper_bound. lia.
    rewrite Nat.mul_comm. symmetry. apply Nat.div_mod. lia.
Qed.

Lemma spec_span_fits (used len : nat) :
  used <= 32 -> len <= 32 ->
  let start := if le_dec len (32 - used) then used else 0 in
  start + len <= 32 /\ (start = used \/ start = 0).
Proof. intros H N. destruct (le_dec len (32 - used)); cbn; lia. Qed.

Definition authored {A : Type} (x : option A) :=
  match x with Some _ => true | None => false end.

Lemma seal_opinions {A : Type} (xs : list (option A)) :
  strongest (filter authored xs) = strongest xs.
Proof.
  induction xs as [|[x|] xs IH]. reflexivity. reflexivity. exact IH.
Qed.

Lemma fill_use_exclusive (visits : nat) :
  Nat.min visits 2 = 1 <-> visits = 1.
Proof. lia. Qed.

(* USDC list header flags in worker replay order. *)
Definition crate_runs (h : nat) :=
  map (fun bit => Nat.eqb ((h / bit) mod 2) 1) [2; 4; 32; 64; 8; 16].

Lemma crate_edit_runs (a pre post del ord : bool) :
  crate_runs ((if a then 4 else 0) + (if pre then 32 else 0) +
              (if post then 64 else 0) + (if del then 8 else 0) +
              (if ord then 16 else 0)) = [false; a; pre; post; del; ord].
Proof. destruct a, pre, post, del, ord; reflexivity. Qed.

Lemma crate_explicit_runs (items : bool) :
  crate_runs (if items then 3 else 1) =
  [items; false; false; false; false; false].
Proof. destruct items; reflexivity. Qed.

(* Three reversals exchange the runs without changing order within either. *)
Lemma merge_rotation {A : Type} (left right : list A) :
  rev (rev left ++ rev right) = right ++ left.
Proof. rewrite rev_app_distr, !rev_involutive. reflexivity. Qed.

Lemma merge_split (a mid b : nat) (ha : a <= mid) (hb : mid <= b) :
  let split := a + (b - mid) in
  a <= split /\ split <= b /\ b - split = mid - a.
Proof. cbn. lia. Qed.

(* A worker reporting a resource failure takes precedence over decode
   failures, independent of the order in which the workers finish. *)
Inductive read_outcome := read_ok | read_invalid | read_limit.
Definition merged_read (rows : list (bool * bool)) :=
  if existsb fst rows then read_limit
  else if existsb snd rows then read_invalid else read_ok.

Lemma worker_limit_wins (before after : list (bool * bool)) (decode : bool) :
  merged_read (before ++ (true, decode) :: after) = read_limit.
Proof.
  unfold merged_read. rewrite existsb_app. simpl.
  destruct (existsb fst before); reflexivity.
Qed.
