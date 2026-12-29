(* SPDX-License-Identifier: Apache-2.0 *)
From Stdlib Require Import Arith Lia List Bool.

(* Directory entries include symlinks, independent of their targets. *)
Fixpoint acquire (occupied : nat -> bool) (ps : list nat) : option nat :=
  match ps with
  | nil => None
  | p :: rest => if occupied p then acquire occupied rest else Some p
  end.

Lemma exclusive occupied ps p :
  acquire occupied ps = Some p -> occupied p = false.
Proof.
  induction ps as [|q qs IH]; simpl; [discriminate|].
  destruct (occupied q) eqn:E; [apply IH|].
  intro H. inversion H. subst. exact E.
Qed.

Definition publish {A : Type} (old new : A) (stage : option nat) (ok : bool) :=
  match stage with
  | None => old
  | Some _ => if ok then new else old
  end.

Lemma preserved {A : Type} (old new : A) stage ok :
  stage = None \/ ok = false -> publish old new stage ok = old.
Proof. destruct stage, ok; simpl; intuition discriminate. Qed.

Definition reserveRun used run cap := used + Nat.min run (cap - used).

Lemma drawBudget resident limit stride used run :
  stride > 0 -> resident <= limit -> used <= (limit - resident) / stride ->
  resident + reserveRun used run ((limit - resident) / stride) * stride <= limit.
Proof.
  intros S F U.
  assert (B : reserveRun used run ((limit - resident) / stride)
              <= (limit - resident) / stride) by (unfold reserveRun; lia).
  pose proof (Nat.mul_le_mono_r _ _ stride B).
  pose proof (Nat.Div0.mul_div_le (limit - resident) stride).
  nia.
Qed.

Definition charge p n t i j (mirror : bool) :=
  4 * (p + n + t + if mirror then i + j else 0).

Lemma mirroredFits resident limit p n t i j :
  resident + charge p n t i j true <= limit ->
  resident + charge p n t i j false + 4*i + 4*j <= limit.
Proof. unfold charge. simpl. lia. Qed.

(* Interned source and owner paths. Placement is the owner-local draw index. *)
Definition key (source owner outer placement : nat) :=
  (source, owner, outer, placement).

Lemma distinct s a b i j p q :
  a <> b \/ p <> q -> key s a i p <> key s b j q.
Proof. unfold key. intros H E. inversion E. subst. intuition. Qed.

Definition Table := (list nat * list (list nat))%type.
Definition send (related : bool) (a b : Table) := related = true \/ a <> b.

Lemma propagate r a b :
  fst a <> fst b \/ snd a <> snd b -> send r a b.
Proof. intro H. right. intro E. subst. intuition. Qed.

(* Distances in units of TP_EPSILON. Input direction is B-to-A. *)
Definition contact {A : Type} (d : nat) (normalized fallback : A) :=
  if 1 <? d then normalized else fallback.

Lemma reliable {A : Type} d (n f : A) : 1 < d -> contact d n f = n.
Proof. intro H. apply Nat.ltb_lt in H. unfold contact. rewrite H. reflexivity. Qed.

Example small_separation : contact 50 true false = true.
Proof. reflexivity. Qed.
