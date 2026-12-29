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
