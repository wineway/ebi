(* The observations below are concrete witnesses, independent of the
   generated postconditions. All negative tests use the real transition
   relation or the public statement, never an added assumption. *)
From Stdlib Require Import Arith.PeanoNat Lia List ZArith.
From iris.program_logic Require Import ownp adequacy.
Require Import Storage.
Import EbiStorage.

Module Counterexamples.
Definition p := Sites 1 10 11 12 13 1.
Definition other := Sites 2 10 11 12 13 2.
Definition wrong := Sites 1 10 11 12 13 2.
Definition room := Env 7 [] 4 4 Normal.
Definition start := M room 4 0 None [].
Definition word := Layout [117;51;50] [4] [0] 4 4.
Definition exchange := Alloc p 4 (Swap word [41] None 42).
Definition h := Handle 7 0 1 1.
Definition payload (n : nat) := Block h 1 (Cell word) 4 [n].
Definition events := [Released 13 (payload 42); Changed 12 (payload 42) (CellWrite [(0,(4,42))]);
                      Loaded 11 (payload 41); Created 10 (payload 41)].
Definition final := M room 4 1 None events.

Lemma must_observe c s a t r u :
  run c s (Exit a t) t → ensures c s r u → Exit a t = Exit r u.
Proof.
  intros H [Had _].
  pose proof (adequate_result _ _ _ _ Had [] _ _ (trace _ _ _ _ H)) as [Ho _]. exact Ho.
Qed.

Theorem swap_completes : run exchange start (Exit (Pair [41] [42]) final) final.
Proof. do 4 (eapply advance; first reflexivity). constructor. Qed.

Theorem cannot_always_refuse why :
  ¬ ensures exchange start (AllocationError why) start.
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ swap_completes H). Qed.

Theorem cannot_read_previous :
  ¬ ensures exchange start (Pair [41] [41]) final.
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ swap_completes H). Qed.

Theorem cannot_keep_debit :
  ¬ ensures exchange start (Pair [41] [42]) (M room 0 1 None events).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ swap_completes H). Qed.

Theorem wrong_field_offset :
  ¬ swap_contract p (Layout [1] [1;4] [0;1] 4 8) 8 (Some 1).
Proof. intros [H _]. discriminate H. Qed.

Theorem wrong_width :
  ¬ swap_contract p (Layout [1] [2] [0] 2 2) 2 None.
Proof. intros [_ [_ [_ [_ [H _]]]]]. discriminate H. Qed.

Theorem shorter_than_layout : ¬ swap_contract p word 3 None.
Proof. intros [_ [H _]]. discriminate H. Qed.

Theorem bad_generation :
  next (Take p [41] None) (M room 0 2 (Some (payload 42)) []) = None.
Proof. reflexivity. Qed.

Theorem wrong_owner :
  next (Store other [41] None 42) (M room 0 1 (Some (payload 41)) []) = None.
Proof. reflexivity. Qed.

Theorem bytes_on_cell :
  next (Write p 0 [42] false) (M room 0 1 (Some (payload 41)) []) = None.
Proof. reflexivity. Qed.

Definition at_bytes addr xs := Block h addr Raw 3 xs.
Definition buffer := M room 1 1 (Some (at_bytes 8 [5;6;7])) [].
Definition after addr xs := M room 1 1 (Some (at_bytes addr xs))
                             [Changed 12 (at_bytes addr xs) (ByteWrite 1 [42])].
Definition write_one := Write p 1 [42] false.

Theorem exact_write :
  run write_one buffer (Exit (Returned h) (after 8 [5;42;7])) (after 8 [5;42;7]).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem cannot_move_storage :
  ¬ ensures write_one buffer (Returned h) (after 9 [5;42;7]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ exact_write H). Qed.

Theorem cannot_change_suffix :
  ¬ ensures write_one buffer (Returned h) (after 8 [5;42;0]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ exact_write H). Qed.

Theorem cannot_skip_write : ¬ ensures write_one buffer (Returned h) buffer.
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ exact_write H). Qed.

Theorem no_wrong_cleanup : ¬ write_contract wrong 1 ∧ ¬ encode_contract wrong 1.
Proof. split; intros [H _]; discriminate H. Qed.

Definition mismatch := Alloc p 1 (Encode [41;42]).
Definition raw := Block h 1 Raw 1 [0].
Definition failed := M room 4 1 None [Released 1 raw; Created 10 raw].
Theorem mismatch_drops : run mismatch start (Exit Bounds failed) failed.
Proof. do 3 (eapply advance; first reflexivity). constructor. Qed.

Theorem cannot_leak :
  ¬ ensures mismatch start Bounds (M room 3 1 (Some raw) [Created 10 raw]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ mismatch_drops H). Qed.

Theorem cannot_drop_twice :
  next (Drop p Bounds) failed = None.
Proof. reflexivity. Qed.

Theorem limit_first :
  admission (M (Env 7 [] 0 3 Normal) 0 0 None []) 4 = Some TooLarge.
Proof. reflexivity. Qed.

Theorem no_alias :
  fresh (Env 7 [payload 42; at_bytes 5 [1;2;3]] 8 4 Normal) 0 = 6.
Proof. reflexivity. Qed.
(* The frame owns a separate byte. The incoming cell has the same slot
   and generation on return. Its backing may not be inferred from either. *)
Definition caller := Block (Handle 7 0 8 9) 2 Raw 1 [9].
Definition outer f := Env 7 [caller] 5 4 f.
Definition ident := Handle 7 1 3 1.
Definition entry addr n := Block ident addr (Cell word) 4 [n].
Definition held f addr := M (outer f) 0 3 (Some (entry addr 41)) [].
Definition committed addr n := M (outer Normal) 0 3 (Some (entry addr n))
                                [Changed 12 (entry addr n) (CellWrite [(0,(4,n))])].
Definition store := Replace p word [42].
Definition refunded := M (outer StoreFailed) 4 3 None [Released 1 (entry 6 41)].

Theorem replace_with_frame :
  run store (held Normal 6) (Exit (Returned ident) (committed 6 42)) (committed 6 42).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem cannot_switch_backing :
  ¬ ensures store (held Normal 6) (Returned ident) (committed 7 42).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ replace_with_frame H). Qed.

Theorem cannot_retain_old_value :
  ¬ ensures store (held Normal 6) (Returned ident) (committed 6 41).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ replace_with_frame H). Qed.

Theorem overlap_breaks_separation : ¬ apart (held Normal 2).
Proof. intros H. apply (H caller). by left. reflexivity. Qed.

(* Overlapping inputs still have well-defined logical traces. Neither
   theorem may turn this into an unconditional disjointness claim. *)
Theorem overlapping_cell :
  owner_exit store (held Normal 2) (Returned ident) (committed 2 42) ∧
  ¬ apart (committed 2 42).
Proof.
  split; last exact overlap_breaks_separation.
  apply owner_complete; first done. eapply advance; first reflexivity. constructor.
Qed.

Definition shared xs := Block ident 2 Raw 3 xs.
Definition shared_after := M (outer Normal) 1 3 (Some (shared [5;42;7]))
                             [Changed 12 (shared [5;42;7]) (ByteWrite 1 [42])].
Theorem overlapping_buffer :
  owner_exit write_one (M (outer Normal) 1 3 (Some (shared [5;6;7])) [])
    (Returned ident) shared_after ∧ ¬ apart shared_after.
Proof.
  split; last exact overlap_breaks_separation.
  exact (proj1 (proj2 (proj2 (certify_write p 1 eq_refl))
           (outer Normal) 3 2 [5;6;7] [42] (Nat.le_succ_diag_r 3))).
Qed.

Theorem failed_store_releases_old :
  run store (held StoreFailed 6) (Exit Trap refunded) refunded.
Proof. do 2 (eapply advance; first reflexivity). constructor. Qed.

Theorem cannot_leak_on_failure :
  ¬ ensures store (held StoreFailed 6) Trap (held StoreFailed 6).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ failed_store_releases_old H). Qed.

Theorem cannot_charge_after_failure :
  ¬ ensures store (held StoreFailed 6) Trap (M (outer StoreFailed) 0 3 None (log refunded)).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ failed_store_releases_old H). Qed.

Theorem cannot_commit_on_failure :
  ¬ ensures store (held StoreFailed 6) Trap
      (M (outer StoreFailed) 4 3 None [Released 1 (entry 6 42)]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ failed_store_releases_old H). Qed.

Theorem no_second_cleanup : next (Drop p Trap) refunded = None.
Proof. reflexivity. Qed.

Theorem no_stale_replace :
  next store (M (outer Normal) 0 4 (Some (entry 6 41)) []) = None.
Proof. reflexivity. Qed.

Theorem no_foreign_replace :
  next (Replace other word [42]) (held Normal 6) = None.
Proof. reflexivity. Qed.

Theorem no_wrong_nominal :
  next (Replace p (Layout [1] [4] [0] 4 4) [42]) (held Normal 6) = None.
Proof. reflexivity. Qed.

Theorem no_short_payload : next (Replace p word []) (held Normal 6) = None.
Proof. reflexivity. Qed.

Theorem no_truncation :
  let t := Layout [1] [1;4] [0;4] 4 8 in
  let b := Block h 6 (Cell t) 8 [0;42] in
  next (Replace p t [256;1]) (M (Env 7 [] 8 8 Normal) 0 1 (Some b) []) = None.
Proof. reflexivity. Qed.

Theorem wrong_replace_layout : ¬ replace_contract p (Layout [1] [1;4] [0;1] 4 8) 8.
Proof. intros [H _]. discriminate H. Qed.

Theorem wrong_replace_cleanup : ¬ replace_contract wrong word 4.
Proof. intros [_ [_ [H _]]]. discriminate H. Qed.

(* Instantiate the universal obligation at the reachable terminal state.
   Even a correct result with an incorrect accounting must be rejected. *)
Lemma required_effect plan d n c s a t :
  update_exit plan d n c s a t → update_effect plan d n s a t.
Proof.
  intros [[[_ [_ path]] _] all_paths]. exact (all_paths [] t (Exit a t) path).
Qed.

(* Here the Read transition really retains the old fields for Store. *)
Theorem captured_word :
  run exchange start (Exit (Pair [41] [42]) final) final ∧
  measure (log final) = Charges 1 1 1 4 4.
Proof. split; first exact swap_completes. reflexivity. Qed.

Definition raw_entry f := M (Env 7 [] 4 4 f) 1 1 (Some (at_bytes 8 [5;6;7])) [].
Definition raw_drop f := M (Env 7 [] 4 4 f) 4 1 None [Released 1 (at_bytes 8 [5;6;7])].

Theorem mismatch_before_fault f :
  update_exit p (ByteWrite 3 [42]) 1 (Write p 3 [42] false)
    (raw_entry f) Badmatch (raw_drop f).
Proof.
  exact (proj2 (proj2 (certify_write p 3 eq_refl))
           (Env 7 [] 4 4 f) 1 8 [5;6;7] [42] (Nat.le_succ_diag_r 3)).
Qed.

Theorem write_fault_drops :
  update_exit p (ByteWrite 1 [42]) 1 write_one (raw_entry StoreFailed) Trap (raw_drop StoreFailed).
Proof.
  exact (proj2 (proj2 (certify_write p 1 eq_refl))
           (Env 7 [] 4 4 StoreFailed) 1 8 [5;6;7] [42] (Nat.le_succ_diag_r 3)).
Qed.

Theorem empty_end_commits :
  let d := ByteWrite 3 [] in
  let b := at_bytes 8 [5;6;7] in
  update_exit p d 0 (Write p 3 [] false) buffer (Returned h)
    (M room 1 1 (Some b) [Changed 12 b d]) ∧
  ¬ update_effect p d 0 buffer (Returned h) buffer.
Proof.
  split; last (cbn; intuition discriminate).
  exact (proj2 (proj2 (certify_write p 3 eq_refl)) room 1 8 [5;6;7] [] (Nat.le_succ_diag_r 3)).
Qed.

Theorem wrong_span_charge :
  ¬ update_exit p (ByteWrite 1 [42]) 3 write_one buffer (Returned h) (after 8 [5;42;7]).
Proof. intros H. apply required_effect in H. cbn in H. intuition discriminate. Qed.

Theorem wrong_span_offset :
  ¬ update_exit p (ByteWrite 0 [42]) 1 write_one buffer (Returned h) (after 8 [5;42;7]).
Proof. intros H. apply required_effect in H. cbn in H. intuition discriminate. Qed.

Theorem no_write_then_drop :
  let d := ByteWrite 1 [42] in
  let history := [Released 1 (at_bytes 8 [5;6;7]); Changed 12 (at_bytes 8 [5;42;7]) d] in
  measure history = Charges 1 1 0 0 1 ∧
  ¬ update_effect p d 1 buffer Badmatch (M room 4 1 None history).
Proof. cbn. split; first done. intuition discriminate. Qed.

Theorem no_extra_cleanup :
  let history := [Released 1 (entry 6 41); Released 1 (entry 6 41)] in
  measure history = Charges 0 2 0 0 0 ∧
  ¬ update_effect p (CellWrite [(0,(4,42))]) 4 (held StoreFailed 6) Trap
      (M (outer StoreFailed) 4 3 None history).
Proof. cbn. split; first done. intuition discriminate. Qed.

(* Both fields are supplied, even when the values remain unchanged. The
   record occupies eight bytes and the two field writes account for five. *)
Definition padded := Layout [17] [1;4] [0;4] 4 8.
Definition wide := Env 7 [] 8 8 Normal.
Definition sample := Block h 9 (Cell padded) 8 [7;42].
Definition parts := CellWrite [(0,(1,7));(4,(4,42))].
Definition placed := Changed 12 sample parts.
Definition sample_state history := M wide 0 1 (Some sample) history.
Definition same_record n :=
  update_exit p parts n (Replace p padded [7;42]) (sample_state []) (Returned h)
    (sample_state [placed]).

Theorem all_fields_only : same_record 5.
Proof.
  destruct (certify_replace p padded 8 eq_refl eq_refl eq_refl eq_refl)
    as [_ [_ [_ [_ [_ H]]]]].
  assert (Forall2 representable (widths padded) [7;42]) as ok by (apply fits_exact; reflexivity).
  exact (H wide 1 9 [7;42] [7;42] (Nat.le_refl 8) ok ok).
Qed.

Theorem cannot_bill_padding : ¬ same_record 8.
Proof. intros H. apply required_effect in H. cbn in H. intuition discriminate. Qed.

Theorem cannot_omit_equal_fields : ¬ same_record 0.
Proof. intros H. apply required_effect in H. cbn in H. intuition discriminate. Qed.

Theorem no_extra_snapshot :
  let history := [placed; Loaded 11 sample] in
  measure history = Charges 1 0 1 5 5 ∧
  ¬ update_effect p parts 5 (sample_state []) (Returned h) (sample_state history).
Proof. cbn. split; first done. intuition discriminate. Qed.

Theorem no_repeated_commit :
  measure [placed;placed] = Charges 2 0 0 0 10 ∧
  ¬ update_effect p parts 5 (sample_state []) (Returned h) (sample_state [placed;placed]).
Proof. cbn. split; first done. intuition discriminate. Qed.

Theorem cannot_change_capacity :
  let b := Block h 9 (Cell padded) 5 [7;42] in
  ¬ update_effect p parts 5 (sample_state []) (Returned h)
      (M wide 0 1 (Some b) [Changed 12 b parts]).
Proof. cbn. intuition discriminate. Qed.

Theorem cannot_renew_generation :
  let new := Handle 7 0 2 1 in
  let b := Block new 9 (Cell padded) 8 [7;42] in
  ¬ update_effect p parts 5 (sample_state []) (Returned new)
      (M wide 0 2 (Some b) [Changed 12 b parts]).
Proof. cbn. intuition discriminate. Qed.

(* Zero is initialized. No write may set visibility outside its own span. *)
Definition partial := [None; Some 42; None; None].
Definition patch (off : nat) (data : list nat) :=
  firstn off (map code_byte partial) ++ map S data ++
    skipn (off + length data) (map code_byte partial).

Theorem write_zero_keeps_gaps :
  map code_ready (patch 2 [0]) = [false; true; true; false] ∧
  patch 2 [0] = map code_byte [None; Some 42; Some 0; None].
Proof.
  pose proof (proj2 (proj1 (proj2 (certify_write p 2 eq_refl)))
    partial [0] ltac:(cbn; lia)) as H. split; [exact (proj2 H)|exact (proj1 H)].
Qed.
Theorem cannot_fill_neighbors :
  map code_ready (patch 2 [0]) ≠ [true; true; true; false] ∧
  map code_ready (patch 2 [0]) ≠ [false; true; true; true].
Proof. rewrite (proj1 write_zero_keeps_gaps). split; discriminate. Qed.
Theorem empty_write_keeps_gaps :
  map code_ready (patch 4 []) = [false; true; false; false].
Proof.
  exact (proj2 (proj2 (proj1 (proj2 (certify_write p 4 eq_refl)))
    partial [] ltac:(cbn; lia))).
Qed.
End Counterexamples.

Print Assumptions EbiStorage.certify_write.
Print Assumptions EbiStorage.certify_swap.
Print Assumptions EbiStorage.certify_encode.
Print Assumptions Counterexamples.swap_completes.
Print Assumptions Counterexamples.cannot_always_refuse.
Print Assumptions Counterexamples.cannot_read_previous.
Print Assumptions Counterexamples.cannot_keep_debit.
Print Assumptions Counterexamples.wrong_field_offset.
Print Assumptions Counterexamples.wrong_width.
Print Assumptions Counterexamples.shorter_than_layout.
Print Assumptions Counterexamples.bad_generation.
Print Assumptions Counterexamples.wrong_owner.
Print Assumptions Counterexamples.bytes_on_cell.
Print Assumptions Counterexamples.exact_write.
Print Assumptions Counterexamples.cannot_move_storage.
Print Assumptions Counterexamples.cannot_change_suffix.
Print Assumptions Counterexamples.cannot_skip_write.
Print Assumptions Counterexamples.no_wrong_cleanup.
Print Assumptions Counterexamples.mismatch_drops.
Print Assumptions Counterexamples.cannot_leak.
Print Assumptions Counterexamples.cannot_drop_twice.
Print Assumptions Counterexamples.limit_first.
Print Assumptions Counterexamples.no_alias.
Print Assumptions EbiStorage.certify_replace.
Print Assumptions Counterexamples.replace_with_frame.
Print Assumptions Counterexamples.cannot_switch_backing.
Print Assumptions Counterexamples.cannot_retain_old_value.
Print Assumptions Counterexamples.overlap_breaks_separation.
Print Assumptions Counterexamples.overlapping_cell.
Print Assumptions Counterexamples.overlapping_buffer.
Print Assumptions Counterexamples.failed_store_releases_old.
Print Assumptions Counterexamples.cannot_leak_on_failure.
Print Assumptions Counterexamples.cannot_charge_after_failure.
Print Assumptions Counterexamples.cannot_commit_on_failure.
Print Assumptions Counterexamples.no_second_cleanup.
Print Assumptions Counterexamples.no_stale_replace.
Print Assumptions Counterexamples.no_foreign_replace.
Print Assumptions Counterexamples.no_wrong_nominal.
Print Assumptions Counterexamples.no_short_payload.
Print Assumptions Counterexamples.no_truncation.
Print Assumptions Counterexamples.wrong_replace_layout.
Print Assumptions Counterexamples.wrong_replace_cleanup.
Print Assumptions Counterexamples.captured_word.
Print Assumptions Counterexamples.mismatch_before_fault.
Print Assumptions Counterexamples.write_fault_drops.
Print Assumptions Counterexamples.empty_end_commits.
Print Assumptions Counterexamples.wrong_span_charge.
Print Assumptions Counterexamples.wrong_span_offset.
Print Assumptions Counterexamples.no_write_then_drop.
Print Assumptions Counterexamples.no_extra_cleanup.
Print Assumptions Counterexamples.all_fields_only.
Print Assumptions Counterexamples.cannot_bill_padding.
Print Assumptions Counterexamples.cannot_omit_equal_fields.
Print Assumptions Counterexamples.no_extra_snapshot.
Print Assumptions Counterexamples.no_repeated_commit.
Print Assumptions Counterexamples.cannot_change_capacity.
Print Assumptions Counterexamples.cannot_renew_generation.
Print Assumptions Counterexamples.write_zero_keeps_gaps.
Print Assumptions Counterexamples.cannot_fill_neighbors.
Print Assumptions Counterexamples.empty_write_keeps_gaps.
