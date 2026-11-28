import JsSubstring

/-!
The prefix model covers the primitive string/BigInt branch with ordinary
TextEncoder/TextDecoder builtins. Bytes beyond the written prefix are arbitrary.
Replay both proof files from the repository root with `proofs/check-js-substring.sh`.
FFI coercions, modified builtins, and allocation failures are outside this model.
-/

namespace Forge.JsSubstring

/-- JavaScript strings contain only unsigned 16-bit code units. -/
def boundedUnits (us : Units) := ∀ u ∈ us, u < 65536

private theorem scalar_width (c : Char) : c.utf8Size ≤ 4 := by
  simp only [Char.utf8Size]
  split <;> first | decide | split <;> first | decide | split <;> decide

private theorem bmp_width {u : Nat} (h : u < 65536) : (Char.ofNat u).utf8Size ≤ 3 := by
  have bound : (Char.ofNat u).val ≤ (65535 : UInt32) := by
    change (Char.ofNat u).val.toNat ≤ 65535
    unfold Char.ofNat
    split
    · simpa [Char.ofNatAux, UInt32.toNat, BitVec.ofNatLt] using Nat.le_of_lt_succ h
    · decide
  simp only [Char.utf8Size]
  split <;> first | decide | split <;> first | decide | split <;> first | decide | rename_i hn; exact (hn bound).elim

theorem utf8_length_bound (us : Units) (valid : boundedUnits us) :
    (encode us).length ≤ 3 * us.length := by
  unfold encode
  induction us using scalars.induct with
  | case1 => decide
  | case2 u high v vs low ih =>
    have rest := ih (fun x hx => valid x (by simp [hx]))
    have width := scalar_width (Char.ofNat (65536 + (u - 55296) * 1024 + (v - 56320)))
    simp only [scalars, if_pos high, if_pos low, List.flatMap_cons, List.length_append,
      String.length_utf8EncodeChar, List.length_cons]
    omega
  | case3 u high v vs low ih =>
    have rest := ih (fun x hx => valid x (by simp [hx]))
    have width := bmp_width (u := 65533) (by decide)
    rw [scalars]
    simp only [if_pos high, if_neg low, List.flatMap_cons, List.length_append,
      String.length_utf8EncodeChar, List.length_cons]
    simp only [List.length_cons] at rest
    omega
  | case4 u high =>
    have width := bmp_width (u := 65533) (by decide)
    simp [scalars, high, width]
  | case5 u us high ih =>
    have rest := ih (fun x hx => valid x (by simp [hx]))
    have width := bmp_width (u := if 56320 ≤ u ∧ u < 57344 then 65533 else u)
      (by split <;> first | decide | exact valid u (by simp))
    rw [scalars.eq_def]
    simp only [if_neg high, List.flatMap_cons, List.length_append, String.length_utf8EncodeChar,
      List.length_cons]
    omega

/-- Bytes written by encodeInto. A scalar is emitted only when all its bytes fit. -/
def encodeInto : Nat → List Char → Bytes
  | _, [] => []
  | cap, c :: cs =>
    let bs := String.utf8EncodeChar c
    if bs.length ≤ cap then bs ++ encodeInto (cap - bs.length) cs else []

theorem encodeInto_spec (cs : List Char) (cap : Nat) :
    let full := cs.flatMap String.utf8EncodeChar
    let written := encodeInto cap cs
    written.length ≤ cap ∧ ∃ tail, full = written ++ tail ∧
      (full = written ∨ (cap < full.length ∧ cap < written.length + 4)) := by
  dsimp only
  induction cs generalizing cap with
  | nil => exact ⟨Nat.zero_le _, [], rfl, Or.inl rfl⟩
  | cons c cs ih =>
    rw [encodeInto, List.flatMap_cons]
    split
    · rename_i fits
      obtain ⟨hlen, tail, ht, hfull | hpartial⟩ := ih (cap - (String.utf8EncodeChar c).length)
      · refine ⟨by rw [List.length_append]; omega, tail, ?_, Or.inl (congrArg _ hfull)⟩
        simpa [List.append_assoc] using congrArg (String.utf8EncodeChar c ++ ·) ht
      · refine ⟨by rw [List.length_append]; omega, tail, ?_, Or.inr ?_⟩
        · simpa [List.append_assoc] using congrArg (String.utf8EncodeChar c ++ ·) ht
        · simp only [List.length_append]; omega
    · rename_i tooBig
      refine ⟨Nat.zero_le _, _, rfl, Or.inr ?_⟩
      have width : (String.utf8EncodeChar c).length ≤ 4 := by simpa using scalar_width c
      simp only [List.length_append, List.length_nil]
      omega

theorem short_fits (us : Units) (valid : boundedUnits us) (short : us.length ≤ 64) :
    encodeInto 192 (scalars us) = encode us := by
  have bound := utf8_length_bound us valid
  obtain ⟨_, _, _, h | h⟩ := encodeInto_spec (scalars us) 192
  · exact h.symm
  · change 192 < (encode us).length ∧ _ at h
    omega

/-- The backing array contains arbitrary stale bytes after the written prefix.
    Its end is clipped to written even when encodeInto consumed the whole input. -/
def scratchSlice (us : Units) (stale : Bytes) (a e : Nat) : Bytes :=
  let bs := encodeInto 192 (scalars us)
  viewed (bs ++ stale) a (min e bs.length)

theorem scratchSlice_eq (us : Units) (valid : boundedUnits us) (stale : Bytes) (a e : Nat)
    (guard : us.length ≤ 64 ∨ e ≤ 189) :
    scratchSlice us stale a e = copied (encode us) a e := by
  let w := encodeInto 192 (scalars us)
  obtain ⟨_, tail, ht, hc⟩ := encodeInto_spec (scalars us) 192
  change encode us = w ++ tail at ht
  change encode us = w ∨ (192 < (encode us).length ∧ 192 < w.length + 4) at hc
  change viewed (w ++ stale) a (min e w.length) = _
  rw [← copy_eq_view]
  unfold copied
  rw [List.take_append_of_le_length (Nat.min_le_right _ _)]
  congr 1
  rcases hc with full | partialBound
  · rw [full]
    exact List.take_eq_take.mpr (by omega)
  · have early : e ≤ w.length := by
      rcases guard with short | early
      · have := utf8_length_bound us valid
        omega
      · omega
    rw [ht, List.take_append_of_le_length early, Nat.min_eq_left early]

/-- Starts at or beyond the byte length give an empty view for any end index. -/
theorem past_end (us : Units) (valid : boundedUnits us) (a e : Nat)
    (past : 3 * us.length ≤ a) : copied (encode us) a e = [] := by
  rw [copy_eq_view]
  simp [viewed, List.drop_eq_nil_of_le (Nat.le_trans (utf8_length_bound us valid) past)]

/- Counterexample to allowing end = 190. 189 ASCII bytes leave three slots,
    too few for the following astral scalar. Byte 189 in the full encoding is F0. -/
#guard
  let us := List.replicate 189 65 ++ [0xd83d, 0xde00]
  scratchSlice us [0xaa, 0xbb, 0xcc] 189 190 == [] &&
    copied (encode us) 189 190 == [0xf0]

/- With a two-bytes-per-unit guard, a long three-byte BMP string would
   incorrectly return the empty string on a cut into a continuation byte. -/
#guard
  let us := List.replicate 65 0x0800
  2 * us.length ≤ 190 && decode (copied (encode us) 190 191) == none

/-- Natural representatives for nonnegative Number endpoints. Slice and subarray
    perform the final length clipping through list operations. Positive infinity
    may be represented by any value above all input and scratch lengths. -/
def primitiveSubstring (fastPastEnd available : Bool) (us : Units) (a n : Int)
    (number : Int → Nat) (stale : Bytes) : Outcome :=
  if a < 0 ∨ n < 0 then .null else
  if n = 0 then .string [] else
  let start := number a
  let stop := number (a + n)
  if us.length ≤ 64 && us.all (· ≤ 127) then .string (viewed us start stop)
  else if (us.length ≤ 64 ∨ a + n ≤ 189) ∧ available = true then
    result (decode (scratchSlice us stale start stop))
  else if fastPastEnd && decide (Int.ofNat (3 * us.length) ≤ a) then .string []
  else result (decode (viewed (encode us) start stop))

/-- V3 uses fastPastEnd=false. Enabling it additionally needs Number conversion
    to preserve the past-end check on the lengths of actual JavaScript strings.
    Small nonnegative endpoints are exactly representable. Decoder behavior is
    inherited unchanged even when a range splits a scalar or starts with a BOM. -/
theorem primitiveSubstring_equivalent (fastPastEnd available : Bool) (us : Units)
    (valid : boundedUnits us) (a n : Int) (number : Int → Nat) (stale : Bytes)
    (small : ∀ i, 0 ≤ i → i ≤ 189 → number i = i.toNat)
    (past : fastPastEnd = true → Int.ofNat (encode us).length ≤ a → (encode us).length ≤ number a) :
    primitiveSubstring fastPastEnd available us a n number stale =
      baseline us a n (fun i _ => number i) := by
  unfold primitiveSubstring baseline
  split
  · rfl
  · rename_i nonneg
    dsimp only
    split
    · rename_i zero
      simp [zero, copy_eq_view, viewed, decode, decodeRaw, stripBom, result]
    · split
      · rename_i yes
        have h : ascii us := by
          simp only [Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at yes
          exact fun u hu => Nat.lt_succ_of_le (yes.2 u hu)
        rw [byte_slice_eq_ascii_slice h]
        rfl
      · split
        · rename_i guard
          rw [scratchSlice_eq us valid stale _ _ (guard.1.imp_right (by
            intro early
            rw [small _ (by omega) early]
            omega))]
        · split
          · rename_i yes
            simp only [Bool.and_eq_true, decide_eq_true_eq] at yes
            have bound := utf8_length_bound us valid
            have clipped := past yes.1 (Int.le_trans (Int.ofNat_le.mpr bound) yes.2)
            rw [copy_eq_view]
            simp [viewed, List.drop_eq_nil_of_le clipped, decode, decodeRaw, stripBom, result]
          · rw [copy_eq_view]

/-- The shipped primitive string/BigInt implementation. Nonnegative BigInt to
    Number conversion is monotone and exact through the maximum safe integer.
    A successfully allocated typed array has a length within that bound. -/
theorem shippedSubstring_equivalent (available : Bool) (us : Units) (valid : boundedUnits us)
    (a n : Int) (number : Int → Nat) (stale : Bytes)
    (monotone : ∀ i j, 0 ≤ i → i ≤ j → number i ≤ number j)
    (safeExact : ∀ i, 0 ≤ i → i ≤ 2^53 - 1 → number i = i.toNat)
    (arrayLength : (encode us).length ≤ 2^53 - 1) :
    primitiveSubstring true available us a n number stale =
      baseline us a n (fun i _ => number i) := by
  apply primitiveSubstring_equivalent
  · exact valid
  · intro i nonnegative early
    exact safeExact i nonnegative (Int.le_trans early (by decide))
  · intro _ past
    let len := (encode us).length
    have safe : Int.ofNat len ≤ 2^53 - 1 := Int.ofNat_le.mpr arrayLength
    have h := monotone (Int.ofNat len) a (Int.ofNat_zero_le _) past
    rw [safeExact (Int.ofNat len) (Int.ofNat_zero_le _) safe] at h
    exact h

#print axioms utf8_length_bound
#print axioms encodeInto_spec
#print axioms short_fits
#print axioms scratchSlice_eq
#print axioms primitiveSubstring_equivalent
#print axioms shippedSubstring_equivalent
end Forge.JsSubstring
