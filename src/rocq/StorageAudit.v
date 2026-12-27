(* Restate observable obligations in a fresh module after the source program
   has been checked. Refer to concrete state constructors instead of using
   the generator's admission, transition, refund and postcondition helpers. *)
From Stdlib Require Import List ZArith.
From iris.program_logic Require adequacy.
From iris.prelude Require options.

Module EbiCheckStorage.
Import iris.program_logic.adequacy iris.prelude.options EbiStorage.

Definition reaches (c : cmd) (s : mem) (r : answer) (t : mem) :=
  adequate NotStuck c s (λ o u, o = Exit r t ∧ snapshot o = u) ∧
  sn erased_step ([c],s) ∧ rtc erased_step ([c],s) ([Done (Exit r t)],t).

Definition free_budget e := quota e - occupied (frame e).
Definition begin_allocation (p : sites) (n : nat) (op : work)
                            (ok : environment → nat → cmd → mem → Prop) :=
  ∀ e g, let s := M e (free_budget e) g None [] in
    let c := Alloc p n op in
    let refuse := λ why, reaches c s (AllocationError why) s in
    if Nat.leb n (limit e) then
      if Nat.leb n (free_budget e) then
        match injection e with AllocFailed why => refuse why | _ => ok e g c s end
      else refuse OutOfQuota
    else refuse TooLarge.

Definition object p e g k n data :=
  Block (Handle (pid e) (length (frame e)) (S g) (holder p))
        (S (fold_right Nat.max g (map storage (frame e)))) k n data.

Definition separate :=
  ∀ e g b, In b (frame e) → storage b < S (fold_right Nat.max g (map storage (frame e))).

Definition distinct s :=
  match live s with
  | Some b => ∀ x, In x (frame (ambient s)) → storage b ≠ storage x
  | None => True
  end.

Definition owner_run c s a t := reaches c s a t ∧ (distinct s → distinct t).

(* Recount from the event constructors. Neither the amount carried by the
   contract nor the generator's cost functions are used to count effects. *)
Definition recount (history : list event) :=
  fold_right (λ ev m,
    let '(Charges writes drops copies saved sent) := m in
    match ev with
    | Created _ _ => m
    | Loaded _ b =>
        let size := match format b with
                    | Raw => length (fields b)
                    | Cell t => fold_right Nat.add 0 (widths t)
                    end in
        Charges writes drops (S copies) (saved + size) sent
    | Changed _ _ d =>
        let size := match d with
                    | ByteWrite _ xs => length xs
                    | CellWrite parts => fold_right (λ part n, fst (snd part) + n) 0 parts
                    end in
        Charges (S writes) drops copies saved (sent + size)
    | Released _ _ => Charges writes (S drops) copies saved sent
    end) (Charges 0 0 0 0 0) history.

Definition checked_update p expected amount c s r t :=
  owner_run c s r t ∧
  ∀ tail u o, rtc erased_step ([c],s) (Done o :: tail,u) →
    match live s with
    | None => False
    | Some original =>
        epoch s = generation (key original) ∧ epoch u = epoch s ∧
        match value o,live u with
        | Returned h,Some b =>
            h = key original ∧ key b = h ∧ storage b = storage original ∧
            capacity b = capacity original ∧ format b = format original ∧
            log u = [Changed (commit p) b expected] ∧
            recount (log u) = Charges 1 0 0 0 amount
        | Trap,None | Badmatch,None =>
            log u = [Released (cleanup p) original] ∧
            recount (log u) = Charges 0 1 0 0 0
        | _,_ => False
        end
    end.

Definition write p off :=
  cleanup p = holder p ∧
  ((∀ old data : list nat, off + length data ≤ length old →
     let new := firstn off old ++ data ++ skipn (off + length data) old in
     length new = length old ∧ firstn off new = firstn off old ∧
     firstn (length data) (skipn off new) = data ∧
     skipn (off + length data) new = skipn (off + length data) old) ∧
   (∀ (old : list (option nat)) (data : list nat), off + length data ≤ length old →
      let code := λ (x : option nat), match x with None => 0 | Some v => S v end in
      let visible := λ (x : nat), match x with 0 => false | S _ => true end in
      let source := map code old in
      let input := map S data in
      let target := firstn off source ++ input ++ skipn (off + length input) source in
      target = map code (firstn off old ++ map (@Some nat) data ++
                         skipn (off + length data) old) ∧
      map visible target = firstn off (map visible source) ++ repeat true (length data) ++
                           skipn (off + length data) (map visible source))) ∧
  ∀ e g backing old data, length old ≤ free_budget e →
    let h := Handle (pid e) (length (frame e)) g (holder p) in
    let b := Block h backing Raw (length old) old in
    let before := M e (free_budget e - length old) g (Some b) [] in
    let lost := M e (free_budget e) g None [Released (holder p) b] in
    let change := ByteWrite off data in
    let run := checked_update p change (length data) (Write p off data false) before in
    if Nat.leb (off + length data) (length old) then
      let value := firstn off old ++ data ++ skipn (off + length data) old in
      let after := Block h backing Raw (length old) value in
      match injection e with
      | StoreFailed => run Trap lost
      | _ => run (Returned h)
               (M e (free_budget e - length old) g (Some after) [Changed (commit p) after change])
      end
    else run Badmatch lost.

Definition in_range (w v : nat) := (Z.of_nat v < 2 ^ (8 * Z.of_nat w))%Z.

Definition replace_cell p t n :=
  t = canonical (nominal t) (widths t) ∧ n = bytes t ∧ cleanup p = holder p ∧
  (forallb (λ w, Nat.eqb w 1 || Nat.eqb w 4) (widths t) = true) ∧
  (∀ xs, fits (widths t) xs = true ↔ Forall2 in_range (widths t) xs) ∧
  ∀ e g backing old data, n ≤ free_budget e →
    Forall2 in_range (widths t) old → Forall2 in_range (widths t) data →
    let h := Handle (pid e) (length (frame e)) g (holder p) in
    let initial := Block h backing (Cell t) (bytes t) old in
    let target := Block h backing (Cell t) (bytes t) data in
    let before := M e (free_budget e - n) g (Some initial) [] in
    let change := CellWrite (combine (offsets t) (combine (widths t) data)) in
    let run := checked_update p change (fold_right Nat.add 0 (widths t)) (Replace p t data) before in
    match injection e with
    | StoreFailed => run Trap (M e (free_budget e) g None [Released (holder p) initial])
    | _ => run (Returned h)
             (M e (free_budget e - n) g (Some target) [Changed (commit p) target change])
    end.

Definition swap p t n field :=
  t = canonical (nominal t) (widths t) ∧ n = bytes t ∧ cleanup p = holder p ∧
  (match field with None => length (widths t) = 1 | Some i => i < length (widths t) end) ∧
  (forallb (λ w, Nat.eqb w 1 || Nat.eqb w 4) (widths t) = true) ∧ separate ∧
  (∀ old input w, Forall2 in_range (widths t) old →
     let i := match field with Some k => k | None => 0 end in
     nth_error (widths t) i = Some w → in_range w input →
     let new := match field with
                | None => [input]
                | Some k => firstn k old ++ [input] ++ skipn (S k) old end in
     Forall2 in_range (widths t) new ∧ nth_error new i = Some input ∧
     (∀ j, j ≠ i → nth_error new j = nth_error old j)) ∧
  ∀ old input, begin_allocation p n (Swap t old field input) (λ e g c s,
    let new := match field with
               | None => [input]
               | Some i => firstn i old ++ [input] ++ skipn (S i) old end in
    let a := object p e g (Cell t) (bytes t) old in
    let b := object p e g (Cell t) (bytes t) new in
    let exit := λ r history, reaches c s r (M e (free_budget e) (S g) None history) in
    let made := Created (acquire p) a in
    let read := Loaded (load p) a in
    let change := CellWrite (combine (offsets t) (combine (widths t) new)) in
    let moved := [Released (consume p) b; Changed (commit p) b change; read; made] in
    match injection e with
    | ReadFailed => exit Trap [Released (holder p) a; made]
    | StoreFailed => exit Trap [Released (holder p) a; read; made]
    | ConsumeFailed => exit Trap moved
    | _ => exit (match field with None => Pair old new | Some _ => Updated new end) moved
    end).

Definition encode p n :=
  cleanup p = holder p ∧ separate ∧
  (∀ data : list nat, length data ≤ n →
     let pad := repeat 0 n in
     let new := data ++ skipn (length data) pad in
     length new = n ∧ firstn (length data) new = data ∧
     skipn (length data) new = skipn (length data) pad) ∧
  ∀ data, begin_allocation p n (Encode data) (λ e g c s,
    let a := object p e g Raw n (repeat 0 n) in
    let result := data ++ skipn (length data) (repeat 0 n) in
    let b := object p e g Raw n result in
    let exit := λ r history, reaches c s r (M e (free_budget e) (S g) None history) in
    let made := Created (acquire p) a in
    let fail := [Released (holder p) a; made] in
    let done := [Released (consume p) b; Changed (commit p) b (ByteWrite 0 data); made] in
    if Nat.leb (length data) n then
      match injection e with
      | StoreFailed => exit Trap fail
      | ConsumeFailed => exit Trap done
      | _ => exit (Encoded result) done
      end
    else exit Bounds fail).

Definition same_replace : @EbiStorage.replace_contract = @replace_cell := eq_refl.
Definition same_write : @EbiStorage.write_contract = @write := eq_refl.
Definition same_swap : @EbiStorage.swap_contract = @swap := eq_refl.
Definition same_encode : @EbiStorage.encode_contract = @encode := eq_refl.
End EbiCheckStorage.
