(* Independent mathematics for M01, separate from all generated modules.
   The two groups cover the unsafe bound and disjunctive membership.
   Negative conversion tests use Fail only in this standalone fixture. *)
From Stdlib Require Import Arith.PeanoNat.

Module Bounds.
Definition SourceBound := forall n m i : nat, i < n \/ i < m -> i < n.
Definition ReversedBound := forall n m i : nat, i < m \/ i < n -> i < n.

Theorem sameDomain : SourceBound <-> ReversedBound.
Proof.
  split; intros bound n m i h; apply (bound n m i); now apply or_comm.
Qed.

Theorem sourceFalse : ~ SourceBound.
Proof.
  intros bound.
  exact (Nat.lt_irrefl 0 (bound 0 1 0 (or_intror (Nat.lt_0_succ 0)))).
Qed.

Theorem reversedFalse : ~ ReversedBound.
Proof. exact (fun h => sourceFalse (proj2 sameDomain h)). Qed.

Theorem narrowedProof (n m i : nat) (h : i < n) : i < n.
Proof. exact h. Qed.

Theorem validForBoth (n m i : nat) (h : i < n \/ i < m) : i < n + m.
Proof.
  destruct h as [hn|hm].
  - exact (Nat.lt_le_trans i n (n + m) hn (Nat.le_add_r n m)).
  - exact (Nat.lt_le_trans i m (n + m) hm (Nat.le_add_l m n)).
Qed.

Definition GrowingBound := forall n i : nat, i < n \/ i < n + 1 -> i < n.
Theorem growingFalse : ~ GrowingBound.
Proof.
  intros bound.
  exact (Nat.lt_irrefl 1 (bound 1 1 (or_intror (Nat.lt_succ_diag_r 1)))).
Qed.

Theorem growingUpperBound (n i : nat) (h : i < n \/ i < n + 1) : i <= n.
Proof.
  destruct h as [hn|hs].
  - now apply Nat.lt_le_incl.
  - rewrite Nat.add_1_r in hs. now apply Nat.lt_succ_r.
Qed.

Definition SubPremise := forall n m i : nat, i < n \/ i < m -> i <= n.
Theorem subPremiseFalse : ~ SubPremise.
Proof.
  intros sub.
  exact (Nat.nle_succ_diag_l 0 (sub 0 2 1 (or_intror (Nat.lt_succ_diag_r 1)))).
Qed.

(* Model the source reduction direction independently of library Nat.add. *)
Fixpoint add (a b : nat) {struct b} : nat :=
  match b with O => a | S k => S (add a k) end.
Fixpoint mul (a b : nat) {struct b} : nat :=
  match b with O => O | S k => add (mul a k) a end.

Definition rightAdd (n : nat) : add n 0 = n := eq_refl n.
Fail Definition wrongLeft (n : nat) : add 0 n = n := eq_refl n.
Fail Definition wrongRight (n : nat) : n = add 0 n := eq_refl n.
Fail Definition wrongMul (n : nat) : mul n 1 = n := eq_refl n.

Theorem leftAdd (n : nat) : add 0 n = n.
Proof. induction n as [|k ih]; cbn; [reflexivity | now rewrite ih]. Qed.
Definition directSource (n : nat) : n = add 0 n := eq_sym (leftAdd n).
Definition argumentSource (n : nat) : add 0 n = n := leftAdd n.
Definition mulSource (n : nat) : mul n 1 = n := leftAdd n.

Print Assumptions sameDomain.
Print Assumptions sourceFalse.
Print Assumptions reversedFalse.
Print Assumptions narrowedProof.
Print Assumptions validForBoth.
Print Assumptions growingFalse.
Print Assumptions growingUpperBound.
Print Assumptions subPremiseFalse.
Print Assumptions rightAdd.
Print Assumptions leftAdd.
Print Assumptions directSource.
Print Assumptions argumentSource.
Print Assumptions mulSource.
End Bounds.

Module UnionChecks.
Definition Member (n m i : nat) := i < n \/ i < m.
Theorem comm (n m i : nat) : Member n m i <-> Member m n i.
Proof. apply or_comm. Qed.

Definition leftOnly : Member 1 0 0 := or_introl (Nat.lt_0_succ 0).
Definition rightOnly : Member 0 1 0 := or_intror (Nat.lt_0_succ 0).
Theorem neither : ~ Member 1 1 1.
Proof. intros [h|h]; exact (Nat.lt_irrefl _ h). Qed.
Theorem empty : ~ Member 0 0 0.
Proof. intros [h|h]; exact (Nat.lt_irrefl _ h). Qed.

Definition sum (n m i : nat) (h : Member n m i) : i < n + m :=
  Bounds.validForBoth n m i h.
Definition bothOrders : 0 < 0 + 1 /\ 0 < 1 + 0 :=
  conj (sum 0 1 0 rightOnly) (sum 1 0 0 leftOnly).

(* Reflexivity of the conclusion cannot discharge the missing argument. *)
Definition identity (n m i : nat) (_ : Member n m i) : i = i := eq_refl i.
Fail Definition invalidCall : 1 = 1 := identity 1 1 1 leftOnly.
Fail Definition emptyCall : 0 = 0 := identity 0 0 0 rightOnly.
Definition callChecks : 0 = 0 /\ 0 = 0 :=
  conj (identity 0 1 0 rightOnly) (identity 1 0 0 leftOnly).

Print Assumptions comm.
Print Assumptions leftOnly.
Print Assumptions rightOnly.
Print Assumptions neither.
Print Assumptions empty.
Print Assumptions sum.
Print Assumptions bothOrders.
Print Assumptions identity.
Print Assumptions callChecks.
End UnionChecks.
