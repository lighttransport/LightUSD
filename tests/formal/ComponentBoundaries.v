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
