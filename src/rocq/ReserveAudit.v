(* The audit imports the generated EbiReserve language. Express the promised
   observation on that language independently of its valid, post, fits and
   permitted predicates. Even a theorem with the expected printed type cannot
   be reused if one of those predicates has been weakened. *)
From iris.program_logic Require adequacy.
From iris.prelude Require options.

Module EbiCheckReserve.
Import iris.program_logic.adequacy iris.prelude.options EbiReserve.

Definition contract (n requested reported owner site : nat)
                    (release : bool) (dropped : nat) : Prop :=
  ∀ e g,
    let c := Alloc requested reported owner site release dropped in
    let credit := quota e - occupied (others e) in
    let ready := S n ≤ max_size e ∧ S n ≤ credit ∧ fault e = None in
    let s := M e credit g None [] in
    adequate NotStuck c s (λ o t,
      (match value o with
       | Ok r a =>
           ready ∧ r = S n ∧ capacity a = r ∧
           key a = Handle (length (others e)) (S g) owner site ∧
           snapshot o = M e credit (S g) None [a]
       | Error why =>
           (match why with
            | TooLarge => max_size e < S n
            | OutOfQuota => S n ≤ max_size e ∧ credit < S n
            | Backing reason => S n ≤ max_size e ∧ S n ≤ credit ∧ fault e = Some reason
            end) ∧ snapshot o = s
       end) ∧ snapshot o = t) ∧
    sn erased_step ([c],s) ∧
    (∃ o t, rtc erased_step ([c],s) ([Done o],t)) ∧
    (ready →
      let a := Receipt (Handle (length (others e)) (S g) owner site) (S n) in
      let charged := M e (credit - S n) (S g) (Some a) [] in
      let returned := M e credit (S g) None [a] in
      next c s = Some (Drop (S n) (key a),charged) ∧
      rtc erased_step ([c],s) ([Done (Exit (Ok (S n) a) returned)],returned)).

Definition same_contract : @EbiReserve.valid = @contract := eq_refl.
End EbiCheckReserve.
