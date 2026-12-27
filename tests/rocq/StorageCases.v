(* The observations below are concrete witnesses, independent of the
   generated postconditions. All negative tests use the real transition
   relation or the public statement, never an added assumption. *)
From Stdlib Require Import Arith.PeanoNat Lia List ZArith.
From iris.proofmode Require Import proofmode.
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

(* Exercise the dynamic entry point with a disjoint caller object. The
   logical code for the written zero differs from the two untouched gaps. *)
Theorem write_at_with_frame :
  let b := Block ident 8 Raw 4 (map code_byte partial) in
  let b' := Block ident 8 Raw 4 (map code_byte [None; Some 42; Some 0; None]) in
  let d := ByteWrite 2 (map S [0]) in
  let t := M (outer Normal) 0 3 (Some b') [Changed 12 b' d] in
  update_exit p d 1 (Write p 2 (map S [0]) false)
    (M (outer Normal) 0 3 (Some b) []) (Returned ident) t ∧ apart t.
Proof.
  pose proof (certify_write_at p eq_refl 2%Z ltac:(lia)) as [_ [_ [_ [_ H]]]].
  split.
  - exact (H (outer Normal) 3 8 (map code_byte partial) (map S [0]) (Nat.le_refl 4)).
  - intros other [<-|[]]. discriminate.
Qed.

Theorem empty_past_end_drops :
  fits_at 3 0 3 = true ∧ fits_at 4 0 3 = false ∧
  update_exit p (ByteWrite 4 []) 0 (Write p 4 [] false)
    (raw_entry StoreFailed) Badmatch (raw_drop StoreFailed).
Proof.
  pose proof (certify_write_at p eq_refl 4%Z ltac:(lia)) as [_ [_ [_ [_ H]]]].
  split; first done. split; first done.
  exact (H (Env 7 [] 4 4 StoreFailed) 1 8 [5;6;7] [] (Nat.le_succ_diag_r 3)).
Qed.

Theorem last_offset_cannot_wrap :
  let last := (2 ^ 64 - 1)%Z in
  fits_at last 0 last = true ∧ fits_at last 1 last = false ∧
  Nat.leb (Z.to_nat last + 1) (Z.to_nat last) = false.
Proof.
  set (last := (2 ^ 64 - 1)%Z).
  pose proof (certify_write_at p eq_refl last ltac:(unfold last; lia)) as [Hoff [Hfits _]].
  split; first done. split; first done.
  rewrite <- (Hfits 1 (Z.to_nat last)). by rewrite Hoff.
Qed.

Theorem wrong_write_at_cleanup : ¬ write_at_contract wrong.
Proof.
  intros H. apply (proj1 no_wrong_cleanup).
  exact (proj2 (proj2 (H 1%Z ltac:(lia)))).
Qed.

(* The fourth slot is a gap. The first stores zero. The frame already
   contains backing 2, so a snapshot cannot reuse either 1 or 2. *)
Definition request := ReadSites (Sites 1 1 4 0 0 0) 1
                              (Operand 1 1 5 1) (Operand 2 2 6 2) (Operand 3 3 7 3).
Definition observed := Block ident 1 Raw 4 [1;5;256;0].
Definition borrowed f := M (outer f) 0 3 (Some observed) [].
Definition fetch off len := Snapshot request off len.

Theorem snapshot_with_frame :
  read_exit (fetch 0 3) (borrowed Normal) (Copied 3 [0;4;255]) observed.
Proof.
  pose proof (proj2 (proj2 (certify_read_at request eq_refl))
                 0%Z 3%Z ltac:(lia) ltac:(lia)) as [_ [_ [_ H]]].
  specialize (H (outer Normal) 3 1 [Some 0;Some 4;Some 255;None] (Nat.le_refl 4)).
  exact (proj2 (proj2 (proj2 (proj2 H)))).
Qed.

Theorem exact_snapshot :
  run (fetch 1 2) (borrowed Normal) (Exit (Copied 3 [4;255]) (borrowed Normal)) (borrowed Normal).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem empty_snapshot_at_end :
  run (fetch 4 0) (borrowed Normal) (Exit (Copied 3 []) (borrowed Normal)) (borrowed Normal).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem bounds_before_gap :
  run (fetch 3 2) (borrowed ReadFailed) (Exit Bounds (borrowed ReadFailed)) (borrowed ReadFailed).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem gap_before_failure :
  run (fetch 3 1) (borrowed ReadFailed) (Exit Uninitialized (borrowed ReadFailed))
      (borrowed ReadFailed).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem snapshot_failure_keeps_owner :
  run (fetch 0 1) (borrowed ReadFailed) (Exit SnapshotFailed (borrowed ReadFailed))
      (borrowed ReadFailed).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem snapshot_cannot_alias :
  ¬ ensures (fetch 1 2) (borrowed Normal) (Copied 1 [4;255]) (borrowed Normal).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ exact_snapshot H). Qed.

Theorem snapshot_cannot_change_data :
  ¬ ensures (fetch 1 2) (borrowed Normal) (Copied 3 [0;4]) (borrowed Normal).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ exact_snapshot H). Qed.

Theorem gap_is_not_zero :
  ¬ ensures (fetch 3 1) (borrowed ReadFailed) (Copied 3 [0]) (borrowed ReadFailed).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ gap_before_failure H). Qed.

Theorem failed_read_cannot_release :
  ¬ ensures (fetch 0 1) (borrowed ReadFailed) SnapshotFailed
            (M (outer ReadFailed) 4 3 None [Released 1 observed]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ snapshot_failure_keeps_owner H). Qed.

Theorem no_stale_read :
  next (fetch 0 1) (M (outer Normal) 0 4 (Some observed) []) = None.
Proof. reflexivity. Qed.

Theorem cannot_read_after_release :
  next (fetch 0 1) (M (outer Normal) 4 3 None [Released 1 observed]) = None.
Proof. reflexivity. Qed.

Theorem no_implicit_drop :
  ¬ read_at_contract (ReadSites (Sites 1 1 4 0 0 1) 1
                    (buffer_arg request) (offset_arg request) (size_arg request)).
Proof. intros [H _]. discriminate H. Qed.

Theorem no_rebound_operand :
  ¬ read_at_contract (ReadSites (source request) 1 (buffer_arg request)
                    (Operand 2 2 6 3) (size_arg request)).
Proof. intros [H _]. discriminate H. Qed.

Theorem snapshot_cannot_wrap :
  let last := (2 ^ 64 - 1)%Z in
  fits_at last last last = false ∧
  Nat.leb (Z.to_nat last + Z.to_nat last) (Z.to_nat last) = false.
Proof.
  set (last := (2 ^ 64 - 1)%Z).
  pose proof (proj2 (proj2 (certify_read_at request eq_refl))
     last last ltac:(unfold last; lia) ltac:(unfold last; lia)) as [Hpos [_ [Hfits _]]].
  split; first done. rewrite <- Hfits. by rewrite Hpos.
Qed.

Section OverlappingViews.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.

  (* These two rights cover overlapping ranges of the very same block.
     Each WP requires the sequential machine state when it actually runs.
     Neither receives the caller's token. *)
  Theorem overlapping_reads γ :
    EbiRead.view γ 1 (image observed) ⊢
      (ownP (borrowed Normal) -∗
        WP fetch 0 2 {{ v, ⌜v = Exit (Copied 3 [0;4]) (borrowed Normal)⌝ ∗
                          ownP (borrowed Normal) ∗ EbiRead.view γ (1 / 2) (image observed) }}) ∗
      (ownP (borrowed Normal) -∗
        WP fetch 1 2 {{ v, ⌜v = Exit (Copied 3 [4;255]) (borrowed Normal)⌝ ∗
                          ownP (borrowed Normal) ∗ EbiRead.view γ (1 / 2) (image observed) }}).
  Proof.
    iIntros "Hfull". iDestruct (EbiRead.divide with "Hfull") as "[Ha Hb]".
    iSplitL "Ha"; iIntros "Hs".
    - iApply (borrower_step (fetch 0 2) (borrowed Normal) (Copied 3 [0;4])
                 observed eq_refl γ (1 / 2)%Qp). iFrame.
    - iApply (borrower_step (fetch 1 2) (borrowed Normal) (Copied 3 [4;255])
                 observed eq_refl γ (1 / 2)%Qp). iFrame.
  Qed.

  Theorem read_cannot_retag_generation :
    let different := Block (Handle 7 1 4 1) 1 Raw 4 [1;5;256;0] in
    ¬ (∀ γ, EbiRead.view γ 1 (image observed) ⊢ |==> EbiRead.view γ 1 (image different)).
  Proof. apply EbiRead.no_retag; [reflexivity|discriminate]. Qed.

  Theorem read_cannot_overwrite γ q :
    EbiRead.view γ q (image observed) -∗ EbiRead.control γ (image observed) -∗
    EbiRead.view γ 1 (image observed) -∗ False.
  Proof. apply EbiRead.no_write. Qed.

  Theorem read_cannot_acquire_control :
    ¬ (∀ γ, EbiRead.view γ 1 (image observed) ⊢ |==> EbiRead.control γ (image observed)).
  Proof. apply EbiRead.no_promotion. reflexivity. Qed.
End OverlappingViews.

Definition edit_sites := MutSites (Sites 1 1 0 4 0 0) 1
  (Operand 1 1 5 1) (Operand 2 2 6 2) (Operand 3 3 7 3).
Definition put off data := Mutate edit_sites off data.
Definition filled := Block ident 1 Raw 4 [1;5;256;1].
Definition modified := M (outer Normal) 0 3 (Some filled) [Changed 4 filled (ByteWrite 3 [0])].

Theorem fills_only_gap :
  mut_exit (put 3 [0]) (borrowed Normal) Stored modified observed filled 1 1 ∧ apart modified.
Proof.
  pose proof (proj2 (proj2 (certify_write_mut edit_sites eq_refl))
                3%Z ltac:(lia)) as [_ [_ [_ H]]].
  split.
  - exact (H (outer Normal) 3 1 [Some 0;Some 4;Some 255;None] [0] (Nat.le_refl 4)).
  - intros other [<-|[]]. discriminate.
Qed.

Theorem put_and_read_zero :
  next (put 3 [0]) (borrowed Normal) = finish Stored modified ∧
  next (fetch 0 4) modified = finish (Copied 3 [0;4;255;0]) modified.
Proof. split; reflexivity. Qed.

Theorem partial_write_keeps_gap :
  let b := Block ident 1 Raw 4 [1;5;1;0] in
  let t := M (outer Normal) 0 3 (Some b) [Changed 4 b (ByteWrite 2 [0])] in
  next (put 2 [0]) (borrowed Normal) = finish Stored t ∧
  next (fetch 2 2) t = finish Uninitialized t.
Proof. split; reflexivity. Qed.

Theorem empty_loan_commit :
  let t := M (outer Normal) 0 3 (Some observed) [Changed 4 observed (ByteWrite 4 [])] in
  next (put 4 []) (borrowed Normal) = finish Stored t ∧ measure (log t) = Charges 1 0 0 0 0.
Proof. split; reflexivity. Qed.

Theorem bounds_before_store :
  mut_exit (put 4 [0]) (borrowed StoreFailed) Bounds (borrowed StoreFailed) observed observed 0 0.
Proof.
  pose proof (proj2 (proj2 (certify_write_mut edit_sites eq_refl))
                4%Z ltac:(lia)) as [_ [_ [_ H]]].
  exact (H (outer StoreFailed) 3 1 [Some 0;Some 4;Some 255;None] [0] (Nat.le_refl 4)).
Qed.

Theorem mut_fault_is_atomic :
  run (put 3 [0]) (borrowed StoreFailed) (Exit Trap (borrowed StoreFailed)) (borrowed StoreFailed).
Proof. eapply advance; first reflexivity. constructor. Qed.

Theorem mut_fault_cannot_release :
  ¬ ensures (put 3 [0]) (borrowed StoreFailed) Trap
            (M (outer StoreFailed) 4 3 None [Released 1 observed]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ mut_fault_is_atomic H). Qed.

Theorem no_stale_writer :
  next (put 0 [1]) (M (outer Normal) 0 4 (Some observed) []) = None ∧
  next (put 0 [1]) (M (outer Normal) 4 3 None [Released 1 observed]) = None.
Proof. split; reflexivity. Qed.

Theorem no_write_to_cell :
  next (put 0 [1]) (M room 0 1 (Some (payload 42)) []) = None.
Proof. reflexivity. Qed.

Theorem mut_must_borrow :
  ¬ write_mut_contract (MutSites (mut_source edit_sites) 0 (mut_buffer edit_sites)
                       (mut_offset edit_sites) (mut_data edit_sites)).
Proof. intros [H _]. discriminate H. Qed.

Theorem mut_cannot_request_cleanup :
  ¬ write_mut_contract (MutSites (Sites 1 1 0 4 0 1) 1 (mut_buffer edit_sites)
                       (mut_offset edit_sites) (mut_data edit_sites)).
Proof. intros [H _]. discriminate H. Qed.

Theorem mut_cannot_use_read :
  ¬ write_mut_contract (MutSites (source request) 1 (mut_buffer edit_sites)
                       (mut_offset edit_sites) (mut_data edit_sites)).
Proof. intros [H _]. discriminate H. Qed.

Theorem mut_wrong_argument :
  ¬ write_mut_contract (MutSites (mut_source edit_sites) 1 (mut_buffer edit_sites)
                       (mut_offset edit_sites) (Operand 3 3 7 2)).
Proof. intros [H _]. discriminate H. Qed.

Theorem mut_cannot_wrap :
  let last := (2 ^ 64 - 1)%Z in
  Nat.leb (Z.to_nat last + 1) (Z.to_nat last) = false.
Proof.
  intros last.
  pose proof (proj2 (proj2 (certify_write_mut edit_sites eq_refl))
              last ltac:(unfold last; lia)) as [Hpos [Hfits _]].
  rewrite <- (Hfits 1 (Z.to_nat last)). by rewrite Hpos.
Qed.

Definition range_sites := SliceSites (Sites 1 1 7 14 0 0) 1 6 21
  (Operand 1 1 8 1) (Operand 2 2 9 2) (Operand 3 3 10 3)
  (Operand 4 4 16 4) (Operand 5 5 17 5) (Operand 13 6 15 6).
Definition patch_byte := SlicePut range_sites.
Definition changed_window := Block ident 1 Raw 4 [1;5;1;0].
Definition patched := M (outer Normal) 0 3 (Some changed_window)
                      [Changed 14 changed_window (ByteWrite 2 [0])].

Theorem slice_put_correct_byte :
  mut_exit (patch_byte 1 2 1 0) (borrowed Normal) Stored patched observed changed_window 1 1 ∧
  apart patched.
Proof.
  pose proof (proj2 (proj2 (certify_slice_put range_sites eq_refl))
              1%Z 2%Z 1%Z ltac:(lia) ltac:(lia) ltac:(lia))
    as [_ [_ [_ [_ [_ [_ H]]]]]].
  specialize (H (outer Normal) 3 1 [Some 0;Some 4;Some 255;None] 0 (Nat.le_refl 4)).
  split; first exact (proj2 (proj2 (proj2 (proj2 H)))).
  intros other [<-|[]]. discriminate.
Qed.

Theorem slice_put_keeps_outside_gap :
  next (patch_byte 1 2 1 0) (borrowed Normal) = finish Stored patched ∧
  next (fetch 0 3) patched = finish (Copied 3 [0;4;0]) patched ∧
  next (fetch 3 1) patched = finish Uninitialized patched.
Proof. repeat split; reflexivity. Qed.

Theorem slice_put_selection_first :
  next (patch_byte 3 2 0 7) (borrowed StoreFailed) = finish Bounds (borrowed StoreFailed).
Proof. reflexivity. Qed.

Theorem slice_put_gap_before_index :
  next (patch_byte 2 2 2 7) (borrowed StoreFailed) = finish Uninitialized (borrowed StoreFailed).
Proof. reflexivity. Qed.

Theorem slice_put_checks_whole_window :
  next (patch_byte 2 2 0 7) (borrowed Normal) = finish Uninitialized (borrowed Normal).
Proof. reflexivity. Qed.

Theorem slice_put_parent_bounds :
  next (patch_byte 1 1 1 7) (borrowed StoreFailed) = finish Bounds (borrowed StoreFailed) ∧
  next (patch_byte 4 0 0 7) (borrowed Normal) = finish Bounds (borrowed Normal).
Proof. split; reflexivity. Qed.

Theorem slice_put_fault_preserves_loan :
  mut_exit (patch_byte 1 1 0 7) (borrowed StoreFailed) Trap (borrowed StoreFailed)
    observed observed 0 0.
Proof.
  pose proof (certify_slice range_sites 1 1 0 eq_refl (outer StoreFailed) 3 1
              [Some 0;Some 4;Some 255;None] 7 (Nat.le_refl 4)) as H.
  exact (proj2 (proj2 (proj2 (proj2 H)))).
Qed.

Theorem slice_put_stale_generation :
  next (patch_byte 0 1 0 7) (M (outer Normal) 0 4 (Some observed) []) = None.
Proof. reflexivity. Qed.

Theorem slice_put_changed_binder :
  ¬ slice_put_contract (SliceSites (slice_source range_sites) 1 6 21
      (slice_buffer range_sites) (slice_offset range_sites) (slice_count range_sites)
      (slice_index range_sites) (slice_value range_sites) (Operand 13 6 15 1)).
Proof. intros [H _]. discriminate H. Qed.

Theorem slice_put_swapped_index :
  ¬ slice_put_contract (SliceSites (slice_source range_sites) 1 6 21
      (slice_buffer range_sites) (slice_index range_sites) (slice_count range_sites)
      (slice_offset range_sites) (slice_value range_sites) (slice_view range_sites)).
Proof. intros [H _]. discriminate H. Qed.

Theorem slice_put_wrong_order :
  ¬ slice_put_contract (SliceSites (Sites 1 1 14 7 0 0) 1 6 21
      (slice_buffer range_sites) (slice_offset range_sites) (slice_count range_sites)
      (slice_index range_sites) (slice_value range_sites) (slice_view range_sites)).
Proof. intros [H _]. discriminate H. Qed.

Theorem slice_put_maximum :
  let cap := (2 ^ 64 - 1)%Z in let off := (cap - 2)%Z in
  Nat.leb (Z.to_nat off + 3) (Z.to_nat cap) = false ∧
  Z.of_nat (Z.to_nat off + 1) = (cap - 1)%Z.
Proof.
  intros cap off.
  pose proof (proj2 (proj2 (certify_slice_put range_sites eq_refl))
              off 3%Z 1%Z ltac:(unfold off, cap; lia) ltac:(lia) ltac:(lia))
    as [_ [Hcount [_ [Hfits _]]]].
  pose proof (proj2 (proj2 (certify_slice_put range_sites eq_refl))
              off 2%Z 1%Z ltac:(unfold off, cap; lia) ltac:(lia) ltac:(lia))
    as [_ [_ [_ [_ [_ [Hpos _]]]]]].
  split.
  - change (Nat.leb (Z.to_nat off + Z.to_nat 3) (Z.to_nat cap) = false).
    rewrite <- Hfits. rewrite Z2Nat.id; [reflexivity|unfold cap; lia].
  - exact (proj1 (Hpos cap ltac:(unfold cap; lia) eq_refl ltac:(lia))).
Qed.


Section ExclusiveViews.
  Context `{!ownPGS L Σ, !EbiRead.readG Σ}.

  Theorem no_two_writers γ :
    EbiMut.writer γ (image observed) -∗ EbiMut.writer γ (image filled) -∗ False.
  Proof. apply EbiMut.unique. Qed.

  Theorem no_reader_during_write γ q :
    EbiMut.writer γ (image observed) -∗ EbiRead.view γ.1 q (image observed) -∗ False.
  Proof. apply EbiMut.no_reader. Qed.

  Theorem writer_cannot_release :
    ¬ (∀ γ, EbiMut.writer γ (image filled) ⊢ |==> EbiMut.dispose γ (retained_identity filled)).
  Proof. apply EbiMut.no_dispose. Qed.

  (* After the write returns, the owner uses the returned authority and view
     to lend a read share. The original disposal right survives both calls. *)
  Theorem read_after_write γ :
    ownP (borrowed Normal) ∗ EbiMut.dispose γ (retained_identity observed) ∗
    EbiMut.writer γ (image observed) ⊢
      WP put 3 [0] {{ v, ⌜v = Exit Stored modified⌝ ∗
        WP fetch 3 1 {{ w, ⌜w = Exit (Copied 3 [0]) modified⌝ ∗ ownP modified ∗
          EbiMut.dispose γ (retained_identity observed) ∗ EbiMut.writer γ (image filled) }} }}.
  Proof.
    destruct (proj1 fills_only_gap) as [_ [_ [_ [_ [Hrules _]]]]].
    iIntros "Hs". iApply (wp_wand with "[Hs]").
    { iApply ((proj2 (Hrules _ _ _)) γ with "Hs"). }
    iIntros (v) "(%Hv & Hs & Hd & Hwriter)". iSplit; first done.
    iDestruct "Hwriter" as "[Hc Hfull]".
    iApply (wp_wand with "[Hs Hc Hfull]").
    { iApply (restore_read (fetch 3 1) modified (Copied 3 [0]) filled
        (borrower_step (fetch 3 1) modified (Copied 3 [0]) filled eq_refl) γ.1 (image filled)). iFrame. }
    iIntros (w) "(%Hw & Hs & Hc & Hfull)". rewrite /EbiMut.writer. iFrame.
    iPureIntro. exact (proj1 Hw).
  Qed.
End ExclusiveViews.

(* The allocation match, the load, and the free keep distinct source
   identities. The caller occupies slot zero and backing two. *)
Definition protected_sites := AfterSites (Sites 1 7 12 0 17 1) 1 3 9 11
  (Operand 1 1 8 1) (Operand 2 2 14 2) (Operand 6 3 13 3) (Operand 6 3 18 3).
Definition guarded n := Guard protected_sites word 41 n.
Definition initial f := M (outer f) 4 2 None [].
Definition allocated := entry 3 41.
Definition made_cell := Created 7 allocated.
Definition read_cell := Loaded 12 allocated.
Definition after_state f events := M (outer f) 4 3 None (Released 17 allocated :: events).
Definition returned_state := after_state Normal [read_cell;made_cell].
Definition read_fault := after_state ReadFailed [made_cell].
Definition pending_state := M (outer Normal) 0 3 (Some allocated) [read_cell;made_cell].

Theorem guarded_division :
  run (guarded 3) (initial Normal) (Exit (Quotient 13) returned_state) returned_state.
Proof. do 5 (eapply advance; first reflexivity). constructor. Qed.

Theorem protected_division_is_safe :
  ensures (guarded 3) (initial Normal) (Quotient 13) returned_state.
Proof.
  destruct (certify_cell_after protected_sites word eq_refl eq_refl eq_refl)
    as [_ [_ [_ [_ H]]]].
  specialize (H 41 3 ltac:(unfold representable; lia) ltac:(unfold representable; lia)).
  pose proof (proj2 H (outer Normal) 2) as [_ [_ [_ [_ [_ [_ Hrun]]]]]].
  exact Hrun.
Qed.

Theorem guarded_division_by_zero :
  run (guarded 0) (initial Normal) (Exit Badarith returned_state) returned_state.
Proof. do 5 (eapply advance; first reflexivity). constructor. Qed.

Theorem load_fault_precedes_division :
  run (guarded 0) (initial ReadFailed) (Exit Trap read_fault) read_fault.
Proof. do 4 (eapply advance; first reflexivity). constructor. Qed.

Theorem pending_value_waits_for_free :
  next (Divide protected_sites 41 3) pending_state =
    Some (Finally protected_sites (Quotient 13),pending_state) ∧
  next (Resume (Quotient 13)) pending_state = None ∧
  next (Finally protected_sites (Quotient 13)) pending_state =
    Some (Resume (Quotient 13),returned_state).
Proof. repeat split. Qed.

Theorem pending_exception_waits_for_free :
  next (Divide protected_sites 41 0) pending_state =
    Some (Finally protected_sites Badarith,pending_state) ∧
  next (Resume Badarith) pending_state = None ∧
  next (Finally protected_sites Badarith) pending_state = Some (Resume Badarith,returned_state).
Proof. repeat split. Qed.

Theorem no_second_finalizer :
  next (Finally protected_sites Badarith) returned_state = None.
Proof. reflexivity. Qed.

Theorem finalizer_rejects_stale_cell :
  next (Finally protected_sites Badarith) (M (outer Normal) 0 4 (Some allocated) [made_cell]) = None.
Proof. reflexivity. Qed.

Theorem division_cannot_keep_cell :
  ¬ ensures (guarded 0) (initial Normal) Badarith pending_state.
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ guarded_division_by_zero H). Qed.

Theorem implicit_drop_is_not_free :
  ¬ ensures (guarded 3) (initial Normal) (Quotient 13)
      (M (outer Normal) 4 3 None [Released 1 allocated;read_cell;made_cell]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ guarded_division H). Qed.

Theorem no_read_event_on_failure :
  ¬ ensures (guarded 0) (initial ReadFailed) Trap (after_state ReadFailed [read_cell;made_cell]).
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ load_fault_precedes_division H). Qed.

Theorem after_never_swallows_error :
  ¬ ensures (guarded 0) (initial Normal) (Quotient 0) returned_state.
Proof. intros H. discriminate (must_observe _ _ _ _ _ _ guarded_division_by_zero H). Qed.

Theorem allocation_error_outside_guard :
  let s := initial (AllocFailed OutOfQuota) in
  next (guarded 0) s = finish (AllocationMismatch OutOfQuota) s ∧
  next (Finally protected_sites Badarith) s = None.
Proof. split; reflexivity. Qed.

Theorem limit_precedes_quota_and_read :
  let s := empty (Env 7 [caller] 3 3 ReadFailed) 2 in
  next (guarded 0) s = finish (AllocationMismatch TooLarge) s.
Proof. reflexivity. Qed.

Theorem quota_precedes_division :
  let s := empty (Env 7 [caller] 4 4 Normal) 2 in
  next (guarded 0) s = finish (AllocationMismatch OutOfQuota) s.
Proof. reflexivity. Qed.

Theorem protected_layout_must_be_u32 :
  ¬ cell_after_contract protected_sites (Layout [117;56] [1] [0] 1 1).
Proof. intros [_ [H _]]. discriminate H. Qed.

Theorem explicit_free_needs_the_matched_owner :
  ¬ cell_after_contract (AfterSites (after_source protected_sites) 1 3 9 11
      (seed_arg protected_sites) (divisor_arg protected_sites)
      (load_arg protected_sites) (Operand 6 3 18 1)) word.
Proof. intros [H _]. discriminate H. Qed.

Theorem protected_load_needs_a_loan :
  ¬ cell_after_contract (AfterSites (after_source protected_sites) 0 3 9 11
      (seed_arg protected_sites) (divisor_arg protected_sites)
      (load_arg protected_sites) (free_arg protected_sites)) word.
Proof. intros [H _]. discriminate H. Qed.
End Counterexamples.

Print Assumptions EbiStorage.certify_write.
Print Assumptions EbiStorage.certify_write_at.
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
Print Assumptions Counterexamples.write_at_with_frame.
Print Assumptions Counterexamples.empty_past_end_drops.
Print Assumptions Counterexamples.last_offset_cannot_wrap.
Print Assumptions Counterexamples.wrong_write_at_cleanup.
Print Assumptions EbiRead.certify.
Print Assumptions EbiStorage.certify_read_at.
Print Assumptions Counterexamples.snapshot_with_frame.
Print Assumptions Counterexamples.exact_snapshot.
Print Assumptions Counterexamples.empty_snapshot_at_end.
Print Assumptions Counterexamples.bounds_before_gap.
Print Assumptions Counterexamples.gap_before_failure.
Print Assumptions Counterexamples.snapshot_failure_keeps_owner.
Print Assumptions Counterexamples.snapshot_cannot_alias.
Print Assumptions Counterexamples.snapshot_cannot_change_data.
Print Assumptions Counterexamples.gap_is_not_zero.
Print Assumptions Counterexamples.failed_read_cannot_release.
Print Assumptions Counterexamples.no_stale_read.
Print Assumptions Counterexamples.cannot_read_after_release.
Print Assumptions Counterexamples.no_implicit_drop.
Print Assumptions Counterexamples.no_rebound_operand.
Print Assumptions Counterexamples.snapshot_cannot_wrap.
Print Assumptions Counterexamples.overlapping_reads.
Print Assumptions Counterexamples.read_cannot_retag_generation.
Print Assumptions Counterexamples.read_cannot_overwrite.
Print Assumptions Counterexamples.read_cannot_acquire_control.
Print Assumptions EbiMut.certify.
Print Assumptions EbiStorage.certify_write_mut.
Print Assumptions Counterexamples.fills_only_gap.
Print Assumptions Counterexamples.put_and_read_zero.
Print Assumptions Counterexamples.partial_write_keeps_gap.
Print Assumptions Counterexamples.empty_loan_commit.
Print Assumptions Counterexamples.bounds_before_store.
Print Assumptions Counterexamples.mut_fault_is_atomic.
Print Assumptions Counterexamples.mut_fault_cannot_release.
Print Assumptions Counterexamples.no_stale_writer.
Print Assumptions Counterexamples.no_write_to_cell.
Print Assumptions Counterexamples.mut_must_borrow.
Print Assumptions Counterexamples.mut_cannot_request_cleanup.
Print Assumptions Counterexamples.mut_cannot_use_read.
Print Assumptions Counterexamples.mut_wrong_argument.
Print Assumptions Counterexamples.mut_cannot_wrap.
Print Assumptions Counterexamples.no_two_writers.
Print Assumptions Counterexamples.no_reader_during_write.
Print Assumptions Counterexamples.writer_cannot_release.
Print Assumptions Counterexamples.read_after_write.
Print Assumptions EbiStorage.certify_cell_after.
Print Assumptions Counterexamples.guarded_division.
Print Assumptions Counterexamples.protected_division_is_safe.
Print Assumptions Counterexamples.guarded_division_by_zero.
Print Assumptions Counterexamples.load_fault_precedes_division.
Print Assumptions Counterexamples.pending_value_waits_for_free.
Print Assumptions Counterexamples.pending_exception_waits_for_free.
Print Assumptions Counterexamples.no_second_finalizer.
Print Assumptions Counterexamples.finalizer_rejects_stale_cell.
Print Assumptions Counterexamples.division_cannot_keep_cell.
Print Assumptions Counterexamples.implicit_drop_is_not_free.
Print Assumptions Counterexamples.no_read_event_on_failure.
Print Assumptions Counterexamples.after_never_swallows_error.
Print Assumptions Counterexamples.allocation_error_outside_guard.
Print Assumptions Counterexamples.limit_precedes_quota_and_read.
Print Assumptions Counterexamples.quota_precedes_division.
Print Assumptions Counterexamples.protected_layout_must_be_u32.
Print Assumptions Counterexamples.explicit_free_needs_the_matched_owner.
Print Assumptions Counterexamples.protected_load_needs_a_loan.

Print Assumptions EbiStorage.certify_slice_put.
Print Assumptions Counterexamples.slice_put_correct_byte.
Print Assumptions Counterexamples.slice_put_keeps_outside_gap.
Print Assumptions Counterexamples.slice_put_selection_first.
Print Assumptions Counterexamples.slice_put_gap_before_index.
Print Assumptions Counterexamples.slice_put_checks_whole_window.
Print Assumptions Counterexamples.slice_put_parent_bounds.
Print Assumptions Counterexamples.slice_put_fault_preserves_loan.
Print Assumptions Counterexamples.slice_put_stale_generation.
Print Assumptions Counterexamples.slice_put_changed_binder.
Print Assumptions Counterexamples.slice_put_swapped_index.
Print Assumptions Counterexamples.slice_put_wrong_order.
Print Assumptions Counterexamples.slice_put_maximum.
