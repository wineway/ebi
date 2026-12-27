(* The single-allocation fragment is sequential. Live slots from the caller
   form a finite table indexed by position. The one local slot is disjoint.
   Receipts and exit snapshots belong to the model only. *)
From Stdlib Require Import Arith.PeanoNat Lia.
From iris.proofmode Require proofmode.
From iris.program_logic Require ownp adequacy.
From iris.prelude Require options.

Module EbiReserve.
Import iris.proofmode.proofmode iris.program_logic.ownp iris.program_logic.adequacy.
Import iris.prelude.options.
Record buffer := Buffer {
  old_generation : nat; old_owner : nat; old_site : nat; contents : list nat
}.

Fixpoint occupied (xs : list buffer) : nat :=
  match xs with
  | [] => 0
  | x :: rest => length (contents x) + occupied rest
  end.

Inductive cause := OOM | SystemLimit.
Record environment := Env {
  others : list buffer; quota : nat; max_size : nat; fault : option cause
}.
Definition available (e : environment) : nat := quota e - occupied (others e).

Record handle := Handle {
  slot : nat; generation : nat; resource : nat; origin : nat
}.
Record receipt := Receipt { key : handle; capacity : nat }.
Record mem := M {
  ambient : environment; balance : nat; epoch : nat;
  active : option receipt; releases : list receipt
}.

Definition initial (e : environment) (g : nat) := M e (available e) g None [].
Definition issue (s : mem) (owner site k : nat) :=
  Receipt (Handle (length (others (ambient s))) (S (epoch s)) owner site) k.
Definition debit (s : mem) (r : receipt) :=
  M (ambient s) (balance s - capacity r) (S (epoch s)) (Some r) (releases s).
Definition refund (s : mem) (r : receipt) :=
  M (ambient s) (balance s + capacity r) (epoch s) None (r :: releases s).

(* Each release gets the dynamic handle of its source operand, and the
   compiler's ownership plan supplies the resource responsible for it. *)
Definition target (r : receipt) (owner : nat) :=
  Handle (slot (key r)) (generation (key r)) owner (origin (key r)).
Definition matches (h k : handle) :=
  Nat.eqb (slot h) (slot k) && Nat.eqb (generation h) (generation k) &&
  Nat.eqb (resource h) (resource k) && Nat.eqb (origin h) (origin k).

Inductive failure := TooLarge | OutOfQuota | Backing (why : cause).
Definition admission (s : mem) (k : nat) : option failure :=
  if Nat.leb k (max_size (ambient s)) then
    if Nat.leb k (balance s) then option_map Backing (fault (ambient s))
    else Some OutOfQuota
  else Some TooLarge.

Inductive answer :=
| Ok (reported : nat) (acquired : receipt)
| Error (why : failure).
Record observation := Exit { value : answer; snapshot : mem }.
Inductive cmd :=
| Alloc (requested reported owner site : nat) (release : bool) (dropped : nat)
| Drop (reported : nat) (operand : handle)
| Finish (reported : nat) (acquired : receipt)
| Done (o : observation).

Definition result (c : cmd) : option observation :=
  match c with Done o => Some o | _ => None end.

Definition next (c : cmd) (s : mem) : option (cmd * mem) :=
  match c, active s with
  | Alloc k r owner site release dropped, None =>
      match admission s k with
      | Some why => Some (Done (Exit (Error why) s), s)
      | None =>
          let a := issue s owner site k in
          Some ((if release then Drop r (target a dropped) else Finish r a),
                debit s a)
      end
  | Drop r h, Some live =>
      if matches h (key live) then Some (Finish r live, refund s live) else None
  | Finish r a, _ => Some (Done (Exit (Ok r a) s), s)
  | _, _ => None
  end.

Definition step (c : cmd) (s : mem) (events : list unit) (d : cmd)
                (t : mem) (forks : list cmd) :=
  next c s = Some (d,t) ∧ events = [] ∧ forks = [].

Lemma laws : LanguageMixin Done result step.
Proof.
  constructor.
  - done.
  - intros c v. destruct c; simpl; congruence.
  - intros c s k d t fs [H _]. destruct c; simpl in *; congruence.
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

Definition fits (e : environment) (k : nat) :=
  k ≤ max_size e ∧ k ≤ available e ∧ fault e = None.
Definition permitted (e : environment) (k : nat) (why : failure) :=
  match why with
  | TooLarge => max_size e < k
  | OutOfQuota => k ≤ max_size e ∧ available e < k
  | Backing reason => k ≤ max_size e ∧ k ≤ available e ∧ fault e = Some reason
  end.

Lemma admission_ok e g k :
  admission (initial e g) k = None ↔ fits e k.
Proof.
  unfold admission, fits. cbn [initial balance ambient].
  destruct (Nat.leb k (max_size e)) eqn:Hl; last first.
  { apply Nat.leb_gt in Hl. split; [discriminate|intros [? _]; lia]. }
  destruct (Nat.leb k (available e)) eqn:Hq; last first.
  { apply Nat.leb_gt in Hq. split; [discriminate|intros [_ [? _]]; lia]. }
  apply Nat.leb_le in Hl, Hq.
  destruct (fault e); simpl; intuition congruence.
Qed.

Lemma admission_error e g k why :
  admission (initial e g) k = Some why → permitted e k why.
Proof.
  unfold admission. cbn [initial balance ambient].
  destruct (Nat.leb k (max_size e)) eqn:Hl; last first.
  { intros H. inversion H; subst. by apply Nat.leb_gt. }
  apply Nat.leb_le in Hl.
  destruct (Nat.leb k (available e)) eqn:Hq; last first.
  { intros H. inversion H; subst. split; [done|by apply Nat.leb_gt]. }
  apply Nat.leb_le in Hq.
  destruct (fault e) eqn:Hf; intros H; inversion H; subst. by repeat split.
Qed.

Definition post (n owner site : nat) (e : environment) (g : nat) (o : observation) :=
  match value o with
  | Ok r a =>
      fits e (S n) ∧ r = S n ∧ capacity a = r ∧
      key a = Handle (length (others e)) (S g) owner site ∧
      snapshot o = M e (available e) (S g) None [a]
  | Error why => permitted e (S n) why ∧ snapshot o = initial e g
  end.

(* The success trace includes the live, charged state. The resource in
   the receipt is historical at exit, with no remaining local owner. *)
Definition success_path (k owner site : nat) (e : environment) (g : nat) (c : cmd) :=
  let a := Receipt (Handle (length (others e)) (S g) owner site) k in
  let held := M e (available e - k) (S g) (Some a) [] in
  let released := M e (available e) (S g) None [a] in
  next c (initial e g) = Some (Drop k (key a), held) ∧
  rtc erased_step ([c],initial e g) ([Done (Exit (Ok k a) released)],released).

Definition valid (n requested reported owner site : nat)
                 (release : bool) (dropped : nat) : Prop :=
  ∀ e g,
    let c := Alloc requested reported owner site release dropped in
    let s := initial e g in
    adequate NotStuck c s (λ a t, post n owner site e g a ∧ snapshot a = t) ∧
    sn erased_step ([c],s) ∧
    (∃ a t, rtc erased_step ([c],s) ([Done a],t)) ∧
    (fits e (S n) → success_path (S n) owner site e g c).

Lemma release_step e g k r owner site :
  k ≤ available e →
  let a := issue (initial e g) owner site k in
  next (Drop r (key a)) (debit (initial e g) a) =
  Some (Finish r a, M e (available e) (S g) None [a]).
Proof.
  intros Hfit. cbn [next matches initial debit issue active key].
  unfold matches. repeat rewrite Nat.eqb_refl. cbn.
  unfold refund. cbn. by rewrite Nat.sub_add.
Qed.

Lemma successful_run e g k r owner site :
  fits e k →
  let a := issue (initial e g) owner site k in
  let released := M e (available e) (S g) None [a] in
  run (Alloc k r owner site true owner) (initial e g) (Exit (Ok r a) released) released.
Proof.
  intros Hfit a released.
  eapply (advance _ _ (Drop r (key a)) (debit (initial e g) a)).
  { cbn [next initial active]. rewrite (proj2 (admission_ok e g k) Hfit). done. }
  eapply advance; first by apply release_step, Hfit.
  eapply advance; [done|constructor].
Qed.

Theorem certify (n requested reported owner site : nat) (release : bool) (dropped : nat) :
  requested = S n → reported = S n → release = true → dropped = owner →
  valid n requested reported owner site release dropped.
Proof.
  intros -> -> -> -> e g.
  destruct (admission (initial e g) (S n)) as [why|] eqn:H.
  - assert (run (Alloc (S n) (S n) owner site true owner) (initial e g)
             (Exit (Error why) (initial e g)) (initial e g)) as Hrun.
    { eapply advance; last constructor. cbn [next initial active]. by rewrite H. }
    split.
    + eapply run_adequate; first exact Hrun; last done.
      split; last done. by eapply admission_error.
    + split; first exact (termination _ _ _ _ Hrun).
      split; first by do 2 eexists; apply (trace _ _ _ _ Hrun).
      intros Hfits. rewrite (proj2 (admission_ok e g (S n)) Hfits) in H. discriminate.
  - pose proof (proj1 (admission_ok e g (S n)) H) as Hfits.
    pose proof (successful_run e g (S n) (S n) owner site Hfits) as Hrun.
    split.
    + eapply run_adequate; first exact Hrun; last done.
      split; first exact Hfits. done.
    + split; first exact (termination _ _ _ _ Hrun).
      split; first by do 2 eexists; apply (trace _ _ _ _ Hrun).
      intros _. split; last exact (trace _ _ _ _ Hrun).
      cbn [next initial active]. by rewrite H.
Qed.
End EbiReserve.
