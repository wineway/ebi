(* Independent specification witnesses for R01, R02, R03 and R12.
   They also cover examples beyond the current executable proof fragment. *)
From Stdlib Require Import Arith.PeanoNat Lists.List.
Import ListNotations.
Scheme All for list.

Inductive Term : Type :=
| scalar (value : nat)
| tuple (entries : list Term).

Inductive Fields : nat -> Type :=
| noFields : Fields 0
| addField : forall {n}, Term -> Fields n -> Fields (S n).

Fixpoint entries {n} (xs : Fields n) : list Term :=
  match xs with
  | noFields => []
  | addField x rest => x :: entries rest
  end.

Theorem tupleArity {n} (xs : Fields n) : length (entries xs) = n.
Proof. induction xs; simpl; congruence. Qed.

Definition oneField := addField (scalar 1) noFields.
Definition pairFields := addField (scalar 2) (addField (scalar 3) noFields).
Definition tripleFields := addField (scalar 1) pairFields.
Definition nestedFields := addField (scalar 1) (addField (tuple (entries pairFields)) noFields).

Theorem singleton_ne_scalar (x : Term) (n : nat) :
  tuple [x] <> scalar n.
Proof. discriminate. Qed.

Theorem triple_ne_nested (a b c d e f : Term) :
  tuple [a; b; c] <> tuple [d; tuple [e; f]].
Proof. discriminate. Qed.

Theorem encodedTriple : tuple (entries tripleFields) <> tuple (entries nestedFields).
Proof. apply triple_ne_nested. Qed.

Theorem encodedSingleton : tuple (entries oneField) <> scalar 1.
Proof. apply singleton_ne_scalar. Qed.

Theorem encodedDouble : tuple [tuple (entries oneField)] <> tuple (entries oneField).
Proof. discriminate. Qed.

Theorem encodedEqual : tuple (entries nestedFields) = tuple [scalar 1; tuple [scalar 2; scalar 3]].
Proof. reflexivity. Qed.

Definition pureDiff (f : unit -> nat) := f tt - f tt.
Theorem pureDiff_zero (f : unit -> nat) : pureDiff f = 0.
Proof. apply Nat.sub_diag. Qed.
Theorem oneRef_zero : pureDiff (fun _ => 1) = 0.
Proof. reflexivity. Qed.
Theorem unary_zero (f : nat -> nat) : f 0 - f 0 = 0.
Proof. apply Nat.sub_diag. Qed.

Definition guarded (i : nat) : option {x : nat | x < 1} :=
  match Nat.ltb_spec0 i 1 with
  | ReflectT _ h => Some (exist _ i h)
  | ReflectF _ _ => None
  end.
Theorem guarded_first : option_map (@proj1_sig nat (fun x => x < 1)) (guarded 0) = Some 0.
Proof. unfold guarded. destruct (Nat.ltb_spec0 0 1) as [h|h]; [reflexivity|exfalso; exact (h (Nat.lt_0_succ 0))]. Qed.
Theorem guarded_second : guarded 1 = None.
Proof. unfold guarded. destruct (Nat.ltb_spec0 1 1) as [h|h]; [exfalso; exact (Nat.lt_irrefl 1 h)|reflexivity]. Qed.

Definition indexSub (a b : nat) (_ : b <= a) : nat := a - b.
Theorem subExact (a b : nat) (h : b <= a) : indexSub a b h + b = a.
Proof. apply Nat.sub_add. exact h. Qed.
Theorem no_unchecked_sub : ~ (forall n : nat, n <= 0).
Proof. intros h. specialize (h 1). inversion h. Qed.

Print Assumptions tupleArity.
Print Assumptions singleton_ne_scalar.
Print Assumptions triple_ne_nested.
Print Assumptions encodedTriple.
Print Assumptions encodedSingleton.
Print Assumptions encodedDouble.
Print Assumptions encodedEqual.
Print Assumptions pureDiff_zero.
Print Assumptions oneRef_zero.
Print Assumptions unary_zero.
Print Assumptions guarded_first.
Print Assumptions guarded_second.
Print Assumptions subExact.
Print Assumptions no_unchecked_sub.
