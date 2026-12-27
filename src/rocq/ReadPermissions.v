(* A read observes a complete storage identity, generation and initialization
   map. Fractions describe concurrent observations of this same image, so two
   readers can select overlapping slices. The authoritative token stays with
   the caller. Mutation and disposal require it together with all fractions. *)
From iris.algebra Require agree.
From iris.algebra.lib Require frac_auth.
From iris.base_logic.lib Require own.
From iris.proofmode Require proofmode.
From iris.prelude Require options.

Module EbiRead.
Import iris.algebra.agree iris.algebra.lib.frac_auth iris.base_logic.lib.own.
Import iris.proofmode.proofmode iris.prelude.options.

Definition name := gname.
Class readG Σ := ReadG {
  #[local] read_inG :: inG Σ (frac_authR (agreeR (leibnizO (list nat))))
}.
Definition readΣ : gFunctors :=
  #[GFunctor (frac_authR (agreeR (leibnizO (list nat))))].
Global Instance subG_readΣ {Σ} : subG readΣ Σ → readG Σ.
Proof. solve_inG. Qed.

Section Interface.
  Context `{!readG Σ}.

  Definition control (γ : name) (xs : list nat) : iProp Σ :=
    own γ (●F (to_agree (A:=leibnizO (list nat)) xs)).
  Definition view (γ : name) (q : Qp) (xs : list nat) : iProp Σ :=
    own γ (◯F{q} (to_agree (A:=leibnizO (list nat)) xs)).

  Lemma alloc xs : ⊢ |==> ∃ γ, control γ xs ∗ view γ 1 xs.
  Proof.
    pose (a := to_agree (A:=leibnizO (list nat)) xs).
    iMod (own_alloc (●F a ⋅ ◯F a)) as (γ) "[Hc Hv]".
    { by apply frac_auth_valid. }
    iModIntro. iExists γ. iFrame.
  Qed.

  Lemma partition γ q1 q2 xs :
    view γ (q1 + q2) xs ⊣⊢ view γ q1 xs ∗ view γ q2 xs.
  Proof. by rewrite /view -own_op -frac_auth_frag_op -core_id_dup. Qed.

  Lemma divide γ q xs : view γ q xs ⊣⊢ view γ (q / 2) xs ∗ view γ (q / 2) xs.
  Proof. by rewrite -partition Qp.div_2. Qed.

  Lemma agree γ q1 q2 xs ys :
    view γ q1 xs -∗ view γ q2 ys -∗ ⌜xs = ys⌝.
  Proof.
    iIntros "H1 H2". iDestruct (own_valid_2 with "H1 H2") as %H.
    iPureIntro. apply frac_auth_frag_op_valid in H as [_ Ha].
    by apply to_agree_op_inv_L in Ha.
  Qed.

  Lemma control_agree γ q xs ys :
    control γ xs -∗ view γ q ys -∗ ⌜xs = ys⌝.
  Proof.
    iIntros "Hc Hv". iDestruct (own_valid_2 with "Hc Hv") as %H.
    iPureIntro. symmetry. apply frac_auth_included_total in H.
    by apply to_agree_included_L in H.
  Qed.

  Lemma unique γ xs ys : control γ xs -∗ control γ ys -∗ False.
  Proof.
    iIntros "H1 H2". iDestruct (own_valid_2 with "H1 H2") as %H.
    by apply frac_auth_auth_op_valid in H.
  Qed.

  Lemma no_write γ q xs ys :
    view γ q xs -∗ control γ ys -∗ view γ 1 ys -∗ False.
  Proof.
    iIntros "H1 _ H2". iDestruct (own_valid_2 with "H1 H2") as %H.
    apply frac_auth_frag_op_valid in H as [Hle _].
    by apply Qp.not_add_le_r in Hle.
  Qed.

  Lemma take γ q xs : (q ≤ 1)%Qp → view γ 1 xs ⊢ view γ q xs.
  Proof.
    intros [Hlt | Heq]%Qp.le_lteq; last by rewrite Heq.
    apply Qp.lt_sum in Hlt as [p Hp].
    rewrite Hp partition. iIntros "[H _]". done.
  Qed.

  (* A basic update preserves every compatible frame. In particular, an
     operation on a live loan must tolerate the caller retaining control. *)
  Lemma no_live_upgrade γ q xs ys :
    control γ xs -∗ view γ q xs -∗ (view γ q xs -∗ |==> control γ ys) -∗ False.
  Proof.
    iIntros "Hc Hv Hpromote". iApply bupd_elim.
    iMod ("Hpromote" with "Hv") as "Hc'".
    iModIntro. iApply (unique with "Hc Hc'").
  Qed.

  (* Allocate a real loan of the requested size, including a complete
     view. Soundness rules out every outcome incompatible with the caller. *)
  Lemma no_conflict q xs (bad : name → iProp Σ) :
    (q ≤ 1)%Qp → (∀ γ, control γ xs -∗ bad γ -∗ False) →
    ¬ (∀ γ, view γ q xs ⊢ |==> bad γ).
  Proof.
    intros Hle Hconflict Hupdate. apply (pure_soundness (PROP:=iPropI Σ)).
    apply uPred.bupd_soundness; first apply _.
    iMod (alloc xs) as (γ) "[Hc Hv]".
    iPoseProof (take γ q xs Hle with "Hv") as "Hq".
    iMod (Hupdate γ with "Hq") as "Hbad".
    iModIntro. iApply (Hconflict γ with "Hc Hbad").
  Qed.

  Lemma no_promotion q xs ys :
    (q ≤ 1)%Qp → ¬ (∀ γ, view γ q xs ⊢ |==> control γ ys).
  Proof.
    intros Hle. apply (no_conflict q xs (λ γ, control γ ys) Hle).
    intros γ. apply unique.
  Qed.

  Lemma no_retag q1 q2 xs ys :
    (q1 ≤ 1)%Qp → xs ≠ ys → ¬ (∀ γ, view γ q1 xs ⊢ |==> view γ q2 ys).
  Proof.
    intros Hle Hne. apply (no_conflict q1 xs (λ γ, view γ q2 ys) Hle).
    iIntros (γ) "Hc Hv". iDestruct (control_agree with "Hc Hv") as %Hagree.
    done.
  Qed.

  Definition rules : Prop :=
    (∀ γ q1 q2 xs, view γ (q1 + q2) xs ⊣⊢ view γ q1 xs ∗ view γ q2 xs) ∧
    (∀ γ q1 q2 xs ys, view γ q1 xs -∗ view γ q2 ys -∗ ⌜xs = ys⌝) ∧
    (∀ γ q xs ys, control γ xs -∗ view γ q ys -∗ ⌜xs = ys⌝) ∧
    (∀ γ xs ys, control γ xs -∗ control γ ys -∗ False) ∧
    (∀ γ q xs ys, view γ q xs -∗ control γ ys -∗ view γ 1 ys -∗ False) ∧
    (∀ q xs ys, (q ≤ 1)%Qp → ¬ (∀ γ, view γ q xs ⊢ |==> control γ ys)) ∧
    (∀ γ q xs ys, control γ xs -∗ view γ q xs -∗
      (view γ q xs -∗ |==> control γ ys) -∗ False) ∧
    (∀ q1 q2 xs ys, (q1 ≤ 1)%Qp → xs ≠ ys →
      ¬ (∀ γ, view γ q1 xs ⊢ |==> view γ q2 ys)).
End Interface.

Definition laws : Prop := ∀ Σ (H : readG Σ), @rules Σ H.
Lemma certify : laws.
Proof.
  intros Σ H. unfold rules.
  split; first apply partition.
  split; first apply agree.
  split; first apply control_agree.
  split; first apply unique.
  split; first apply no_write.
  split; first apply no_promotion.
  split; [apply no_live_upgrade | apply no_retag].
Qed.
End EbiRead.

(* A mutable loan uses the read image's authority and its entire view.
   The second name identifies a separate disposal token, held by the caller
   even when the first name's contents change. *)
Module EbiMut.
Import iris.algebra.agree iris.algebra.lib.frac_auth iris.base_logic.lib.own.
Import iris.proofmode.proofmode iris.prelude.options.

Definition name := (EbiRead.name * EbiRead.name)%type.

Section Interface.
  Context `{!EbiRead.readG Σ}.

  Definition writer (γ : name) (xs : list nat) : iProp Σ :=
    EbiRead.control γ.1 xs ∗ EbiRead.view γ.1 1 xs.
  Definition dispose (γ : name) (id : list nat) : iProp Σ :=
    EbiRead.control γ.2 id.

  Lemma alloc id xs : ⊢ |==> ∃ γ, dispose γ id ∗ writer γ xs.
  Proof.
    iMod (EbiRead.alloc id) as (d) "[Hd _]".
    iMod (EbiRead.alloc xs) as (w) "[Hc Hv]".
    iModIntro. iExists (w,d). rewrite /dispose /writer /=. iFrame.
  Qed.

  Lemma separate γ id xs : dispose γ id -∗ writer γ xs -∗ ⌜γ.1 ≠ γ.2⌝.
  Proof.
    iIntros "Hd [Hc _]".
    destruct (decide (γ.1 = γ.2)) as [Heq | Hne]; last done.
    rewrite Heq. iExFalso. iApply (EbiRead.unique with "Hd Hc").
  Qed.

  Lemma unique γ xs ys : writer γ xs -∗ writer γ ys -∗ False.
  Proof.
    iIntros "[H1 _] [H2 _]". iApply (EbiRead.unique with "H1 H2").
  Qed.

  Lemma no_reader γ q xs ys :
    writer γ xs -∗ EbiRead.view γ.1 q ys -∗ False.
  Proof.
    iIntros "[Hc Hv] Hr". iApply (EbiRead.no_write with "Hr Hc Hv").
  Qed.

  Lemma update γ xs ys : writer γ xs ==∗ writer γ ys.
  Proof.
    rewrite /writer /EbiRead.control /EbiRead.view -!own_op.
    iApply own_update. by apply frac_auth_update_1.
  Qed.

  Lemma dispose_unique γ id other : dispose γ id -∗ dispose γ other -∗ False.
  Proof. apply EbiRead.unique. Qed.

  (* Even a basic update must preserve the original caller's token.
     Manufacturing another disposal token for this loan would duplicate it. *)
  Lemma no_live_dispose γ id xs other :
    dispose γ id -∗ writer γ xs -∗ (writer γ xs ==∗ dispose γ other) -∗ False.
  Proof.
    iIntros "Hd Hw Hpromote". iApply bupd_elim.
    iMod ("Hpromote" with "Hw") as "Hd'".
    iModIntro. iApply (dispose_unique with "Hd Hd'").
  Qed.

  Lemma no_dispose xs id : ¬ (∀ γ, writer γ xs ⊢ |==> dispose γ id).
  Proof.
    intros Hpromote. apply (pure_soundness (PROP:=iPropI Σ)).
    apply uPred.bupd_soundness; first apply _.
    iMod (alloc id xs) as (γ) "[Hd Hw]".
    iMod (Hpromote γ with "Hw") as "Hd'".
    iModIntro. iApply (dispose_unique with "Hd Hd'").
  Qed.

  Definition rules : Prop :=
    (∀ id xs, ⊢ |==> ∃ γ, dispose γ id ∗ writer γ xs) ∧
    (∀ γ id xs, dispose γ id -∗ writer γ xs -∗ ⌜γ.1 ≠ γ.2⌝) ∧
    (∀ γ xs ys, writer γ xs -∗ writer γ ys -∗ False) ∧
    (∀ γ q xs ys, writer γ xs -∗ EbiRead.view γ.1 q ys -∗ False) ∧
    (∀ γ xs ys, writer γ xs ==∗ writer γ ys) ∧
    (∀ γ id other, dispose γ id -∗ dispose γ other -∗ False) ∧
    (∀ γ id xs other, dispose γ id -∗ writer γ xs -∗
      (writer γ xs ==∗ dispose γ other) -∗ False) ∧
    (∀ xs id, ¬ (∀ γ, writer γ xs ⊢ |==> dispose γ id)).
End Interface.

Definition laws : Prop := ∀ Σ (H : EbiRead.readG Σ), @rules Σ H.
Lemma certify : laws.
Proof.
  intros Σ H. unfold rules.
  split; first apply alloc.
  split; first apply separate.
  split; first apply unique.
  split; first apply no_reader.
  split; first apply update.
  split; first apply dispose_unique.
  split; [apply no_live_dispose | apply no_dispose].
Qed.
End EbiMut.
