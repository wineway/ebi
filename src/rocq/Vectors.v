Import ListNotations.
Polymorphic Fixpoint Fields (ts : list Type) : Type :=
  match ts with nil => unit | t::rest => (t * Fields rest)%type end.
Polymorphic Definition ETuple (ts : list Type) : Type := { tag : unit & Fields ts }.
Polymorphic Definition tuple (ts : list Type) (v : Fields ts) : ETuple ts :=
  existT (fun _ : unit => Fields ts) tt v.
Polymorphic Definition fields (ts : list Type) (v : ETuple ts) : Fields ts := projT2 v.

(* Compare heterogeneous tuples by reading their typed fields in order.
   Each inr records an arity before the children. Each inl consumes one
   integer leaf. This prefix encoding also distinguishes {} and {{}}. *)
Definition ebi_tuple_fields (xs : list (list (Z + nat))) : list (Z + nat) :=
  inr (length xs) :: List.concat xs.

Fixpoint ebi_tuple_eqb (xs ys : list (Z + nat)) : bool :=
  match xs, ys with
  | [], [] => true
  | inl a :: u, inl b :: v => andb (Z.eqb a b) (ebi_tuple_eqb u v)
  | inr a :: u, inr b :: v => andb (Nat.eqb a b) (ebi_tuple_eqb u v)
  | _, _ => false
  end.
