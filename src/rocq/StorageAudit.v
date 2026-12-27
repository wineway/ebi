(* Restate observable obligations in a fresh module after the source program
   has been checked. Refer to concrete state constructors instead of using
   the generator's admission, transition, refund and postcondition helpers. *)
From Stdlib Require Import List ZArith.
From iris.proofmode Require proofmode.
From iris.program_logic Require ownp adequacy.
From iris.prelude Require options.

Module EbiCheckStorage.
Import iris.proofmode.proofmode iris.program_logic.ownp.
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

Definition spans off :=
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
                           skipn (off + length data) (map visible source))).

Definition write p off :=
  cleanup p = holder p ∧ spans off ∧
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

Definition write_at p :=
  ∀ arg : Z, (0 ≤ arg < 2 ^ 64)%Z →
    Z.of_nat (Z.to_nat arg) = arg ∧
    (∀ size capacity : nat,
      (if Z.leb arg (Z.of_nat capacity)
       then Z.leb (Z.of_nat size) (Z.of_nat capacity - arg)
       else false) = Nat.leb (Z.to_nat arg + size) capacity) ∧
    write p (Z.to_nat arg).

(* Reconstruct the permission obligations separately from the split and
   rejoin proof. An entire view still cannot manufacture authority. *)
Section Permissions.
  Context `{!EbiRead.readG Σ}.
  Definition fractions : Prop :=
    (∀ γ q1 q2 xs, EbiRead.view γ (q1 + q2) xs ⊣⊢
                  EbiRead.view γ q1 xs ∗ EbiRead.view γ q2 xs) ∧
    (∀ γ q1 q2 xs ys, EbiRead.view γ q1 xs -∗ EbiRead.view γ q2 ys -∗ ⌜xs = ys⌝) ∧
    (∀ γ q xs ys, EbiRead.control γ xs -∗ EbiRead.view γ q ys -∗ ⌜xs = ys⌝) ∧
    (∀ γ xs ys, EbiRead.control γ xs -∗ EbiRead.control γ ys -∗ False) ∧
    (∀ γ q xs ys, EbiRead.view γ q xs -∗ EbiRead.control γ ys -∗
                  EbiRead.view γ 1 ys -∗ False) ∧
    (∀ q xs ys, (q ≤ 1)%Qp → ¬ (∀ γ, EbiRead.view γ q xs ⊢ |==> EbiRead.control γ ys)) ∧
    (∀ γ q xs ys, EbiRead.control γ xs -∗ EbiRead.view γ q xs -∗
                  (EbiRead.view γ q xs -∗ |==> EbiRead.control γ ys) -∗ False) ∧
    (∀ q1 q2 xs ys, (q1 ≤ 1)%Qp → xs ≠ ys →
        ¬ (∀ γ, EbiRead.view γ q1 xs ⊢ |==> EbiRead.view γ q2 ys)).
End Permissions.

Definition description b :=
  let h := key b in
  process h :: slot h :: generation h :: owner h :: storage b :: capacity b :: fields b.

Section ReturnRights.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.
  Definition read_only (c : cmd) (s : mem) (r : answer) (b : block) :=
    let bytes := description b in
    ∀ γ q, ownP s ∗ EbiRead.view γ q bytes ⊢
      WP c {{ o, ⌜o = Exit r s⌝ ∗ ownP s ∗ EbiRead.view γ q bytes }}.
  Definition control_returned (c : cmd) (s : mem) (r : answer) (b : block) :=
    let bytes := description b in
    ∀ γ observed, ownP s ∗ EbiRead.control γ bytes ∗ EbiRead.view γ 1 observed ⊢
      WP c {{ o, ⌜o = Exit r s ∧ observed = bytes⌝ ∗ ownP s ∗
                 EbiRead.control γ bytes ∗ EbiRead.view γ 1 bytes }}.
End ReturnRights.

Definition unchanged c s r b :=
  live s = Some b ∧ format b = Raw ∧
  (∀ Σ (G : ownPGS L Σ) (R : EbiRead.readG Σ),
    @read_only Σ G R c s r b ∧ @control_returned Σ G R c s r b) ∧
  reaches c s r s.

Definition read_at r :=
  let p := source r in let a := buffer_arg r in let i := offset_arg r in let n := size_arg r in
  let bound := λ x, Nat.ltb 0 (formal_binding x) && Nat.eqb (formal_binding x) (actual_binding x) in
  (Nat.ltb 0 (holder p) && Nat.ltb 0 (loan r) && Nat.eqb (acquire p) (formal_id a) &&
   Nat.eqb (commit p) 0 && Nat.eqb (consume p) 0 && Nat.eqb (cleanup p) 0 &&
   bound a && bound i && bound n &&
   negb (Nat.eqb (formal_binding a) (formal_binding i)) &&
   negb (Nat.eqb (formal_binding i) (formal_binding n)) &&
   negb (Nat.eqb (formal_binding a) (formal_binding n)) &&
   Nat.ltb 0 (formal_id a) && Nat.ltb (formal_id a) (formal_id i) &&
   Nat.ltb (formal_id i) (formal_id n) && Nat.ltb (formal_id n) (load p) &&
   Nat.ltb (load p) (occurrence a) && Nat.ltb (occurrence a) (occurrence i) &&
   Nat.ltb (occurrence i) (occurrence n)) = true ∧
  (∀ Σ (R : EbiRead.readG Σ), @fractions Σ R) ∧
  ∀ pos size : Z, (0 ≤ pos < 2 ^ 64)%Z → (0 ≤ size < 2 ^ 64)%Z →
    let off := Z.to_nat pos in let len := Z.to_nat size in
    Z.of_nat off = pos ∧ Z.of_nat len = size ∧
    (∀ cap : nat, (if Z.leb pos (Z.of_nat cap)
                   then Z.leb size (Z.of_nat cap - pos) else false) = Nat.leb (off + len) cap) ∧
    ∀ e g backing (old : list (option nat)), length old ≤ free_budget e →
      let code := λ (x : option nat), match x with None => 0 | Some v => S v end in
      let h := Handle (pid e) (length (frame e)) g (holder p) in
      let b := Block h backing Raw (length old) (map code old) in
      let before := M e (free_budget e - length old) g (Some b) [] in
      let done := λ a, unchanged (Snapshot r off len) before a b in
      let portion := firstn len (skipn off old) in
      if Nat.leb (off + len) (length old) then
        if forallb (λ x, match x with None => false | Some _ => true end) portion then
          let data := map (λ x, match x with None => 0 | Some v => v end) portion in
          length data = len ∧ map (@Some nat) data = portion ∧
          match injection e with
          | ReadFailed => done SnapshotFailed
          | _ =>
              let copy := S (fold_right Nat.max backing (map storage (frame e))) in
              backing < copy ∧ (∀ other, In other (frame e) → storage other < copy) ∧
              done (Copied copy data)
          end
        else In None portion ∧ done Uninitialized
      else done Bounds.

(* Identify the token left with the caller separately from the bytes
   the writer may change. Expand both resources down to control and view. *)
Definition retained b :=
  [process (key b); slot (key b); generation (key b); owner (key b); storage b; capacity b].

Section Exclusive.
  Context `{!EbiRead.readG Σ}.
  Definition access (g : EbiMut.name) (xs : list nat) : iProp Σ :=
    EbiRead.control (fst g) xs ∗ EbiRead.view (fst g) 1 xs.
  Definition disposal (g : EbiMut.name) (id : list nat) : iProp Σ :=
    EbiRead.control (snd g) id.

  Definition exclusive : Prop :=
    (∀ id xs, ⊢ |==> ∃ g, disposal g id ∗ access g xs) ∧
    (∀ g id xs, disposal g id -∗ access g xs -∗ ⌜fst g ≠ snd g⌝) ∧
    (∀ g a b, access g a -∗ access g b -∗ False) ∧
    (∀ g q a b, access g a -∗ EbiRead.view (fst g) q b -∗ False) ∧
    (∀ g a b, access g a ==∗ access g b) ∧
    (∀ g id other, disposal g id -∗ disposal g other -∗ False) ∧
    (∀ g id xs other, disposal g id -∗ access g xs -∗
       (access g xs -∗ |==> disposal g other) -∗ False) ∧
    (∀ xs id, ¬ (∀ g, access g xs ⊢ |==> disposal g id)).
End Exclusive.

Section WriteRights.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.
  Definition on_loan (c : cmd) (s : mem) (r : answer) (t : mem) b b' :=
    ∀ g, ownP s ∗ access g (description b) ⊢
      WP c {{ o, ⌜o = Exit r t⌝ ∗ ownP t ∗ access g (description b') }}.
  Definition with_owner (c : cmd) (s : mem) (r : answer) (t : mem) b b' :=
    ∀ g, ownP s ∗ disposal g (retained b) ∗ access g (description b) ⊢
      WP c {{ o, ⌜o = Exit r t⌝ ∗ ownP t ∗
                  disposal g (retained b') ∗ access g (description b') }}.
End WriteRights.

Definition returned c s r t b b' writes sent :=
  live s = Some b ∧ live t = Some b' ∧ retained b = retained b' ∧
  recount (log t) = Charges writes 0 0 0 sent ∧
  (∀ Σ (G : ownPGS L Σ) (R : EbiRead.readG Σ),
    @on_loan Σ G R c s r t b b' ∧ @with_owner Σ G R c s r t b b') ∧
  owner_run c s r t.

Definition write_mut r :=
  let p := mut_source r in
  let a := mut_buffer r in let i := mut_offset r in let n := mut_data r in
  let bound := λ x, Nat.ltb 0 (formal_binding x) && Nat.eqb (formal_binding x) (actual_binding x) in
  (Nat.ltb 0 (holder p) && Nat.ltb 0 (mut_loan r) && Nat.eqb (acquire p) (formal_id a) &&
   Nat.eqb (load p) 0 && Nat.eqb (consume p) 0 && Nat.eqb (cleanup p) 0 &&
   bound a && bound i && bound n &&
   negb (Nat.eqb (formal_binding a) (formal_binding i)) &&
   negb (Nat.eqb (formal_binding i) (formal_binding n)) &&
   negb (Nat.eqb (formal_binding a) (formal_binding n)) &&
   Nat.ltb 0 (formal_id a) && Nat.ltb (formal_id a) (formal_id i) &&
   Nat.ltb (formal_id i) (formal_id n) && Nat.ltb (formal_id n) (commit p) &&
   Nat.ltb (commit p) (occurrence a) && Nat.ltb (occurrence a) (occurrence i) &&
   Nat.ltb (occurrence i) (occurrence n)) = true ∧
  (∀ Σ (R : EbiRead.readG Σ), @exclusive Σ R) ∧
  ∀ pos : Z, (0 ≤ pos < 2 ^ 64)%Z →
    let off := Z.to_nat pos in Z.of_nat off = pos ∧
    (∀ len cap : nat, (if Z.leb pos (Z.of_nat cap)
      then Z.leb (Z.of_nat len) (Z.of_nat cap - pos) else false) = Nat.leb (off + len) cap) ∧
    spans off ∧
    ∀ e g addr (old : list (option nat)) (data : list nat), length old ≤ free_budget e →
      let code := λ (x : option nat), match x with None => 0 | Some v => S v end in
      let h := Handle (pid e) (length (frame e)) g (holder p) in
      let b := Block h addr Raw (length old) (map code old) in
      let before := M e (free_budget e - length old) g (Some b) [] in
      let done := λ result t, returned (Mutate r off data) before result t b in
      if Nat.leb (off + length data) (length old) then
        let xs := firstn off old ++ map (@Some nat) data ++ skipn (off + length data) old in
        let after := Block h addr Raw (length old) (map code xs) in
        match injection e with
        | StoreFailed => done Trap before b 0 0
        | _ => done Stored (M e (free_budget e - length old) g (Some after)
                [Changed (commit p) after (ByteWrite off data)]) after 1 (length data)
        end
      else done Bounds before b 0 0.

(* Repeat the actual preorder and each binding comparison independently.
   Reconstruct the expected bytes from the old optional slots. The
   postcondition also recounts the committed write from the event log. *)
Definition slice_put r :=
  let p := slice_source r in let b := slice_buffer r in let o := slice_offset r in
  let n := slice_count r in let i := slice_index r in let v := slice_value r in
  let s := slice_view r in
  let bound := λ x, Nat.ltb 0 (formal_binding x) && Nat.eqb (formal_binding x) (actual_binding x) in
  let check := fold_right andb true in
  (Nat.ltb 0 (holder p) && Nat.ltb 0 (slice_loan r) && Nat.eqb (acquire p) (formal_id b) &&
   Nat.eqb (consume p) 0 && Nat.eqb (cleanup p) 0 &&
   check [bound b; bound o; bound n; bound i; bound v; bound s] &&
   check [Nat.ltb 0 (formal_binding b); Nat.ltb (formal_binding b) (formal_binding o);
          Nat.ltb (formal_binding o) (formal_binding n); Nat.ltb (formal_binding n) (formal_binding i);
          Nat.ltb (formal_binding i) (formal_binding v); Nat.ltb (formal_binding v) (formal_binding s)] &&
   check [Nat.ltb 0 (formal_id b); Nat.ltb (formal_id b) (formal_id o);
          Nat.ltb (formal_id o) (formal_id n); Nat.ltb (formal_id n) (formal_id i);
          Nat.ltb (formal_id i) (formal_id v); Nat.ltb (formal_id v) (slice_case r);
          Nat.ltb (slice_case r) (load p); Nat.ltb (load p) (occurrence b);
          Nat.ltb (occurrence b) (occurrence o); Nat.ltb (occurrence o) (occurrence n);
          Nat.ltb (occurrence n) (formal_id s); Nat.ltb (formal_id s) (commit p);
          Nat.ltb (commit p) (occurrence s); Nat.ltb (occurrence s) (occurrence i);
          Nat.ltb (occurrence i) (occurrence v); Nat.ltb (occurrence v) (slice_error r)]) = true ∧
  (∀ Σ (R : EbiRead.readG Σ), @exclusive Σ R) ∧
  ∀ start count index : Z, (0 ≤ start < 2 ^ 64)%Z → (0 ≤ count < 2 ^ 64)%Z →
    (0 ≤ index < 2 ^ 64)%Z →
    let off := Z.to_nat start in let len := Z.to_nat count in let k := Z.to_nat index in
    let fits := λ cap, if Z.leb start cap then Z.leb count (cap - start) else false in
    Z.of_nat off = start ∧ Z.of_nat len = count ∧ Z.of_nat k = index ∧
    (∀ cap, fits (Z.of_nat cap) = Nat.leb (off + len) cap) ∧
    Z.ltb index count = Nat.ltb k len ∧
    (∀ cap : Z, (cap < 2 ^ 64)%Z → fits cap = true → (index < count)%Z →
       Z.of_nat (off + k) = (start + index)%Z ∧ (start ≤ start + index < cap)%Z ∧
       (start + index < 2 ^ 64)%Z) ∧
    ∀ e g addr (old : list (option nat)) (byte : nat), length old ≤ free_budget e →
      let code := λ (x : option nat), match x with None => 0 | Some u => S u end in
      let ready := λ (x : option nat), match x with None => false | Some _ => true end in
      let h := Handle (pid e) (length (frame e)) g (holder p) in
      let input := Block h addr Raw (length old) (map code old) in
      let before := M e (free_budget e - length old) g (Some input) [] in
      let done := λ result t, returned (SlicePut r off len k byte) before result t input in
      let span := firstn len (skipn off old) in
      if Nat.leb (off + len) (length old) then
        if forallb ready span then
          if Nat.ltb k len then
            let at_byte := off + k in
            let xs := firstn at_byte old ++ [Some byte] ++ skipn (at_byte + 1) old in
            let after := Block h addr Raw (length old) (map code xs) in
            (∃ u, nth_error old at_byte = Some (Some u)) ∧ map ready xs = map ready old ∧
            nth_error xs at_byte = Some (Some byte) ∧
            (∀ j, j ≠ at_byte → nth_error xs j = nth_error old j) ∧
            match injection e with
            | StoreFailed => done Trap before input 0 0
            | _ => done Stored (M e (free_budget e - length old) g (Some after)
                     [Changed (commit p) after (ByteWrite at_byte [byte])]) after 1 1
            end
          else done Bounds before input 0 0
        else In None span ∧ done Uninitialized before input 0 0
      else done Bounds before input 0 0.


Definition in_range (w v : nat) := (Z.of_nat v < 2 ^ (8 * Z.of_nat w))%Z.

(* The protected region must retain the result through a distinct free
   operation on both paths. A cleanup label attached to the outer match
   cannot stand in for a source free inside the finalizer. *)
Definition cell_after r t :=
  let p := after_source r in let first := seed_arg r in let second := divisor_arg r in
  let read := load_arg r in let drop := free_arg r in
  let bound := λ x, Nat.ltb 0 (formal_binding x) && Nat.eqb (formal_binding x) (actual_binding x) in
  (Nat.ltb 0 (holder p) && Nat.ltb 0 (after_loan r) &&
   Nat.eqb (cleanup p) (holder p) && Nat.eqb (commit p) 0 &&
   bound first && bound second && bound read && bound drop &&
   negb (Nat.eqb (formal_binding first) (formal_binding second)) &&
   negb (Nat.eqb (formal_binding first) (formal_binding read)) &&
   negb (Nat.eqb (formal_binding second) (formal_binding read)) &&
   Nat.eqb (formal_binding read) (formal_binding drop) && Nat.eqb (formal_id read) (formal_id drop) &&
   Nat.ltb 0 (formal_id first) && Nat.ltb (formal_id first) (formal_id second) &&
   Nat.ltb (formal_id second) (match_id r) && Nat.ltb (match_id r) (formal_id read) &&
   Nat.ltb (formal_id read) (acquire p) && Nat.ltb (acquire p) (occurrence first) &&
   Nat.ltb (occurrence first) (try_id r) && Nat.ltb (try_id r) (division_id r) &&
   Nat.ltb (division_id r) (load p) && Nat.ltb (load p) (occurrence read) &&
   Nat.ltb (occurrence read) (occurrence second) && Nat.ltb (occurrence second) (consume p) &&
   Nat.ltb (consume p) (occurrence drop)) = true ∧
  t = Layout [117;51;50] [4] [0] 4 4 ∧ bytes t = 4 ∧ separate ∧
  ∀ x n : nat, in_range 4 x → in_range 4 n →
    (n ≠ 0 → in_range 4 (x / n)) ∧
    ∀ e g,
      let s := M e (free_budget e) g None [] in
      let c := Guard r t x n in
      let reject := λ why,
        next c s = Some (Done (Exit (AllocationMismatch why) s),s) ∧
        reaches c s (AllocationMismatch why) s in
      if Nat.leb 4 (limit e) then
        if Nat.leb 4 (free_budget e) then
          match injection e with
          | AllocFailed why => reject why
          | _ =>
              let b := object p e g (Cell t) 4 [x] in
              let made := Created (acquire p) b in
              let before := M e (free_budget e - 4) (S g) (Some b) [made] in
              let loaded := M e (free_budget e - 4) (S g) (Some b) [Loaded (load p) b;made] in
              let cleanup_path := λ a u count,
                let history := Released (consume p) b :: log u in
                let final := M e (free_budget e) (S g) None history in
                next (Finally r a) u = Some (Resume a,final) ∧
                next (Resume a) final = Some (Done (Exit a final),final) ∧
                recount history = Charges 0 1 count (count * 4) 0 ∧ reaches c s a final in
              next c s = Some (ProtectedLoad r n,before) ∧
              match injection e with
              | ReadFailed => next (ProtectedLoad r n) before = Some (Finally r Trap,before) ∧
                              cleanup_path Trap before 0
              | _ =>
                  let result := if Nat.eqb n 0 then Badarith else Quotient (Nat.div x n) in
                  next (ProtectedLoad r n) before = Some (Divide r x n,loaded) ∧
                  next (Divide r x n) loaded = Some (Finally r result,loaded) ∧
                  cleanup_path result loaded 1
              end
          end
        else reject OutOfQuota
      else reject TooLarge.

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
Definition same_write_at : @EbiStorage.write_at_contract = @write_at := eq_refl.
Definition same_read_at : @EbiStorage.read_at_contract = @read_at := eq_refl.
Definition same_write_mut : @EbiStorage.write_mut_contract = @write_mut := eq_refl.
Definition same_slice_put : @EbiStorage.slice_put_contract = @slice_put := eq_refl.
Definition same_cell_after : @EbiStorage.cell_after_contract = @cell_after := eq_refl.
Definition same_swap : @EbiStorage.swap_contract = @swap := eq_refl.
Definition same_encode : @EbiStorage.encode_contract = @encode := eq_refl.
End EbiCheckStorage.
