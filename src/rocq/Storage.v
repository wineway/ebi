(* Sequential single-owner fragment. A cell carries initialized logical fields
   and a fixed layout. Padding has no logical value. Each frame entry belongs
   to the caller and is addressed by its position, disjoint from the last
   slot used here. Storage and handle generation are separate components. *)
From Stdlib Require Import Arith.PeanoNat Lia List ZArith.
From iris.proofmode Require proofmode.
From iris.program_logic Require ownp adequacy.
From iris.prelude Require options.

Module EbiStorage.
Import iris.proofmode.proofmode iris.program_logic.ownp iris.program_logic.adequacy.
Import iris.prelude.options.

Record layout := Layout {
  nominal : list nat; widths : list nat; offsets : list nat;
  alignment : nat; bytes : nat
}.
Definition align (n a : nat) := ((n + a - 1) / a) * a.
Fixpoint positions (n : nat) (ws : list nat) : list nat * nat :=
  match ws with
  | [] => ([],n)
  | w :: rest =>
      let at_byte := align n w in
      let '(os,total) := positions (at_byte + w) rest in (at_byte :: os,total)
  end.
Definition canonical (name ws : list nat) :=
  let '(os,n) := positions 0 ws in
  let a := fold_right Nat.max 1 ws in Layout name ws os a (align n a).

Definition equal_layout (a b : layout) : {a = b} + {a ≠ b}.
Proof.
  decide equality; first [apply Nat.eq_dec | apply list_eq_dec; apply Nat.eq_dec].
Defined.

Definition representable (width v : nat) :=
  (Z.of_nat v < 2 ^ (8 * Z.of_nat width))%Z.
Fixpoint fits (ws vs : list nat) :=
  match ws, vs with
  | [], [] => true
  | w :: widths, v :: values =>
      Z.ltb (Z.of_nat v) (2 ^ (8 * Z.of_nat w)) && fits widths values
  | _, _ => false
  end.

Lemma fits_exact ws vs : fits ws vs = true ↔ Forall2 representable ws vs.
Proof.
  revert vs. induction ws as [|w ws IH]; intros [|v vs]; cbn.
  - split; [constructor|done].
  - split; [discriminate|intros H; inversion H].
  - split; [discriminate|intros H; inversion H].
  - rewrite Bool.andb_true_iff Z.ltb_lt IH. split.
    + intros [H Hs]. constructor; done.
    + intros H. inversion H. done.
Qed.

Inductive kind := Raw | Cell (t : layout).
Record handle := Handle { process : nat; slot : nat; generation : nat; owner : nat }.
Record block := Block {
  key : handle; storage : nat; format : kind; capacity : nat; fields : list nat
}.
Inductive reason := TooLarge | OutOfQuota.
Inductive fault :=
| Normal | AllocFailed (why : reason) | ReadFailed | StoreFailed | ConsumeFailed.
Record environment := Env {
  pid : nat; frame : list block; quota : nat; limit : nat; injection : fault
}.
Fixpoint occupied (xs : list block) : nat :=
  match xs with
  | [] => 0
  | x :: rest => capacity x + occupied rest
  end.
Definition credit (e : environment) := quota e - occupied (frame e).
Record sites := Sites {
  holder : nat; acquire : nat; load : nat; commit : nat; consume : nat; cleanup : nat
}.

(* Bind each operand occurrence to its checked parameter. Only the
   straight-line, direct primitive result is covered by this template. *)
Record operand := Operand {
  formal_id : nat; formal_binding : nat; occurrence : nat; actual_binding : nat
}.
Record read_sites := ReadSites {
  source : sites; loan : nat; buffer_arg : operand; offset_arg : operand; size_arg : operand
}.
Record mut_sites := MutSites {
  mut_source : sites; mut_loan : nat; mut_buffer : operand; mut_offset : operand; mut_data : operand
}.
Definition valid_operand x :=
  Nat.ltb 0 (formal_binding x) && Nat.eqb (formal_binding x) (actual_binding x).
Definition valid_borrow p token a i n used unused :=
  Nat.ltb 0 (holder p) && Nat.ltb 0 token && Nat.eqb (acquire p) (formal_id a) &&
  Nat.eqb unused 0 && Nat.eqb (consume p) 0 && Nat.eqb (cleanup p) 0 &&
  valid_operand a && valid_operand i && valid_operand n &&
  negb (Nat.eqb (formal_binding a) (formal_binding i)) &&
  negb (Nat.eqb (formal_binding i) (formal_binding n)) &&
  negb (Nat.eqb (formal_binding a) (formal_binding n)) &&
  Nat.ltb 0 (formal_id a) && Nat.ltb (formal_id a) (formal_id i) &&
  Nat.ltb (formal_id i) (formal_id n) && Nat.ltb (formal_id n) used &&
  Nat.ltb used (occurrence a) && Nat.ltb (occurrence a) (occurrence i) &&
  Nat.ltb (occurrence i) (occurrence n).
Definition valid_read r :=
  let p := source r in
  valid_borrow p (loan r) (buffer_arg r) (offset_arg r) (size_arg r) (load p) (commit p).
Definition valid_mut r :=
  let p := mut_source r in
  valid_borrow p (mut_loan r) (mut_buffer r) (mut_offset r) (mut_data r) (commit p) (load p).

Record slice_sites := SliceSites {
  slice_source : sites; slice_loan : nat; slice_case : nat; slice_error : nat;
  slice_buffer : operand; slice_offset : operand; slice_count : operand;
  slice_index : operand; slice_value : operand; slice_view : operand
}.
Fixpoint increasing (prior : nat) (ids : list nat) :=
  match ids with
  | [] => true
  | id :: more => Nat.ltb prior id && increasing id more
  end.
(* The checker numbers source nodes in preorder. Both primitive calls,
   the local view binder and the error result must have distinct sites. *)
Definition valid_slice r :=
  let p := slice_source r in let b := slice_buffer r in let o := slice_offset r in
  let n := slice_count r in let i := slice_index r in let v := slice_value r in
  let s := slice_view r in let args := [b;o;n;i;v;s] in
  Nat.ltb 0 (holder p) && Nat.ltb 0 (slice_loan r) && Nat.eqb (acquire p) (formal_id b) &&
  Nat.eqb (consume p) 0 && Nat.eqb (cleanup p) 0 && forallb valid_operand args &&
  increasing 0 (map formal_binding args) &&
  increasing 0 [formal_id b; formal_id o; formal_id n; formal_id i; formal_id v;
                slice_case r; load p; occurrence b; occurrence o; occurrence n;
                formal_id s; commit p; occurrence s; occurrence i; occurrence v; slice_error r].

Record after_sites := AfterSites {
  after_source : sites; after_loan : nat; match_id : nat; try_id : nat; division_id : nat;
  seed_arg : operand; divisor_arg : operand; load_arg : operand; free_arg : operand
}.
(* The load and explicit free refer to the same binder in the successful
   match. The exception guard on the match is distinct from the free. *)
Definition valid_after r :=
  let p := after_source r in let x := seed_arg r in let n := divisor_arg r in
  let a := load_arg r in let b := free_arg r in
  Nat.ltb 0 (holder p) && Nat.ltb 0 (after_loan r) &&
  Nat.eqb (cleanup p) (holder p) && Nat.eqb (commit p) 0 &&
  valid_operand x && valid_operand n && valid_operand a && valid_operand b &&
  negb (Nat.eqb (formal_binding x) (formal_binding n)) &&
  negb (Nat.eqb (formal_binding x) (formal_binding a)) &&
  negb (Nat.eqb (formal_binding n) (formal_binding a)) &&
  Nat.eqb (formal_binding a) (formal_binding b) && Nat.eqb (formal_id a) (formal_id b) &&
  Nat.ltb 0 (formal_id x) && Nat.ltb (formal_id x) (formal_id n) &&
  Nat.ltb (formal_id n) (match_id r) && Nat.ltb (match_id r) (formal_id a) &&
  Nat.ltb (formal_id a) (acquire p) && Nat.ltb (acquire p) (occurrence x) &&
  Nat.ltb (occurrence x) (try_id r) && Nat.ltb (try_id r) (division_id r) &&
  Nat.ltb (division_id r) (load p) && Nat.ltb (load p) (occurrence a) &&
  Nat.ltb (occurrence a) (occurrence n) && Nat.ltb (occurrence n) (consume p) &&
  Nat.ltb (consume p) (occurrence b).
Definition pending_release (r : after_sites) := consume (after_source r).

(* A change carries the source span or the offset, width and value of each
   field supplied to the store. All fields count, even when the new and old
   values agree. Layout padding never appears as an extra field. *)
Inductive change :=
| ByteWrite (off : nat) (data : list nat)
| CellWrite (parts : list (nat * (nat * nat))).
Definition cell_write t data :=
  CellWrite (combine (offsets t) (combine (widths t) data)).
Definition change_bytes (d : change) :=
  match d with
  | ByteWrite _ data => length data
  | CellWrite parts => fold_right (λ part n, fst (snd part) + n) 0 parts
  end.

(* Loaded retains the complete old value in the subsequent Store command.
   Descriptions of blocks in the log are observations only. These charges
   describe the abstract operations, with no claim about machine traffic. *)
Inductive event :=
| Created (id : nat) (b : block) | Loaded (id : nat) (b : block)
| Changed (id : nat) (b : block) (d : change) | Released (id : nat) (b : block).
Record charges := Charges {
  commits : nat; releases : nat; captures : nat; old_bytes : nat; new_bytes : nat
}.
Definition retained_bytes (b : block) :=
  match format b with
  | Raw => length (fields b)
  | Cell t => fold_right Nat.add 0 (widths t)
  end.
Definition charge (ev : event) (m : charges) :=
  let '(Charges writes drops copies saved sent) := m in
  match ev with
  | Created _ _ => m
  | Loaded _ b => Charges writes drops (S copies) (saved + retained_bytes b) sent
  | Changed _ _ d => Charges (S writes) drops copies saved (sent + change_bytes d)
  | Released _ _ => Charges writes (S drops) copies saved sent
  end.
Definition measure := fold_right charge (Charges 0 0 0 0 0).
Record mem := M {
  ambient : environment; balance : nat; epoch : nat; live : option block; log : list event
}.
Inductive answer :=
| AllocationError (why : reason) | Trap | Badmatch | Bounds | Stored
| AllocationMismatch (why : reason) | Quotient (q : nat) | Badarith
| Uninitialized | SnapshotFailed | Copied (backing : nat) (data : list nat)
| Pair (old new : list nat) | Updated (data : list nat) | Encoded (data : list nat) | Returned (h : handle).
Record observation := Exit { value : answer; snapshot : mem }.

Inductive work :=
| Swap (ty : layout) (before : list nat) (field : option nat) (input : nat)
| Encode (data : list nat).
Inductive cmd :=
| Alloc (p : sites) (n : nat) (w : work)
| Read (p : sites) (field : option nat) (input : nat)
| Store (p : sites) (old : list nat) (field : option nat) (input : nat)
| Take (p : sites) (old : list nat) (field : option nat)
| Replace (p : sites) (ty : layout) (data : list nat)
| Write (p : sites) (off : nat) (data : list nat) (freeze : bool)
| Snapshot (r : read_sites) (off len : nat)
| Mutate (r : mut_sites) (off : nat) (data : list nat)
| SlicePut (r : slice_sites) (off len index byte : nat)
| Guard (r : after_sites) (t : layout) (x n : nat)
| ProtectedLoad (r : after_sites) (n : nat)
| Divide (r : after_sites) (x n : nat)
| Finally (r : after_sites) (pending : answer)
| Resume (pending : answer)
| Freeze (p : sites)
| Drop (p : sites) (a : answer)
| Done (o : observation).

Definition result (c : cmd) : option observation :=
  match c with Done o => Some o | _ => None end.
Definition finish (a : answer) (s : mem) := Some (Done (Exit a s),s).
Definition unwind (p : sites) (a : answer) (s : mem) := Some (Drop p a,s).
Definition set_value (b : block) (data : list nat) :=
  Block (key b) (storage b) (format b) (capacity b) data.
Definition record (s : mem) (b : block) (ev : event) :=
  M (ambient s) (balance s) (epoch s) (Some b) (ev :: log s).
Definition retire (s : mem) (b : block) (id : nat) :=
  M (ambient s) (balance s + capacity b) (epoch s) None (Released id b :: log s).
Definition allowed (p : sites) (b : block) (s : mem) :=
  Nat.eqb (holder p) (owner (key b)) &&
  Nat.eqb (process (key b)) (pid (ambient s)) &&
  Nat.eqb (generation (key b)) (epoch s) &&
  Nat.eqb (slot (key b)) (length (frame (ambient s))).
Definition admission (s : mem) (n : nat) :=
  if Nat.leb n (limit (ambient s)) then
    if Nat.leb n (balance s) then
      match injection (ambient s) with AllocFailed r => Some r | _ => None end
    else Some OutOfQuota
  else Some TooLarge.

Definition fresh (e : environment) (g : nat) :=
  S (fold_right Nat.max g (map storage (frame e))).
Lemma disjoint e g b : In b (frame e) → storage b < fresh e g.
Proof.
  unfold fresh. induction (frame e) as [|a xs IH]; simpl; first done.
  intros [->|H]; [lia|specialize (IH H); lia].
Qed.

Definition publish (p : sites) (s : mem) (n : nat) (k : kind)
                   (xs : list nat) (d : cmd) :=
  let h := Handle (pid (ambient s)) (length (frame (ambient s))) (S (epoch s)) (holder p) in
  let b := Block h (fresh (ambient s) (epoch s)) k n xs in
  Some (d,M (ambient s) (balance s - n) (S (epoch s)) (Some b)
          (Created (acquire p) b :: log s)).

Definition write_bytes (p : sites) (s : mem) (b : block) (off : nat)
                       (data : list nat) (freeze : bool) :=
  if Nat.leb (off + length data) (capacity b) then
    match injection (ambient s) with
    | StoreFailed => unwind p Trap s
    | _ =>
        let xs := firstn off (fields b) ++ data ++ skipn (off + length data) (fields b) in
        let b' := set_value b xs in
        let s' := record s b' (Changed (commit p) b' (ByteWrite off data)) in
        if freeze then Some (Freeze p,s') else finish (Returned (key b')) s'
    end
  else unwind p (if freeze then Bounds else Badmatch) s.

Definition replacement (field : option nat) (xs : list nat) (input : nat) :=
  match field with
  | None => [input]
  | Some i => firstn i xs ++ [input] ++ skipn (S i) xs
  end.
Definition taken (field : option nat) old new :=
  match field with None => Pair old new | Some _ => Updated new end.

(* A raw snapshot uses the same logical code as initialized_span below.
   Zero marks a gap. S b represents an initialized byte, including b = 0.
   Any gap aborts before allocation. The returned list has its own backing. *)
Fixpoint read_codes (xs : list nat) : option (list nat) :=
  match xs with
  | [] => Some []
  | 0 :: _ => None
  | S b :: rest => option_map (cons b) (read_codes rest)
  end.
Definition read_bytes (s : mem) (b : block) (off len : nat) :=
  if Nat.leb (off + len) (capacity b) then
    match read_codes (firstn len (skipn off (fields b))) with
    | None => finish Uninitialized s
    | Some xs =>
        match injection (ambient s) with
        | ReadFailed => finish SnapshotFailed s
        | _ => finish (Copied (fresh (ambient s) (storage b)) xs) s
        end
    end
  else finish Bounds s.

(* The caller keeps the disposal token. A failed borrowed write simply
   returns to it, and a successful write initializes only the sent span. *)
Definition mutate_bytes (p : sites) (s : mem) (b : block) (off : nat) (data : list nat) :=
  if Nat.leb (off + length data) (capacity b) then
    match injection (ambient s) with
    | StoreFailed => finish Trap s
    | _ =>
        let xs := firstn off (fields b) ++ map S data ++ skipn (off + length data) (fields b) in
        let b' := set_value b xs in
        finish Stored (record s b' (Changed (commit p) b' (ByteWrite off data)))
    end
  else finish Bounds s.

(* Validate the whole loan before evaluating the relative store. A gap
   therefore takes precedence over a bad index or an injected store fault. *)
Definition put_byte (p : sites) (s : mem) (b : block) (off len index byte : nat) :=
  if Nat.leb off (capacity b) && Nat.leb len (capacity b - off) then
    match read_codes (firstn len (skipn off (fields b))) with
    | None => finish Uninitialized s
    | Some _ =>
        if Nat.ltb index len then mutate_bytes p s b (off + index) [byte]
        else finish Bounds s
    end
  else finish Bounds s.

Definition next (c : cmd) (s : mem) : option (cmd * mem) :=
  match c,live s with
  | Guard r t x n,None =>
      if valid_after r && fits (widths t) [x] && fits [4] [n] then
        match admission s (bytes t) with
        | Some why => finish (AllocationMismatch why) s
        | None => publish (after_source r) s (bytes t) (Cell t) [x] (ProtectedLoad r n)
        end
      else None
  | ProtectedLoad r n,Some b =>
      let p := after_source r in
      if allowed p b s then
        match format b,fields b with
        | Cell _,[x] =>
            match injection (ambient s) with
            | ReadFailed => Some (Finally r Trap,s)
            | _ => Some (Divide r x n,record s b (Loaded (load p) b))
            end
        | _,_ => None
        end
      else None
  | Divide r x n,Some _ =>
      Some (Finally r (if Nat.eqb n 0 then Badarith else Quotient (x / n)),s)
  | Finally r pending,Some b =>
      if allowed (after_source r) b s
      then Some (Resume pending,retire s b (pending_release r))
      else None
  | Resume pending,None => finish pending s
  | Alloc p n w,None =>
      match admission s n with
      | Some why => finish (AllocationError why) s
      | None =>
          match w with
          | Swap ty old field input => publish p s n (Cell ty) old (Read p field input)
          | Encode data => publish p s n Raw (repeat 0 n) (Write p 0 data true)
          end
      end
  | Read p field input,Some b =>
      if allowed p b s then
        match format b,injection (ambient s) with
        | Cell _,ReadFailed => unwind p Trap s
        | Cell _,_ => Some (Store p (fields b) field input, record s b (Loaded (load p) b))
        | _,_ => None
        end
      else None
  | Store p old field input,Some b =>
      if allowed p b s then
        match format b,injection (ambient s) with
        | Cell _,StoreFailed => unwind p Trap s
        | Cell ty,_ =>
            let data := replacement field old input in
            let b' := set_value b data in
            Some (Take p old field, record s b' (Changed (commit p) b' (cell_write ty data)))
        | _,_ => None
        end
      else None
  | Take p old field,Some b =>
      if allowed p b s then
        match format b with
        | Cell _ =>
            let a := match injection (ambient s) with
                     | ConsumeFailed => Trap | _ => taken field old (fields b) end in
            finish a (retire s b (consume p))
        | _ => None
        end
      else None
  | Replace p ty data,Some b =>
      if allowed p b s then
        match format b with
        | Cell t =>
            if equal_layout t ty then
              if Nat.eqb (capacity b) (bytes ty) &&
                 fits (widths ty) (fields b) && fits (widths ty) data then
                match injection (ambient s) with
                | StoreFailed => unwind p Trap s
                | _ =>
                    let b' := set_value b data in
                    finish (Returned (key b'))
                      (record s b' (Changed (commit p) b' (cell_write t data)))
                end
              else None
            else None
        | _ => None
        end
      else None
  | Write p off data freeze,Some b =>
      if allowed p b s then
        match format b with
        | Raw => write_bytes p s b off data freeze
        | _ => None
        end
      else None
  | Snapshot r off len,Some b =>
      if valid_read r && allowed (source r) b s then
        match format b with
        | Raw => read_bytes s b off len
        | _ => None
        end
      else None
  | Mutate r off data,Some b =>
      if valid_mut r && allowed (mut_source r) b s then
        match format b with
        | Raw => mutate_bytes (mut_source r) s b off data
        | _ => None
        end
      else None
  | SlicePut r off len index byte,Some b =>
      if valid_slice r && allowed (slice_source r) b s then
        match format b with
        | Raw => put_byte (slice_source r) s b off len index byte
        | _ => None
        end
      else None
  | Freeze p,Some b =>
      if allowed p b s then
        match format b with
        | Raw =>
            let a := match injection (ambient s) with
                     | ConsumeFailed => Trap | _ => Encoded (fields b) end in
            finish a (retire s b (consume p))
        | _ => None
        end
      else None
  | Drop p a,Some b =>
      if allowed p b s && Nat.eqb (cleanup p) (owner (key b))
      then finish a (retire s b (cleanup p)) else None
  | _,_ => None
  end.
Definition step (c : cmd) (s : mem) (events : list unit) (d : cmd)
                (t : mem) (forks : list cmd) :=
  next c s = Some (d,t) ∧ events = [] ∧ forks = [].

Lemma laws : LanguageMixin Done result step.
Proof.
  constructor.
  - done.
  - intros c v. destruct c; simpl; congruence.
  - intros c s k d t fs [H _]. destruct c; try reflexivity. discriminate H.
Qed.
Canonical Structure L : language := Language laws.

(* A finite derivation uses exactly the steps of the machine. *)
Inductive run : cmd → mem → observation → mem → Prop :=
| stop o s : run (Done o) s o s
| advance c s d u o t : next c s = Some (d,u) → run d u o t → run c s o t.

Section Lift.
  Context `{!ownPGS L Σ}.
  Lemma tick (c d : cmd) (s t : mem) (P : observation → iProp Σ) :
    next c s = Some (d,t) →
    (ownP t ⊢ WP d {{ P }}) →
    ownP s ⊢ WP c {{ P }}.
  Proof.
    intros Hnext IH. iIntros "Hs". iApply ownP_lift_step.
    iMod (fupd_mask_subseteq ∅) as "Hclose"; first set_solver.
    iModIntro. iExists s. iSplit.
    { iPureIntro. exists [],d,t,[]. exact (conj Hnext (conj eq_refl eq_refl)). }
    iSplitL "Hs"; first by iNext.
    iNext. iIntros (k e u fs [H [-> ->]]) "Ht".
    rewrite Hnext in H. inversion H; subst.
    iMod "Hclose" as "_". iModIntro. iSplitL "Ht"; last done.
    by iApply IH.
  Qed.

  Lemma run_wp c s o t (P : observation → Prop) :
    run c s o t → P o → ownP s ⊢ WP c {{ v, ⌜P v⌝ }}.
  Proof.
    intros H. induction H; intros HP.
    - iIntros "_". iApply wp_value'. done.
    - eapply tick; first eassumption. by apply IHrun.
  Qed.
End Lift.

Lemma trace c s o t :
  run c s o t → rtc erased_step ([c],s) ([Done o],t).
Proof.
  induction 1; first apply rtc_refl.
  eapply rtc_l; last exact IHrun.
  exists []. eapply (step_atomic c s d u [] [] []); done.
Qed.

Lemma only_step (c : cmd) (s : mem) (p : cfg L) :
  erased_step ([c],s) p → ∃ d t, next c s = Some (d,t) ∧ p = ([d],t).
Proof.
  intros (ev & H). destruct H as [a m b n es pre post Hpre Hpost [Hs [_ ->]]].
  destruct pre as [|x pre].
  - simpl in Hpre, Hpost. inversion Hpre; subst. by exists b,n.
  - destruct pre; discriminate.
Qed.

Lemma termination c s o t :
  run c s o t → sn erased_step ([c],s).
Proof.
  induction 1; constructor; intros p Hstep.
  - destruct (only_step _ _ _ Hstep) as [d [u [H _]]]. discriminate.
  - destruct (only_step _ _ _ Hstep) as [d' [u' [Eq ->]]].
    rewrite H in Eq. by inversion Eq; subst.
Qed.

Lemma final_state c s o t :
  run c s o t → ∀ o' t' tail,
  rtc erased_step ([c],s) (Done o' :: tail,t') → o' = o ∧ t' = t.
Proof.
  induction 1; intros o' t' tail Hsteps.
  - inversion Hsteps as [|? p ? Hstep Hrest]; subst; first done.
    destruct (only_step _ _ _ Hstep) as [d [u [Eq _]]]. discriminate.
  - inversion Hsteps as [|? p ? Hstep Hrest]; subst; first discriminate.
    destruct (only_step _ _ _ Hstep) as [d' [u' [Eq ->]]].
    rewrite H in Eq. inversion Eq; subst. by eapply IHrun.
Qed.

(* The WP provides safety for all executions. Since this machine is
   deterministic and has no forks, its steps also fix the actual final
   state and establish termination independently of the WP. *)
Lemma run_adequate c s o t (P : observation → Prop) :
  run c s o t → P o → snapshot o = t →
  adequate NotStuck c s (λ a u, P a ∧ snapshot a = u).
Proof.
  intros Hrun HP Hsnap.
  assert (adequate NotStuck c s (λ a _, P a)) as Had.
  { apply (ownP_adequacy (ownPΣ L)). intros Hgs. eapply run_wp; eassumption. }
  constructor.
  - intros tail u a Hsteps. split.
    + exact (adequate_result _ _ _ _ Had tail u a Hsteps).
    + destruct (final_state _ _ _ _ Hrun a u tail Hsteps) as [-> ->]. done.
  - exact (adequate_not_stuck _ _ _ _ Had).
Qed.

(* In addition to the Iris safety judgment, prove strong normalization
   and an actual trace to the specified result and full final state. *)
Definition ensures (c : cmd) (s : mem) (a : answer) (t : mem) :=
  adequate NotStuck c s (λ o u, o = Exit a t ∧ snapshot o = u) ∧
  sn erased_step ([c],s) ∧ rtc erased_step ([c],s) ([Done (Exit a t)],t).
Lemma finish_adequate c s a t :
  run c s (Exit a t) t → adequate NotStuck c s (λ v _, v = Exit a t) → ensures c s a t.
Proof.
  intros Hrun Had.
  split.
  - constructor.
    + intros tail u v Hsteps. split.
      * exact (adequate_result _ _ _ _ Had tail u v Hsteps).
      * destruct (final_state _ _ _ _ Hrun v u tail Hsteps) as [-> ->]. done.
    + exact (adequate_not_stuck _ _ _ _ Had).
  - split; [eapply termination|apply trace]; eassumption.
Qed.

Lemma complete c s a t : run c s (Exit a t) t → ensures c s a t.
Proof.
  intros H. split.
  - apply (run_adequate c s (Exit a t) t (λ o, o = Exit a t)); done.
  - split; [eapply termination|apply trace]; eassumption.
Qed.

Definition empty (e : environment) (g : nat) := M e (credit e) g None [].
Definition incoming (p : sites) (e : environment) (g address : nat) (xs : list nat) :=
  Block (Handle (pid e) (length (frame e)) g (holder p)) address Raw (length xs) xs.
Definition issued (p : sites) (e : environment) (g : nat) (k : kind) (n : nat) (xs : list nat) :=
  Block (Handle (pid e) (length (frame e)) (S g) (holder p)) (fresh e g) k n xs.
Definition valid_layout (t : layout) := t = canonical (nominal t) (widths t).

Definition isolated :=
  ∀ e g b, In b (frame e) → storage b < fresh e g.

(* Prefix and suffix are preserved even for an empty write at the end. *)
Definition preserved_span (off : nat) :=
  ∀ old data : list nat, off + length data ≤ length old →
    let new := firstn off old ++ data ++ skipn (off + length data) old in
    length new = length old ∧
    firstn off new = firstn off old ∧
    firstn (length data) (skipn off new) = data ∧
    skipn (off + length data) new = skipn (off + length data) old.

Lemma correct_span off : preserved_span off.
Proof.
  unfold preserved_span. induction off as [|i IH]; intros old data H; cbv zeta.
  - simpl. split.
    + rewrite length_app length_skipn. lia.
    + split; first done. rewrite firstn_app skipn_app firstn_all skipn_all Nat.sub_diag.
      cbn. by rewrite app_nil_r.
  - destruct old as [|x xs]; first (cbn in H; lia).
    cbn [Nat.add firstn skipn app length] in *.
    specialize (IH xs data ltac:(lia)).
    destruct IH as [Hlen [Hpre [Hval Hpost]]].
    split; first by rewrite Hlen.
    split; first by rewrite Hpre.
    done.
Qed.

(* The code below is a logical representation of a slot, never a byte
   read from the old storage. In particular an initialized zero (1) and
   a gap (0) are distinct. The transition and the cost theorem quantify
   over all lists of naturals, including these encodings. *)
Definition code_byte (x : option nat) := match x with Some b => S b | None => 0 end.
Definition code_ready (x : nat) := match x with S _ => true | 0 => false end.

Definition initialized_span (off : nat) :=
  ∀ (old : list (option nat)) (data : list nat), off + length data ≤ length old →
    let before := map code_byte old in
    let sent := map S data in
    let after := firstn off before ++ sent ++ skipn (off + length sent) before in
    after = map code_byte (firstn off old ++ map (@Some nat) data ++
                        skipn (off + length data) old) ∧
    map code_ready after = firstn off (map code_ready before) ++ repeat true (length data) ++
                      skipn (off + length data) (map code_ready before).

Lemma correct_initialization off : initialized_span off.
Proof.
  intros old data _. cbv zeta. rewrite length_map. split.
  - rewrite !map_app firstn_map skipn_map map_map. reflexivity.
  - rewrite !map_app !firstn_map !skipn_map.
    assert (H : map code_ready (map S data) = repeat true (length data)).
    { induction data as [|x xs IH]; first done. cbn. by rewrite IH. }
    by rewrite H.
Qed.

Definition frozen_span (n : nat) :=
  ∀ data : list nat, length data ≤ n →
    let old := repeat 0 n in
    let new := data ++ skipn (length data) old in
    length new = n ∧ firstn (length data) new = data ∧
    skipn (length data) new = skipn (length data) old.

Lemma correct_freeze n : frozen_span n.
Proof.
  intros data H. pose proof (correct_span 0 (repeat 0 n) data) as Hspan.
  simpl in Hspan. rewrite repeat_length in Hspan.
  destruct (Hspan H) as [Hlen [_ [Hdata Hrest]]]. done.
Qed.

(* A caller supplying a live object is responsible for disjoint storage.
   The exact trace does not depend on this extra premise. Only the conclusion
   about separation is conditional, including on failure when no owner remains. *)
Definition apart (s : mem) :=
  match live s with
  | None => True
  | Some b => ∀ other, In other (frame (ambient s)) → storage b ≠ storage other
  end.

Definition owner_exit c s a t := ensures c s a t ∧ (apart s → apart t).

Lemma owner_complete c s a t :
  (apart s → apart t) → run c s (Exit a t) t → owner_exit c s a t.
Proof. intros Hsep Hrun. split; [by apply complete|done]. Qed.

(* Check the observed history of every terminating path. The expected
   operation and amount come from the input, independently of the log.
   An empty successful write still commits once. Unwinding consumes the
   original block without returning a substitute or charging a write. *)
Definition update_effect p d n s a t :=
  match live s with
  | None => False
  | Some b =>
      epoch s = generation (key b) ∧ epoch t = epoch s ∧
      match a,live t with
      | Returned h,Some b' =>
          h = key b ∧ key b' = h ∧ storage b' = storage b ∧
          capacity b' = capacity b ∧ format b' = format b ∧
          log t = [Changed (commit p) b' d] ∧
          measure (log t) = Charges 1 0 0 0 n
      | Trap,None | Badmatch,None =>
          log t = [Released (cleanup p) b] ∧
          measure (log t) = Charges 0 1 0 0 0
      | _,_ => False
      end
  end.

Definition update_exit p d n c s a t :=
  owner_exit c s a t ∧
  ∀ tail u o, rtc erased_step ([c],s) (Done o :: tail,u) →
    update_effect p d n s (value o) u.

Lemma update_complete p d n c s a t :
  (apart s → apart t) → update_effect p d n s a t →
  run c s (Exit a t) t → update_exit p d n c s a t.
Proof.
  intros Hsep Heffect Hrun.
  pose proof (owner_complete _ _ _ _ Hsep Hrun) as H.
  split; first exact H. intros tail u o Hsteps.
  destruct (adequate_result _ _ _ _ (proj1 (proj1 H)) tail u o Hsteps) as [-> <-].
  exact Heffect.
Qed.

(* An incoming buffer remains live only on a successful write. The separate
   copy of these observations in the audit checks error codes, generations,
   backing, untouched bytes, the frame, quota and exactly one release. *)
Definition write_contract (p : sites) (off : nat) : Prop :=
  cleanup p = holder p ∧ (preserved_span off ∧ initialized_span off) ∧
  ∀ e g address old data, length old ≤ credit e →
    let b := incoming p e g address old in
    let s := M e (credit e - length old) g (Some b) [] in
    let d := ByteWrite off data in
    let exit := update_exit p d (length data) (Write p off data false) s in
    let failed := M e (credit e) g None [Released (holder p) b] in
    if Nat.leb (off + length data) (length old) then
      let b' := Block (key b) address Raw (length old)
                      (firstn off old ++ data ++ skipn (off + length data) old) in
      match injection e with
      | StoreFailed => exit Trap failed
      | _ => exit (Returned (key b))
               (M e (credit e - length old) g (Some b') [Changed (commit p) b' d])
      end
    else exit Badmatch failed.

Lemma release_run p e g b xs a :
  allowed p b (M e (credit e - capacity b) g (Some b) xs) = true →
  cleanup p = holder p → owner (key b) = holder p → capacity b ≤ credit e →
  let s := M e (credit e - capacity b) g (Some b) xs in
  let t := M e (credit e) g None (Released (holder p) b :: xs) in
  run (Drop p a) s (Exit a t) t.
Proof.
  intros Hok Hdrop Howner Hcap. eapply advance; last constructor.
  cbn [next live]. rewrite Hok Hdrop Howner Nat.eqb_refl.
  cbn. unfold finish, retire. cbn. by rewrite Nat.sub_add.
Qed.

Theorem certify_write p off : cleanup p = holder p → write_contract p off.
Proof.
  intros Hd. split; first done. split.
  { split; [apply correct_span | apply correct_initialization]. }
  intros e g address old data Hcap.
  cbv zeta. destruct (Nat.leb (off + length data) (length old)) eqn:Hw.
  - destruct (injection e) eqn:Hf.
    all: apply update_complete;
      [by cbn [apart live]|by cbn; rewrite ?Hd; repeat split|].
    all: eapply advance;
      [cbn [next live]; unfold allowed; cbn; repeat rewrite Nat.eqb_refl;
       cbn [andb]; unfold write_bytes; cbn; rewrite Hw Hf; reflexivity | ].
    all: try apply stop.
    apply (release_run p e g (incoming p e g address old)); try done. unfold allowed. cbn. by repeat rewrite Nat.eqb_refl.
  - apply update_complete;
      [by cbn [apart live]|by cbn; rewrite ?Hd; repeat split|].
    eapply advance.
    + cbn [next live]. unfold allowed. cbn. repeat rewrite Nat.eqb_refl.
      cbn [andb]. unfold write_bytes. cbn. by rewrite Hw.
    + apply (release_run p e g (incoming p e g address old)); try done. unfold allowed. cbn. by repeat rewrite Nat.eqb_refl.
Qed.

(* The second argument is an unsigned input. Check the offset before
   subtracting it and compare the length with the remaining capacity.
   The sum in the transition is mathematical, so no machine addition
   needs to represent an out-of-bounds endpoint. *)
Definition fits_at (offset len cap : Z) :=
  if Z.leb offset cap then Z.leb len (cap - offset) else false.

Lemma fits_at_exact (pos : Z) : (0 ≤ pos)%Z →
  ∀ len cap : nat, fits_at pos (Z.of_nat len) (Z.of_nat cap) = Nat.leb (Z.to_nat pos + len) cap.
Proof.
  intros Hpos.
  intros len cap. unfold fits_at. destruct (Z.leb_spec pos (Z.of_nat cap)).
  - destruct (Z.leb_spec (Z.of_nat len) (Z.of_nat cap - pos));
      destruct (Nat.leb_spec0 (Z.to_nat pos + len) cap); [done|lia|lia|done].
  - symmetry. apply Nat.leb_gt. lia.
Qed.

Definition write_at_contract (p : sites) :=
  ∀ offset : Z, (0 ≤ offset < 2 ^ 64)%Z →
    let off := Z.to_nat offset in
    Z.of_nat off = offset ∧
    (∀ len cap : nat, fits_at offset (Z.of_nat len) (Z.of_nat cap) =
                      Nat.leb (off + len) cap) ∧
    write_contract p off.

Theorem certify_write_at p : cleanup p = holder p → write_at_contract p.
Proof.
  intros Hd offset Ho. cbv zeta.
  split; first lia. split; last by apply certify_write.
  by apply fits_at_exact; lia.
Qed.

(* All fractions describe the process, handle generation, logical owner,
   backing, capacity and every slot, including initialization gaps. A
   borrower receives no authority to overwrite or release this image. *)
Definition image (b : block) : list nat :=
  let h := key b in
  process h :: slot h :: generation h :: owner h :: storage b :: capacity b :: fields b.

Section SnapshotRules.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.
  Definition borrower (c : cmd) (s : mem) (a : answer) (b : block) :=
    ∀ γ q, ownP s ∗ EbiRead.view γ q (image b) ⊢
      WP c {{ v, ⌜v = Exit a s⌝ ∗ ownP s ∗ EbiRead.view γ q (image b) }}.
  Definition restored (c : cmd) (s : mem) (a : answer) (b : block) :=
    ∀ γ seen, ownP s ∗ EbiRead.control γ (image b) ∗ EbiRead.view γ 1 seen ⊢
      WP c {{ v, ⌜v = Exit a s ∧ seen = image b⌝ ∗ ownP s ∗
                 EbiRead.control γ (image b) ∗ EbiRead.view γ 1 (image b) }}.

  Lemma borrower_step c s a b : next c s = finish a s → borrower c s a b.
  Proof.
    intros Hstep γ q. iIntros "[Hs Hview]".
    iApply ownP_lift_step.
    iMod (fupd_mask_subseteq ∅) as "Hclose"; first set_solver.
    iModIntro. iExists s. iSplit.
    { iPureIntro. exists [],(Done (Exit a s)),s,[].
      exact (conj Hstep (conj eq_refl eq_refl)). }
    iSplitL "Hs"; first by iNext.
    iNext. iIntros (k d u fs [Hnext [-> ->]]) "Ht".
    rewrite Hstep in Hnext. inversion Hnext; subst.
    iMod "Hclose" as "_". iModIntro. iSplitL "Ht Hview"; last done.
    iApply wp_value'. iFrame. done.
  Qed.

  (* Only one half enters the WP for the borrower. The caller keeps the
     complementary fraction and its control token across the step. *)
  Lemma restore_read c s a b : borrower c s a b → restored c s a b.
  Proof.
    intros Hborrow γ seen. iIntros "(Hs & Htoken & Hfull)".
    iDestruct (EbiRead.control_agree with "Htoken Hfull") as %Hagree. subst seen.
    iDestruct (EbiRead.divide with "Hfull") as "[Hkept Hloan]".
    iApply (wp_wand with "[Hs Hloan]").
    { iApply (Hborrow γ (1 / 2)%Qp). iFrame. }
    iIntros (v) "(%Hv & Ht & Hloan)".
    iSplit; first done. iFrame "Ht Htoken".
    iApply EbiRead.divide. iFrame.
  Qed.
End SnapshotRules.

Definition read_exit (c : cmd) s a b :=
  live s = Some b ∧ format b = Raw ∧
  (∀ Σ (G : ownPGS L Σ) (R : EbiRead.readG Σ),
    @borrower Σ G R c s a b ∧ @restored Σ G R c s a b) ∧
  ensures c s a s.

Lemma read_complete c s a b :
  live s = Some b → format b = Raw → next c s = finish a s → read_exit c s a b.
Proof.
  intros Hb Hraw Hstep.
  split; first done. split; first done. split.
  { intros Σ G R. split; [apply borrower_step|apply restore_read; apply borrower_step]; done. }
  assert (run c s (Exit a s) s) as Hrun by (eapply advance; [exact Hstep|constructor]).
  (* The adequacy proof uses the split and restored permission, including
     on failed reads. The deterministic trace also fixes the final state. *)
  assert (adequate NotStuck c s (λ v _, v = Exit a s)) as Had.
  { apply (ownP_adequacy #[ownPΣ L; EbiRead.readΣ]). intros G.
    iIntros "Hs". iApply fupd_wp.
    iMod (EbiRead.alloc (image b)) as (γ) "[Htoken Hfull]".
    iModIntro. iApply (wp_wand with "[-]").
    { iApply (restore_read c s a b (borrower_step c s a b Hstep) γ (image b)). iFrame. }
    iIntros (v) "(%Hv & _)". by iPureIntro; destruct Hv. }
  by apply (finish_adequate _ _ _ _ Hrun Had).
Qed.

Definition present (x : option nat) := match x with Some _ => true | None => false end.
Definition extract (x : option nat) := match x with Some b => b | None => 0 end.

Lemma decode_range slots :
  if forallb present slots then
    read_codes (map code_byte slots) = Some (map extract slots) ∧
    map (@Some nat) (map extract slots) = slots
  else read_codes (map code_byte slots) = None ∧ In None slots.
Proof.
  induction slots as [|[b|] xs IH]; cbn.
  - done.
  - destruct (forallb present xs); destruct IH as [Hread Hmask]; rewrite Hread; cbn.
    + split; first done. by rewrite Hmask.
    + split; first done. by right.
  - split; first done. by left.
Qed.

Lemma separate_copy e backing : backing < fresh e backing.
Proof. unfold fresh. induction (frame e); cbn in *; lia. Qed.

(* The result is an independent value. Its backing differs from the input
   and every member of the caller's frame. No exit changes any part of s. *)
Definition read_contract r off len :=
  ∀ e g address (old : list (option nat)), length old ≤ credit e →
    let h := Handle (pid e) (length (frame e)) g (holder (source r)) in
    let b := Block h address Raw (length old) (map code_byte old) in
    let s := M e (credit e - length old) g (Some b) [] in
    let exit := λ a, read_exit (Snapshot r off len) s a b in
    let selected := firstn len (skipn off old) in
    if Nat.leb (off + len) (length old) then
      if forallb present selected then
        let data := map extract selected in
        length data = len ∧ map (@Some nat) data = selected ∧
        match injection e with
        | ReadFailed => exit SnapshotFailed
        | _ =>
            let copy := fresh e address in
            address < copy ∧ (∀ other, In other (frame e) → storage other < copy) ∧
            exit (Copied copy data)
        end
      else In None selected ∧ exit Uninitialized
    else exit Bounds.

Lemma certify_read r off len : valid_read r = true → read_contract r off len.
Proof.
  intros Hvalid e g address old Hcap. cbv zeta.
  set (b := Block _ address _ _ _). set (s := M _ _ _ _ _).
  assert (Hread : ∀ a, read_bytes s b off len = finish a s →
                   read_exit (Snapshot r off len) s a b).
  { intros a H. apply read_complete; try done.
    cbn [next s live]. rewrite Hvalid. unfold allowed.
    cbn [b key owner process generation slot s ambient epoch format].
    by repeat rewrite Nat.eqb_refl. }
  unfold read_bytes in Hread.
  cbn [s ambient b capacity fields storage] in Hread.
  destruct (Nat.leb (off + len) (length old)) eqn:Hfits; last by apply Hread.
  rewrite skipn_map firstn_map in Hread.
  pose proof (decode_range (firstn len (skipn off old))) as Hdecode.
  destruct (forallb present (firstn len (skipn off old))).
  - destruct Hdecode as [Hval Hmask]. rewrite Hval in Hread.
    split.
    + apply Nat.leb_le in Hfits. rewrite length_map length_firstn length_skipn. lia.
    + split; first done. destruct (injection e).
      all: first [apply Hread; done|split; first apply separate_copy].
      all: split; [intros; by apply disjoint|by apply Hread].
  - destruct Hdecode as [Hnone Hin]. rewrite Hnone in Hread.
    split; first done. by apply Hread.
Qed.

Definition read_at_contract r :=
  valid_read r = true ∧ EbiRead.laws ∧
  ∀ start count : Z, (0 ≤ start < 2 ^ 64)%Z → (0 ≤ count < 2 ^ 64)%Z →
    let off := Z.to_nat start in let len := Z.to_nat count in
    Z.of_nat off = start ∧ Z.of_nat len = count ∧
    (∀ cap : nat, fits_at start count (Z.of_nat cap) = Nat.leb (off + len) cap) ∧
    read_contract r off len.

Theorem certify_read_at r : valid_read r = true → read_at_contract r.
Proof.
  intros Hr. split; first done. split; first apply EbiRead.certify.
  intros start count Hstart Hcount. cbv zeta.
  split; first lia. split; first lia. split; last by apply certify_read.
  intros cap. unfold fits_at. destruct (Z.leb_spec start (Z.of_nat cap)).
  - destruct (Z.leb_spec count (Z.of_nat cap - start));
      destruct (Nat.leb_spec0 (Z.to_nat start + Z.to_nat count) cap); [done|lia|lia|done].
  - symmetry. apply Nat.leb_gt. lia.
Qed.

(* Only the contents of the image may change. The caller retains the
   right to dispose of exactly this object, including its generation. *)
Definition retained_identity (b : block) : list nat :=
  let h := key b in
  [process h; slot h; generation h; owner h; storage b; capacity b].

Section WriteRules.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.
  Definition mut_borrower (c : cmd) (s : mem) (a : answer) (t : mem) (b b' : block) :=
    ∀ γ, ownP s ∗ EbiMut.writer γ (image b) ⊢
      WP c {{ v, ⌜v = Exit a t⌝ ∗ ownP t ∗ EbiMut.writer γ (image b') }}.
  Definition mut_returned (c : cmd) (s : mem) (a : answer) (t : mem) (b b' : block) :=
    ∀ γ, ownP s ∗ EbiMut.dispose γ (retained_identity b) ∗ EbiMut.writer γ (image b) ⊢
      WP c {{ v, ⌜v = Exit a t⌝ ∗ ownP t ∗
                 EbiMut.dispose γ (retained_identity b') ∗ EbiMut.writer γ (image b') }}.

  Lemma mut_step c s a t b b' : next c s = finish a t → mut_borrower c s a t b b'.
  Proof.
    intros Hstep γ. iIntros "[Hs Hw]".
    iApply ownP_lift_step.
    iMod (fupd_mask_subseteq ∅) as "Hclose"; first set_solver.
    iModIntro. iExists s. iSplit.
    { iPureIntro. exists [],(Done (Exit a t)),t,[].
      exact (conj Hstep (conj eq_refl eq_refl)). }
    iSplitL "Hs"; first by iNext.
    iNext. iIntros (k d u fs [Hnext [-> ->]]) "Ht".
    rewrite Hstep in Hnext. inversion Hnext; subst.
    iMod (EbiMut.update γ (image b) (image b') with "Hw") as "Hw".
    iMod "Hclose" as "_". iModIntro. iSplitL "Ht Hw"; last done.
    iApply wp_value'. iFrame. done.
  Qed.

  Lemma restore_mut c s a t b b' :
    retained_identity b = retained_identity b' →
    mut_borrower c s a t b b' → mut_returned c s a t b b'.
  Proof.
    intros Hsame Hborrow γ. iIntros "(Hs & Hd & Hw)".
    iApply (wp_wand with "[Hs Hw]").
    { iApply (Hborrow γ). iFrame. }
    iIntros (v) "(%Hv & Ht & Hw)". rewrite <- Hsame. iFrame. done.
  Qed.
End WriteRules.

Definition mut_exit c s a t b b' writes sent :=
  live s = Some b ∧ live t = Some b' ∧ retained_identity b = retained_identity b' ∧
  measure (log t) = Charges writes 0 0 0 sent ∧
  (∀ Σ (G : ownPGS L Σ) (R : EbiRead.readG Σ),
    @mut_borrower Σ G R c s a t b b' ∧ @mut_returned Σ G R c s a t b b') ∧
  owner_exit c s a t.

Lemma mut_complete c s a t b b' writes sent :
  live s = Some b → live t = Some b' → retained_identity b = retained_identity b' →
  measure (log t) = Charges writes 0 0 0 sent →
  (apart s → apart t) → next c s = finish a t → mut_exit c s a t b b' writes sent.
Proof.
  intros Hb Hb' Hsame Hcost Hsep Hstep.
  do 4 (split; first done). split.
  { intros Σ G R. split; [apply mut_step|apply restore_mut; [done|apply mut_step]]; done. }
  split; last done.
  assert (run c s (Exit a t) t) as Hrun by (eapply advance; [exact Hstep|constructor]).
  assert (adequate NotStuck c s (λ v _, v = Exit a t)) as Had.
  { apply (ownP_adequacy #[ownPΣ L; EbiRead.readΣ]). intros G.
    iIntros "Hs". iApply fupd_wp.
    iMod (EbiMut.alloc (retained_identity b) (image b)) as (γ) "[Hd Hw]".
    iModIntro. iApply (wp_wand with "[-]").
    { iApply (restore_mut c s a t b b' Hsame (mut_step c s a t b b' Hstep) γ). iFrame. }
    iIntros (v) "(%Hv & _)". done. }
  by apply (finish_adequate _ _ _ _ Hrun Had).
Qed.

Definition mut_contract r off :=
  (preserved_span off ∧ initialized_span off) ∧
  ∀ e g backing (old : list (option nat)) (data : list nat), length old ≤ credit e →
    let p := mut_source r in
    let h := Handle (pid e) (length (frame e)) g (holder p) in
    let b := Block h backing Raw (length old) (map code_byte old) in
    let s := M e (credit e - length old) g (Some b) [] in
    let exit := λ a t b', mut_exit (Mutate r off data) s a t b b' in
    if Nat.leb (off + length data) (length old) then
      let new := firstn off old ++ map (@Some nat) data ++ skipn (off + length data) old in
      let b' := Block h backing Raw (length old) (map code_byte new) in
      match injection e with
      | StoreFailed => exit Trap s b 0 0
      | _ => exit Stored (M e (credit e - length old) g (Some b')
                     [Changed (commit p) b' (ByteWrite off data)]) b' 1 (length data)
      end
    else exit Bounds s b 0 0.

Lemma certify_mut r off : valid_mut r = true → mut_contract r off.
Proof.
  intros Hr. split; first (split; [apply correct_span|apply correct_initialization]).
  intros e g backing old data Hcap. cbv zeta.
  set (b := Block _ backing _ _ (map code_byte old)). set (s := M _ _ _ (Some b) []).
  assert (Hnext : next (Mutate r off data) s = mutate_bytes (mut_source r) s b off data).
  { cbn [next s live]. rewrite Hr. unfold allowed.
    cbn [b key owner process generation slot s ambient epoch format].
    by repeat rewrite Nat.eqb_refl. }
  unfold mutate_bytes in Hnext. cbn [s ambient b capacity fields] in Hnext.
  destruct (Nat.leb (off + length data) (length old)).
  - rewrite !map_app -firstn_map -skipn_map map_map. destruct (injection e).
    all: apply mut_complete; try reflexivity; [by cbn [apart live s b]|exact Hnext].
  - apply mut_complete; done.
Qed.

Definition write_mut_contract r :=
  valid_mut r = true ∧ EbiMut.laws ∧
  ∀ pos : Z, (0 ≤ pos < 2 ^ 64)%Z →
    let off := Z.to_nat pos in
    Z.of_nat off = pos ∧
    (∀ len cap : nat, fits_at pos (Z.of_nat len) (Z.of_nat cap) =
                      Nat.leb (off + len) cap) ∧ mut_contract r off.

Theorem certify_write_mut r : valid_mut r = true → write_mut_contract r.
Proof.
  intros Hr. split; first done. split; first apply EbiMut.certify.
  intros pos Hpos. cbv zeta.
  split; first lia. split; last by apply certify_mut.
  by apply fits_at_exact; lia.
Qed.

Section SliceRules.

Lemma initialized_index (old : list (option nat)) off len i :
  off + len ≤ length old → i < len →
  forallb present (firstn len (skipn off old)) = true →
  ∃ x, nth_error old (off + i) = Some (Some x).
Proof.
  intros Hlen Hi Hready.
  assert (Hsome : nth_error old (off+i) ≠ None) by (apply nth_error_Some; lia).
  destruct (nth_error old (off+i)) as [[x|]|] eqn:Hbyte; last done.
  - by exists x.
  - assert (Hin : In None (firstn len (skipn off old))).
    { apply (nth_error_In _ i). rewrite nth_error_firstn nth_error_skipn.
      apply Nat.ltb_lt in Hi. by rewrite Hi. }
    apply forallb_forall with (x:=None) in Hready; done.
Qed.

(* The input byte was already initialized. The exact old mask survives
   even when there are gaps on both sides of the exclusive window. *)
Lemma overwrite_one (old : list (option nat)) pos prior byte :
  nth_error old pos = Some (Some prior) →
  let new := firstn pos old ++ [Some byte] ++ skipn (pos + 1) old in
  map present new = map present old ∧ nth_error new pos = Some (Some byte) ∧
  (∀ j, j ≠ pos → nth_error new j = nth_error old j).
Proof.
  revert old. induction pos as [|pos IH]; intros [|a xs] H; cbv zeta; first done.
  - cbn in H. inversion H; subst. split; first done. split; first done.
    intros [|j] Hj; done.
  - done.
  - cbn [nth_error] in H. destruct (IH xs H) as [Hmask [Hbyte Hrest]].
    cbn [Nat.add firstn skipn app map nth_error].
    split; first by rewrite Hmask. split; first done.
    intros [|j] Hj; first done. apply Hrest. lia.
Qed.

Definition slice_contract r off len i :=
  ∀ e g backing (old : list (option nat)) (byte : nat), length old ≤ credit e →
    let p := slice_source r in
    let h := Handle (pid e) (length (frame e)) g (holder p) in
    let b := Block h backing Raw (length old) (map code_byte old) in
    let s := M e (credit e - length old) g (Some b) [] in
    let exit := λ a t b', mut_exit (SlicePut r off len i byte) s a t b b' in
    let window := firstn len (skipn off old) in
    if Nat.leb (off + len) (length old) then
      if forallb present window then
        if Nat.ltb i len then
          let pos := off + i in
          let new := firstn pos old ++ [Some byte] ++ skipn (pos + 1) old in
          let b' := Block h backing Raw (length old) (map code_byte new) in
          (∃ x, nth_error old pos = Some (Some x)) ∧
          map present new = map present old ∧ nth_error new pos = Some (Some byte) ∧
          (∀ j, j ≠ pos → nth_error new j = nth_error old j) ∧
          match injection e with
          | StoreFailed => exit Trap s b 0 0
          | _ => exit Stored (M e (credit e - length old) g (Some b')
                    [Changed (commit p) b' (ByteWrite pos [byte])]) b' 1 1
          end
        else exit Bounds s b 0 0
      else In None window ∧ exit Uninitialized s b 0 0
    else exit Bounds s b 0 0.

Lemma certify_slice r off len i : valid_slice r = true → slice_contract r off len i.
Proof.
  intros Hr e g backing old byte Hcap. cbv zeta.
  set (b := Block _ backing _ _ (map code_byte old)). set (s := M _ _ _ (Some b) []).
  assert (Hnext : next (SlicePut r off len i byte) s =
                  put_byte (slice_source r) s b off len i byte).
  { cbn [next s live]. rewrite Hr. unfold allowed.
    cbn [b key owner process generation slot s ambient epoch format].
    by repeat rewrite Nat.eqb_refl. }
  unfold put_byte in Hnext. cbn [b capacity fields] in Hnext.
  assert (Hfits : (Nat.leb off (length old) && Nat.leb len (length old - off)) =
                  Nat.leb (off + len) (length old)).
  { destruct (Nat.leb_spec0 off (length old)), (Nat.leb_spec0 len (length old - off)),
             (Nat.leb_spec0 (off + len) (length old)); first done; try done; lia. }
  rewrite Hfits in Hnext.
  destruct (Nat.leb (off + len) (length old)) eqn:Hrange; last by apply mut_complete.
  apply Nat.leb_le in Hrange. rewrite skipn_map firstn_map in Hnext.
  pose proof (decode_range (firstn len (skipn off old))) as Hdecode.
  destruct (forallb present (firstn len (skipn off old))) eqn:Hok.
  - destruct Hdecode as [Hval _]. rewrite Hval in Hnext.
    destruct (Nat.ltb i len) eqn:Hi; last by apply mut_complete.
    apply Nat.ltb_lt in Hi.
    pose proof (initialized_index old off len i Hrange Hi Hok) as Hindex.
    split; first done. destruct Hindex as [prior Hindex].
    destruct (overwrite_one old (off+i) prior byte Hindex) as [Hmask [Hbyte Hrest]].
    do 3 (split; first done).
    unfold mutate_bytes in Hnext. cbn [b capacity fields s ambient length] in Hnext.
    assert (Hinside : Nat.leb (off+i+1) (length old) = true) by (apply Nat.leb_le; lia).
    rewrite Hinside in Hnext. rewrite !map_app -firstn_map -skipn_map.
    destruct (injection e).
    all: apply mut_complete; try reflexivity; [by cbn [apart live s b]|exact Hnext].
  - destruct Hdecode as [Hnone Hin]. rewrite Hnone in Hnext.
    split; first done. by apply mut_complete.
Qed.

Definition slice_put_contract r :=
  valid_slice r = true ∧ EbiMut.laws ∧
  ∀ start count index : Z, (0 ≤ start < 2 ^ 64)%Z → (0 ≤ count < 2 ^ 64)%Z →
    (0 ≤ index < 2 ^ 64)%Z →
    let off := Z.to_nat start in let len := Z.to_nat count in let i := Z.to_nat index in
    Z.of_nat off = start ∧ Z.of_nat len = count ∧ Z.of_nat i = index ∧
    (∀ cap : nat, fits_at start count (Z.of_nat cap) = Nat.leb (off + len) cap) ∧
    Z.ltb index count = Nat.ltb i len ∧
    (∀ cap : Z, (cap < 2 ^ 64)%Z → fits_at start count cap = true → (index < count)%Z →
       Z.of_nat (off + i) = (start + index)%Z ∧ (start ≤ start + index < cap)%Z ∧
       (start + index < 2 ^ 64)%Z) ∧
    slice_contract r off len i.

Theorem certify_slice_put r : valid_slice r = true → slice_put_contract r.
Proof.
  intros Hr. split; first done. split; first apply EbiMut.certify.
  intros start count index Hs Hn Hi. cbv zeta.
  do 3 (split; first lia).
  split.
  { intros cap. replace count with (Z.of_nat (Z.to_nat count)) at 1 by lia.
    apply fits_at_exact. lia. }
  split.
  { destruct (Z.ltb_spec index count), (Nat.ltb_spec0 (Z.to_nat index) (Z.to_nat count));
      try done; lia. }
  split; last by apply certify_slice.
  intros cap Hcap Hfit Hix. unfold fits_at in Hfit.
  destruct (Z.leb_spec start cap); last done. apply Z.leb_le in Hfit. lia.
Qed.
End SliceRules.

(* Pending values and errors follow the same explicit cleanup edge. This
   exposes the intermediate states as well as the complete execution. *)
Definition after_body r t x n e g :=
  let p := after_source r in
  let c := Guard r t x n in
  let s := empty e g in
  let b := issued p e g (Cell t) 4 [x] in
  let made := Created (acquire p) b in
  let start := M e (credit e - 4) (S g) (Some b) [made] in
  let seen := M e (credit e - 4) (S g) (Some b) [Loaded (load p) b; made] in
  let leave := λ a u reads,
    let final := M e (credit e) (S g) None (Released (pending_release r) b :: log u) in
    next (Finally r a) u = Some (Resume a,final) ∧ next (Resume a) final = finish a final ∧
    measure (log final) = Charges 0 1 reads (reads * 4) 0 ∧ ensures c s a final in
  next c s = Some (ProtectedLoad r n,start) ∧
  match injection e with
  | ReadFailed => next (ProtectedLoad r n) start = Some (Finally r Trap,start) ∧
                  leave Trap start 0
  | _ =>
      let a := if Nat.eqb n 0 then Badarith else Quotient (x / n) in
      next (ProtectedLoad r n) start = Some (Divide r x n,seen) ∧
      next (Divide r x n) seen = Some (Finally r a,seen) ∧ leave a seen 1
  end.

Definition cell_after_contract r t :=
  valid_after r = true ∧ t = canonical [117;51;50] [4] ∧ bytes t = 4 ∧ isolated ∧
  ∀ x n : nat, representable 4 x → representable 4 n →
    (n ≠ 0 → representable 4 (x / n)) ∧
    ∀ e g,
      let s := empty e g in let c := Guard r t x n in
      let refuse := λ why, next c s = finish (AllocationMismatch why) s ∧
                            ensures c s (AllocationMismatch why) s in
      if Nat.leb 4 (limit e) then
        if Nat.leb 4 (credit e) then
          match injection e with
          | AllocFailed why => refuse why
          | _ => after_body r t x n e g
          end
        else refuse OutOfQuota
      else refuse TooLarge.

Lemma run_after r t x n e g :
  t = canonical [117;51;50] [4] → 4 ≤ credit e →
  (let b := issued (after_source r) e g (Cell t) 4 [x] in
   next (Guard r t x n) (empty e g) =
     Some (ProtectedLoad r n,M e (credit e - 4) (S g) (Some b)
                            [Created (acquire (after_source r)) b])) →
  after_body r t x n e g.
Proof.
  intros Htype Hcap Hstart. unfold after_body. cbv zeta. split; first done.
  set (p := after_source r) in *.
  set (b := issued p e g (Cell t) 4 [x]) in *.
  set (made := Created (acquire p) b) in *.
  set (seen := Loaded (load p) b).
  set (state := λ events, M e (credit e - 4) (S g) (Some b) events).
  assert (Hrelease : ∀ a events,
    next (Finally r a) (state events) =
    Some (Resume a, M e (credit e) (S g) None (Released (pending_release r) b :: events))).
  { intros a events. cbn [next state live]. unfold allowed.
    cbn [b issued key pid owner process slot generation epoch ambient]. fold p.
    repeat rewrite Nat.eqb_refl. cbn [andb]. unfold retire.
    cbn [state ambient log balance epoch capacity b issued]. by rewrite Nat.sub_add. }
  assert (Hload : next (ProtectedLoad r n) (state [made]) =
      match injection e with
      | ReadFailed => Some (Finally r Trap,state [made])
      | _ => Some (Divide r x n,state [seen;made])
      end).
  { cbn [next state live]. unfold allowed.
    cbn [b issued key pid owner process slot generation epoch ambient fields format]. fold p.
    repeat rewrite Nat.eqb_refl. cbn [andb state ambient]. by destruct (injection e). }
  destruct (injection e).
  all: split; first exact Hload.
  (* If the read failed the machine has already entered the finalizer.
     Otherwise division determines the pending value or exception. *)
  3: { split; first apply Hrelease. do 2 (split; first done).
       apply complete. eapply advance; first exact Hstart. eapply advance; first exact Hload.
       eapply advance; first apply Hrelease. eapply advance; first reflexivity. constructor. }
  all: split; first done.
  all: split; first apply Hrelease.
  all: split; first done.
  all: split; first (unfold seen,b,made; rewrite Htype; reflexivity).
  all: apply complete; eapply advance; first exact Hstart.
  all: eapply advance; first exact Hload.
  all: eapply advance; first reflexivity.
  all: eapply advance; first apply Hrelease.
  all: eapply advance; first reflexivity.
  all: constructor.
Qed.

Lemma u32_div x n : representable 4 x → n ≠ 0 → representable 4 (x / n).
Proof.
  intros Hx Hn.
  assert (x / n ≤ x) as Hle by (apply Nat.Div0.div_le_upper_bound; nia).
  unfold representable in *. lia.
Qed.

Theorem certify_cell_after r t :
  valid_after r = true → t = canonical [117;51;50] [4] → bytes t = 4 →
  cell_after_contract r t.
Proof.
  intros Hr Ht Hsize.
  do 3 (split; first done). split; first exact disjoint.
  intros x n Hx Hn. split; first by apply u32_div.
  intros e g. cbv zeta.
  assert (Hx' : fits (widths t) [x] = true).
  { rewrite Ht. apply fits_exact. constructor; [done|constructor]. }
  assert (Hn' : fits [4] [n] = true) by (apply fits_exact; constructor; [done|constructor]).
  set (s := empty e g). set (c := Guard r t x n).
  assert (Hguard : next c s =
    match admission s 4 with
    | Some why => finish (AllocationMismatch why) s
    | None => publish (after_source r) s 4 (Cell t) [x] (ProtectedLoad r n)
    end).
  { cbn [next c s empty live]. by rewrite Hr Hx' Hn' Hsize. }
  assert (Hreject : ∀ why, admission s 4 = Some why →
    next c s = finish (AllocationMismatch why) s ∧ ensures c s (AllocationMismatch why) s).
  { intros why H. rewrite H in Hguard. split; first done.
    apply complete. eapply advance; first exact Hguard. constructor. }
  assert (Haccept : 4 ≤ credit e → admission s 4 = None → after_body r t x n e g).
  { intros Hcredit H. rewrite H in Hguard. apply run_after; done. }
  destruct (Nat.leb 4 (limit e)) eqn:Hl; last first.
  { apply Hreject. unfold admission. cbn [s empty ambient]. by rewrite Hl. }
  destruct (Nat.leb 4 (credit e)) eqn:Hq; last first.
  { apply Hreject. unfold admission. cbn [s empty ambient balance]. by rewrite Hl Hq. }
  destruct (injection e) eqn:Hf.
  all: first [apply Haccept; first by apply Nat.leb_le|apply Hreject].
  all: unfold admission; cbn [s empty ambient balance]; by rewrite Hl Hq Hf.
Qed.

(* Admission is specified directly from the initial table. The bound on
   a single object takes precedence over the remaining process quota. *)
Definition allocation_contract (p : sites) (n : nat) (op : work)
    (post : environment → nat → cmd → mem → Prop) :=
  ∀ e g,
    let s := empty e g in let c := Alloc p n op in
    if Nat.leb n (limit e) then
      if Nat.leb n (credit e) then
        match injection e with
        | AllocFailed why => ensures c s (AllocationError why) s
        | _ => post e g c s
        end
      else ensures c s (AllocationError OutOfQuota) s
    else ensures c s (AllocationError TooLarge) s.

Lemma rejected p n op s why :
  live s = None → admission s n = Some why →
  ensures (Alloc p n op) s (AllocationError why) s.
Proof.
  intros Hs Hr. apply complete. eapply advance; last constructor.
  cbn [next]. by rewrite Hs Hr.
Qed.
Lemma by_admission p n op post :
  (∀ e g, n ≤ credit e → admission (empty e g) n = None →
    post e g (Alloc p n op) (empty e g)) →
  allocation_contract p n op post.
Proof.
  intros H e g. cbv zeta.
  destruct (Nat.leb n (limit e)) eqn:Hl; last first.
  { apply rejected; first done. unfold admission. cbn [empty ambient]. by rewrite Hl. }
  destruct (Nat.leb n (credit e)) eqn:Hq; last first.
  { apply rejected; first done. unfold admission. cbn [empty ambient balance]. by rewrite Hl Hq. }
  destruct (injection e) eqn:Hf.
  all: first [apply H; first by apply Nat.leb_le | apply rejected; first done].
  all: unfold admission; cbn [empty ambient balance]; by rewrite Hl Hq Hf.
Qed.

Definition swap_post p t old field input e g c s :=
  let new := replacement field old input in
  let b := issued p e g (Cell t) (bytes t) old in
  let b' := issued p e g (Cell t) (bytes t) new in
  let made := [Created (acquire p) b] in
  let seen := Loaded (load p) b :: made in
  let changed := Changed (commit p) b' (cell_write t new) :: seen in
  let released := M e (credit e) (S g) None (Released (consume p) b' :: changed) in
  match injection e with
  | ReadFailed => ensures c s Trap (M e (credit e) (S g) None (Released (holder p) b :: made))
  | StoreFailed => ensures c s Trap (M e (credit e) (S g) None (Released (holder p) b :: seen))
  | ConsumeFailed => ensures c s Trap released
  | _ => ensures c s (taken field old new) released
  end.

Definition selected (t : layout) (field : option nat) :=
  match field with None => length (widths t) = 1 | Some i => i < length (widths t) end.
Definition supported (t : layout) :=
  forallb (λ w, Nat.eqb w 1 || Nat.eqb w 4) (widths t) = true.

(* Each logical field has a declared byte width. The conclusion relates
   well-formed inputs to the actual value used by the store transition. *)
Definition preserves_fields (t : layout) (field : option nat) :=
  ∀ old input width,
    Forall2 representable (widths t) old →
    let i := match field with Some k => k | None => 0 end in
    nth_error (widths t) i = Some width → representable width input →
    let new := replacement field old input in
    Forall2 representable (widths t) new ∧ nth_error new i = Some input ∧
    (∀ j, j ≠ i → nth_error new j = nth_error old j).

Lemma replace_at ws old input i w :
  Forall2 representable ws old →
  nth_error ws i = Some w → representable w input →
  let new := replacement (Some i) old input in
  Forall2 representable ws new ∧ nth_error new i = Some input ∧
  (∀ j, j ≠ i → nth_error new j = nth_error old j).
Proof.
  intros H. revert i. induction H as [|x y xs ys Hxy Htail IH].
  - intros [|i]; discriminate.
  - intros [|i] Hwidth Hinput; cbv zeta; cbn in *.
    + injection Hwidth as Heq. subst. split; first by constructor.
      split; first done. intros [|j]; first done. reflexivity.
    + specialize (IH i Hwidth Hinput). destruct IH as [Hok [Hv Hrest]].
      split; first by constructor. split; first done.
      intros [|j] Hne; first done. apply Hrest. lia.
Qed.

Lemma typed_replacement t f : selected t f → preserves_fields t f.
Proof.
  destruct f as [i|].
  - intros _ old input w H. by apply replace_at.
  - unfold selected, preserves_fields. cbn.
    destruct (widths t) as [|v [|v' vs]]; cbn; try discriminate.
    intros _ old input w H Hw Hinput. injection Hw as Heq. subst.
    inversion H; subst. match goal with H0 : Forall2 _ [] _ |- _ => inversion H0; subst end.
    split; first by constructor; [done|constructor].
    split; first done. intros [|j]; first done. reflexivity.
Qed.

(* Whole-value replacement of an incoming cell. The layout, including the
   nominal identity and padding, is preserved. No allocation or read occurs. *)
Definition entry_cell p e g address t xs :=
  Block (Handle (pid e) (length (frame e)) g (holder p)) address (Cell t) (bytes t) xs.

(* The charge is computed from the field operations that were actually
   recorded. Pairing offsets, widths and values must not lose any entry. *)
Lemma positions_length n ws : length (fst (positions n ws)) = length ws.
Proof.
  revert n. induction ws as [|w ws IH]; intros n; first done.
  cbn [positions]. specialize (IH (align n w + w)).
  destruct (positions (align n w + w) ws) as [os total]. cbn in *. by rewrite IH.
Qed.

Lemma field_bytes os ws vs :
  length os = length ws → Forall2 representable ws vs →
  change_bytes (CellWrite (combine os (combine ws vs))) = fold_right Nat.add 0 ws.
Proof.
  intros Hlen Hfit. revert os Hlen.
  induction Hfit as [|w v ws vs Hval Hrest IH]; intros [|o os] Hlen;
    cbn in *; try discriminate; first done.
  by rewrite IH; [done|lia].
Qed.

Lemma cell_write_bytes t data :
  valid_layout t → Forall2 representable (widths t) data →
  change_bytes (cell_write t data) = fold_right Nat.add 0 (widths t).
Proof.
  intros Hlayout Hdata. apply field_bytes; last done.
  unfold valid_layout in Hlayout. rewrite Hlayout. unfold canonical.
  pose proof (positions_length 0 (widths t)) as H.
  destruct (positions 0 (widths t)). done.
Qed.

Definition replace_contract p t n : Prop :=
  valid_layout t ∧ n = bytes t ∧ cleanup p = holder p ∧ supported t ∧
  (∀ vs, fits (widths t) vs = true ↔ Forall2 representable (widths t) vs) ∧
  ∀ e g address old data, n ≤ credit e →
    Forall2 representable (widths t) old → Forall2 representable (widths t) data →
    let b := entry_cell p e g address t old in
    let s := M e (credit e - n) g (Some b) [] in
    let d := cell_write t data in
    let exit := update_exit p d (fold_right Nat.add 0 (widths t)) (Replace p t data) s in
    match injection e with
    | StoreFailed => exit Trap (M e (credit e) g None [Released (holder p) b])
    | _ =>
        let b' := entry_cell p e g address t data in
        exit (Returned (key b)) (M e (credit e - n) g (Some b') [Changed (commit p) b' d])
    end.

Theorem certify_replace p t n :
  valid_layout t → n = bytes t → cleanup p = holder p → supported t →
  replace_contract p t n.
Proof.
  intros Hlayout -> Hd Hwidth.
  split; first done. split; first done. split; first done. split; first done.
  split; first apply fits_exact.
  intros e g address old data Hcap Hold Hdata.
  pose proof (cell_write_bytes t data Hlayout Hdata) as Hbytes.
  apply fits_exact in Hold. apply fits_exact in Hdata.
  cbv zeta. destruct (injection e) eqn:Hf.
  all: apply update_complete;
    [by cbn [apart live]|by cbn; rewrite ?Hd; repeat split; f_equal|].
  all: eapply advance;
    [cbn [next live]; unfold allowed; cbn; repeat rewrite Nat.eqb_refl;
     destruct (equal_layout t t); [rewrite Hold Hdata Hf; reflexivity|contradiction] | ].
  all: try apply stop.
  apply (release_run p e g (entry_cell p e g address t old)); try done.
  unfold allowed. cbn. by repeat rewrite Nat.eqb_refl.
Qed.

Definition swap_contract p t n field : Prop :=
  valid_layout t ∧ n = bytes t ∧ cleanup p = holder p ∧ selected t field ∧
  supported t ∧ isolated ∧ preserves_fields t field ∧
  ∀ old input, allocation_contract p n (Swap t old field input) (swap_post p t old field input).

Local Ltac owned_step Hf :=
  eapply advance; [cbn [next live record publish]; unfold allowed; cbn;
                   repeat rewrite Nat.eqb_refl; rewrite Hf; reflexivity|].
Local Ltac drop_live p e g b :=
  apply (release_run p e (S g) b); try done;
  unfold allowed; cbn; by repeat rewrite Nat.eqb_refl.

Theorem certify_swap p t n field :
  valid_layout t → n = bytes t → cleanup p = holder p → selected t field →
  supported t → swap_contract p t n field.
Proof.
  intros Hlayout -> Hd Hfield Hwidth.
  split; first done. split; first done. split; first done.
  split; first done. split; first done. split; first exact disjoint.
  split; first by apply typed_replacement.
  intros old input. apply by_admission. intros e g Hcap Halloc.
  unfold swap_post. cbv zeta.
  destruct (injection e) eqn:Hf.
  all: apply complete; eapply advance;
    [cbn [next empty live]; rewrite Halloc; reflexivity|].
  all: owned_step Hf.
  3: drop_live p e g (issued p e g (Cell t) (bytes t) old).
  all: owned_step Hf.
  3: drop_live p e g (issued p e g (Cell t) (bytes t) old).
  all: eapply advance; last apply stop.
  all: cbn [next live publish record]; unfold allowed; cbn;
       repeat rewrite Nat.eqb_refl; rewrite Hf; cbn; unfold finish, retire; cbn;
       by rewrite Nat.sub_add.
Qed.

Definition encode_post p n data e g c s :=
  let b := issued p e g Raw n (repeat 0 n) in
  let xs := data ++ skipn (length data) (repeat 0 n) in
  let b' := issued p e g Raw n xs in
  let made := [Created (acquire p) b] in
  let dropped := M e (credit e) (S g) None (Released (holder p) b :: made) in
  let frozen := M e (credit e) (S g) None
                  (Released (consume p) b' :: Changed (commit p) b' (ByteWrite 0 data) :: made) in
  if Nat.leb (length data) n then
    match injection e with
    | StoreFailed => ensures c s Trap dropped
    | ConsumeFailed => ensures c s Trap frozen
    | _ => ensures c s (Encoded xs) frozen
    end
  else ensures c s Bounds dropped.

Definition encode_contract p n : Prop :=
  cleanup p = holder p ∧ isolated ∧ frozen_span n ∧
  ∀ data, allocation_contract p n (Encode data) (encode_post p n data).

Theorem certify_encode p n : cleanup p = holder p → encode_contract p n.
Proof.
  intros Hd. split; first done. split; first exact disjoint.
  split; first apply correct_freeze.
  intros data. apply by_admission. intros e g Hcap Halloc.
  unfold encode_post. cbv zeta.
  destruct (Nat.leb (length data) n) eqn:Hw; last first.
  { apply complete. eapply advance.
    - cbn [next empty live]. rewrite Halloc. reflexivity.
    - eapply advance.
      + cbn [next live publish]. unfold allowed. cbn. repeat rewrite Nat.eqb_refl.
        cbn [andb]. unfold write_bytes. cbn. by rewrite Hw.
      + drop_live p e g (issued p e g Raw n (repeat 0 n)). }
  destruct (injection e) eqn:Hf.
  all: apply complete; eapply advance;
    [cbn [next empty live]; rewrite Halloc; reflexivity|].
  all: eapply advance;
    [cbn [next live publish]; unfold allowed; cbn; repeat rewrite Nat.eqb_refl;
     cbn [andb]; unfold write_bytes; cbn; rewrite Hw Hf; reflexivity|].
  4: drop_live p e g (issued p e g Raw n (repeat 0 n)).
  all: eapply advance; last apply stop.
  all: cbn [next live publish record]; unfold allowed; cbn;
       repeat rewrite Nat.eqb_refl; rewrite Hf; cbn; unfold finish, retire; cbn;
       by rewrite Nat.sub_add.
Qed.

End EbiStorage.
