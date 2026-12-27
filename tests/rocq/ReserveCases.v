(* Independent counterexamples to the reserve-v1 contract. Each capacity
   witness uses a state in which allocation succeeds. *)
From Stdlib Require Import Arith.PeanoNat Lia.
From iris.program_logic Require Import ownp adequacy.
Require Import Reserve.
Import EbiReserve.

Definition room (k : nat) := Env [] k k None.
Lemma enough k : fits (room k) k.
Proof. unfold fits, room, available. cbn. repeat split; lia. Qed.

Theorem wrong_capacity n owner site :
  ¬ valid n n (S n) owner site true owner.
Proof.
  intros H. destruct (H (room (S n)) 0) as [Had _].
  assert (fits (room (S n)) n) as Hfits.
  { unfold fits, room, available. cbn. repeat split; lia. }
  pose proof (successful_run _ 0 n (S n) owner site Hfits) as Hr.
  pose proof (adequate_result _ _ _ _ Had [] _ _ (trace _ _ _ _ Hr))
    as [[_ [_ [Hsize _]]] _].
  cbn in Hsize. lia.
Qed.

Theorem missing_drop n owner site dropped :
  ¬ valid n (S n) (S n) owner site false dropped.
Proof.
  intros H. destruct (H (room (S n)) 0) as [Had _].
  set (s := initial (room (S n)) 0).
  set (a := issue s owner site (S n)).
  set (leaked := debit s a).
  assert (run (Alloc (S n) (S n) owner site false dropped) s
              (Exit (Ok (S n) a) leaked) leaked) as Hr.
  { eapply (advance _ _ (Finish (S n) a) leaked).
    { unfold s. cbn [next initial active].
      rewrite (proj2 (admission_ok _ _ _) (enough (S n))). done. }
    eapply advance; [done|constructor]. }
  pose proof (adequate_result _ _ _ _ Had [] _ _ (trace _ _ _ _ Hr))
    as [[_ [_ [_ [_ Hexit]]]] _].
  discriminate Hexit.
Qed.

Theorem wrong_owner n owner site dropped :
  dropped ≠ owner → ¬ valid n (S n) (S n) owner site true dropped.
Proof.
  intros Hne H. destruct (H (room (S n)) 0) as [Had _].
  set (s := initial (room (S n)) 0).
  set (a := issue s owner site (S n)).
  set (held := debit s a).
  set (bad := Drop (S n) (target a dropped)).
  assert (rtc erased_step ([Alloc (S n) (S n) owner site true dropped],s)
                          ([bad],held)) as Hpath.
  { eapply rtc_l; last apply rtc_refl. exists [].
    eapply (step_atomic _ _ bad held [] [] []); [done|done|].
    split; last done. unfold s. cbn [next initial active].
    rewrite (proj2 (admission_ok _ _ _) (enough (S n))). done. }
  assert (bad ∈ [bad]) as Hin by constructor.
  destruct (adequate_not_stuck _ _ _ _ Had [bad] held bad eq_refl Hpath
             Hin) as [[v Hv] | (k & c & t & fs & Hnext & _)].
  - discriminate Hv.
  - unfold bad, held, a in Hnext.
    cbn [next active debit matches resource target key issue] in Hnext.
    unfold matches in Hnext. cbn in Hnext.
    rewrite (proj2 (Nat.eqb_neq _ _) Hne) in Hnext.
    repeat rewrite Nat.eqb_refl in Hnext. discriminate.
Qed.

(* Even an equally sized object at the same site cannot be released using
   its owner's older handle, another slot or a second drop. *)
Theorem stale_generation k g old owner site :
  old ≤ g →
  let s := initial (room k) g in
  let a := issue s owner site k in
  next (Drop k (Handle 0 old owner site)) (debit s a) = None.
Proof.
  intros Hage s a. unfold a, s. cbn [next debit active].
  unfold matches. cbn. rewrite (proj2 (Nat.eqb_neq old (S g)) ltac:(lia)). done.
Qed.

Theorem wrong_slot :
  let other := Buffer 1 1 8 [42;42;42;42;42;42;42;42] in
  let s := initial (Env [other] 16 8 None) 0 in
  let a := issue s 1 8 8 in
  next (Drop 8 (Handle 0 1 1 8)) (debit s a) = None.
Proof. done. Qed.

Theorem wrong_site :
  let s := initial (room 8) 0 in
  let a := issue s 1 8 8 in
  next (Drop 8 (Handle 0 1 1 7)) (debit s a) = None.
Proof. done. Qed.

Theorem double_drop k g owner site :
  let s := initial (room k) g in
  let a := issue s owner site k in
  next (Drop k (key a)) (refund (debit s a) a) = None.
Proof. done. Qed.

(* Other contents and the quota are both visible in the final state. *)
Definition occupied_slot := Env [Buffer 1 1 8 [42]] 9 8 None.
Theorem disjoint_frame :
  let s := initial occupied_slot 0 in
  let a := Receipt (Handle 1 1 1 8) 8 in
  let t := M occupied_slot 8 1 None [a] in
  rtc erased_step ([Alloc 8 8 1 8 true 1],s) ([Done (Exit (Ok 8 a) t)],t).
Proof.
  intros s a t. eapply trace.
  apply (successful_run occupied_slot 0 8 8 1 8).
  split; first done. done.
Qed.

Theorem zero_bytes owner site g :
  let s := initial (room 0) g in
  let a := issue s owner site 0 in
  let t := M (room 0) 0 (S g) None [a] in
  rtc erased_step ([Alloc 0 0 owner site true owner],s)
                  ([Done (Exit (Ok 0 a) t)],t).
Proof. intros s a t. eapply trace. apply successful_run, enough. Qed.

Theorem insufficient :
  let s := initial (Env [Buffer 1 1 8 [42]] 8 8 None) 0 in
  next (Alloc 8 8 1 8 true 1) s = Some (Done (Exit (Error OutOfQuota) s),s).
Proof. done. Qed.

Theorem oversize :
  let s := initial (Env [] 8 7 None) 0 in
  next (Alloc 8 8 1 8 true 1) s = Some (Done (Exit (Error TooLarge) s),s).
Proof. done. Qed.

Theorem backing_failure why :
  let s := initial (Env [] 8 8 (Some why)) 0 in
  next (Alloc 8 8 1 8 true 1) s = Some (Done (Exit (Error (Backing why)) s),s).
Proof. done. Qed.

Print Assumptions EbiReserve.certify.
Print Assumptions wrong_capacity.
Print Assumptions missing_drop.
Print Assumptions wrong_owner.
Print Assumptions stale_generation.
Print Assumptions wrong_slot.
Print Assumptions wrong_site.
Print Assumptions double_drop.
Print Assumptions disjoint_frame.
Print Assumptions zero_bytes.
Print Assumptions insufficient.
Print Assumptions oversize.
Print Assumptions backing_failure.
