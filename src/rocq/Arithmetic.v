From Stdlib Require Import Arith.PeanoNat Lia ZArith List.
(* Large nat literals use Rocq's standard of_num_uint notation. Keep the
   batch transcript reserved for assumptions, diagnostics and model data. *)
#[local] Set Warnings "-abstract-large-number".

(* Conversion follows the Ebi source operations. In particular, 0 + n and
   n * 1 are not convertible to an open variable n. The bridges below are
   available to auto, never to the translation of an explicit refl. *)
Fixpoint ebi_add (n m : nat) {struct m} : nat :=
  match m with
  | O => n
  | S k => S (ebi_add n k)
  end.

Fixpoint ebi_mul (n m : nat) {struct m} : nat :=
  match m with
  | O => O
  | S k => ebi_add (ebi_mul n k) n
  end.

Fixpoint ebi_sub (n m : nat) {struct m} : nat :=
  match m with
  | O => n
  | S k => Nat.pred (ebi_sub n k)
  end.

(* The proof of the bound must already type-check before conversion or
   arithmetic can expose subtraction, even when both sides are identical. *)
Definition ebi_index_sub (n m : nat) (_ : m <= n) : nat := ebi_sub n m.
Definition ebi_div (n m : nat) (_ : 0 < m) : nat := Nat.div n m.
Definition ebi_rem (n m : nat) (_ : 0 < m) : nat := Nat.modulo n m.

Lemma ebi_add_eq (n m : nat) : ebi_add n m = Nat.add n m.
Proof.
  induction m as [|k IH].
  - exact (eq_sym (Nat.add_0_r n)).
  - cbn [ebi_add]. rewrite IH, Nat.add_succ_r. reflexivity.
Qed.

Lemma ebi_mul_eq (n m : nat) : ebi_mul n m = Nat.mul n m.
Proof.
  induction m as [|k IH].
  - exact (eq_sym (Nat.mul_0_r n)).
  - cbn [ebi_mul]. rewrite ebi_add_eq, IH, Nat.mul_succ_r. reflexivity.
Qed.

Lemma ebi_sub_eq (n m : nat) : ebi_sub n m = Nat.sub n m.
Proof.
  induction m as [|k IH].
  - exact (eq_sym (Nat.sub_0_r n)).
  - cbn [ebi_sub]. rewrite IH, Nat.sub_succ_r. reflexivity.
Qed.

(* Obtain a returned bound only from the corresponding dependent result.
   The proof can itself mention a nested application. *)
Ltac ebi_project v :=
  let t := type of (proj2_sig v) in
  match goal with
  | [ _ : t |- _ ] => fail 1
  | _ => let h := fresh "Hbound" in pose proof (proj2_sig v) as h
  end.

Ltac ebi_auto :=
  first [ reflexivity | assumption
        (* Keep a canonical witness for subtraction by zero. Projecting a
           nested return before solving this trivial bound lets lia depend
           on the surrounding module during independent elaboration. *)
        | exact (Nat.le_0_l _)
        | repeat match goal with
            | |- context[proj1_sig ?v] => ebi_project v
            | H : context[proj1_sig ?v] |- _ => ebi_project v
            end;
          try unfold ebi_index_sub in *;
          repeat first [ rewrite ebi_add_eq in *
                       | rewrite ebi_mul_eq in *
                       | rewrite ebi_sub_eq in * ];
          lia ].
