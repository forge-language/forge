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

theorem full_write (us : Units) (valid : boundedUnits us) (cap : Nat)
    (fits : 3 * us.length ≤ cap) : encodeInto cap (scalars us) = encode us := by
  have bound := utf8_length_bound us valid
  obtain ⟨_, _, _, h | h⟩ := encodeInto_spec (scalars us) cap
  · exact h.symm
  · change cap < (encode us).length ∧ _ at h
    omega

theorem short_fits (us : Units) (valid : boundedUnits us) (short : us.length ≤ 64) :
    encodeInto 192 (scalars us) = encode us := full_write us valid 192 (by omega)

/-- Bytes after the written prefix can come from any previous workspace user. -/
def scratchSlice (us : Units) (stale : Bytes) (a e : Nat) (cap : Nat := 192) : Bytes :=
  let bs := encodeInto cap (scalars us)
  viewed (bs ++ stale) a (min e bs.length)

theorem scratchSlice_eq (us : Units) (valid : boundedUnits us) (stale : Bytes) (a e cap : Nat)
    (guard : 3 * us.length ≤ cap ∨ e + 3 ≤ cap) :
    scratchSlice us stale a e cap = copied (encode us) a e := by
  let w := encodeInto cap (scalars us)
  obtain ⟨_, tail, ht, hc⟩ := encodeInto_spec (scalars us) cap
  change encode us = w ++ tail at ht
  change encode us = w ∨ (cap < (encode us).length ∧ cap < w.length + 4) at hc
  change viewed (w ++ stale) a (min e w.length) = _
  rw [← copy_eq_view]
  unfold copied
  rw [List.take_append_of_le_length (Nat.min_le_right _ _)]
  congr 1
  rcases hc with full | partialBound
  · rw [full]
    exact List.take_eq_take.mpr (by omega)
  · have bound := utf8_length_bound us valid
    have early : e ≤ w.length := by omega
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

/-- A reused high-water buffer can exceed the requested capacity. For prefix
    writes the destination is clipped. For whole-string writes it can be larger. -/
def destination (old capacity whole : Nat) : Nat :=
  let size := if old < capacity then min 196608 (max capacity (2 * old)) else old
  if capacity < size ∧ capacity < whole then capacity else size

theorem destination_fits (old capacity whole : Nat) (eligible : capacity ≤ 196608) :
    capacity ≤ destination old capacity whole := by
  unfold destination
  split <;> dsimp only <;> split <;> omega

private theorem bounded_round_exact (round : Nat → Nat)
    (mono : ∀ x y, x ≤ y → round x ≤ round y)
    (exactSmall : ∀ x, x ≤ 196609 → round x = x)
    (x : Nat) (eligible : round x ≤ 196608) : round x = x := by
  apply exactSmall
  by_cases h : x ≤ 196609
  · exact h
  · have above := mono 196609 x (by omega)
    rw [exactSmall 196609 (by decide)] at above
    omega

/-- On the bounded path the minimum of the two rounded operands is exact.
    Monotonicity rules out a large operand rounding down into the eligible range. -/
theorem bounded_capacity (round : Nat → Nat)
    (mono : ∀ x y, x ≤ y → round x ≤ round y)
    (exactSmall : ∀ x, x ≤ 196609 → round x = x)
    (whole endPlus : Nat) (eligible : min (round whole) (round endPlus) ≤ 196608) :
    min (round whole) (round endPlus) = min whole endPlus := by
  have eq : round (min whole endPlus) = min (round whole) (round endPlus) := by
    rcases Nat.le_total whole endPlus with h | h
    · rw [Nat.min_eq_left h, Nat.min_eq_left (mono _ _ h)]
    · rw [Nat.min_eq_right h, Nat.min_eq_right (mono _ _ h)]
  rw [← eq] at eligible ⊢
  exact bounded_round_exact round mono exactSmall _ eligible

/-- The primitive str_len path. A previous substring call can leave a larger
    workspace. The medium path counts only bytes written by this call. -/
def primitiveLength (available : Bool) (round : Nat → Nat) (us : Units) (old : Nat) : Nat :=
  if us.length ≤ 64 ∧ available = true then (encodeInto 192 (scalars us)).length
  else if round (3 * us.length) ≤ 8192 ∧ available = true then
    (encodeInto (max 8192 old) (scalars us)).length
  else (encode us).length

theorem shippedLength_equivalent (available : Bool) (round : Nat → Nat)
    (mono : ∀ x y, x ≤ y → round x ≤ round y) (exactSmall : ∀ x, x ≤ 196609 → round x = x)
    (us : Units) (valid : boundedUnits us) (old : Nat) :
    primitiveLength available round us old = (encode us).length := by
  unfold primitiveLength
  split
  · rename_i short
    rw [short_fits us valid short.1]
  · split
    · rename_i medium
      have bound := medium.1
      rw [bounded_round_exact round mono exactSmall _ (by omega)] at bound
      rw [full_write us valid _ (by omega)]
    · rfl

/-- Natural representatives of nonnegative Number values suffice for clipped
    indices. Infinity is represented above all safe array lengths. The two
    Number operations in capacity selection round their results separately. -/
def primitiveSubstring (available : Bool) (us : Units) (a n : Int)
    (number : Int → Nat) (stale : Bytes) (old : Nat) : Outcome :=
  if a < 0 ∨ n < 0 then .null else
  if n = 0 then .string [] else
  let start := number a
  let stop := number (a + n)
  if us.length ≤ 64 && us.all (· ≤ 127) then .string (viewed us start stop)
  else if (us.length ≤ 64 ∨ a + n ≤ 189) ∧ available = true then
    result (decode (scratchSlice us stale start stop))
  else
    let whole := number (Int.ofNat (3 * us.length))
    if Int.ofNat (3 * us.length) ≤ a then .string [] else
    let capacity := min whole (number (Int.ofNat (stop + 3)))
    if capacity ≤ 196608 ∧ available = true then
      result (decode (scratchSlice us stale start stop (destination old capacity whole)))
    else result (decode (viewed (encode us) start stop))

theorem shippedSubstring_equivalent (available : Bool) (us : Units) (valid : boundedUnits us)
    (a n : Int) (number : Int → Nat) (stale : Bytes) (old : Nat)
    (monotone : ∀ i j, 0 ≤ i → i ≤ j → number i ≤ number j)
    (safeExact : ∀ i, 0 ≤ i → i ≤ 2^53 - 1 → number i = i.toNat)
    (arrayLength : (encode us).length ≤ 2^53 - 1) :
    primitiveSubstring available us a n number stale old =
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
          apply congrArg (fun bs => result (decode bs))
          apply scratchSlice_eq
          · exact valid
          · rcases guard.1 with short | early
            · left; omega
            · right
              rw [safeExact _ (by omega) (by omega)]
              omega
        · split
          · rename_i past
            have h := monotone (Int.ofNat (encode us).length) a (Int.ofNat_zero_le _)
              (Int.le_trans (Int.ofNat_le.mpr (utf8_length_bound us valid)) past)
            rw [safeExact (Int.ofNat (encode us).length) (Int.ofNat_zero_le _)
              (Int.ofNat_le.mpr arrayLength)] at h
            rw [copy_eq_view]
            simp [viewed, List.drop_eq_nil_of_le h, decode, decodeRaw,
              stripBom, result]
          · split
            · rename_i guard
              let stop := number (a + n)
              let whole := number (Int.ofNat (3 * us.length))
              let cap := min whole (number (Int.ofNat (stop + 3)))
              have fits := destination_fits old cap whole guard.1
              have exactCap : cap = min (3 * us.length) (stop + 3) :=
                bounded_capacity (fun x => number (Int.ofNat x))
                  (fun x y h => monotone _ _ (Int.ofNat_zero_le _) (Int.ofNat_le.mpr h))
                  (fun x hx => safeExact _ (Int.ofNat_zero_le _) (Int.le_trans (Int.ofNat_le.mpr hx) (by decide))) _ _ guard.1
              apply congrArg (fun bs => result (decode bs))
              apply scratchSlice_eq us valid
              change 3 * us.length ≤ destination old cap whole ∨ stop + 3 ≤ destination old cap whole
              omega
            · rw [copy_eq_view]

/- With two spare bytes the four-byte scalar cannot fit, even though its first
   byte falls in the requested range. The full decoder reports a fatal split. -/
#guard
  let us := List.replicate 197 65 ++ [0xd83d, 0xde00]
  decode (scratchSlice us [0xff] 197 198 (198 + 2)) == some [] &&
    decode (copied (encode us) 197 198) == none

#print axioms utf8_length_bound
#print axioms encodeInto_spec
#print axioms full_write
#print axioms scratchSlice_eq
#print axioms destination_fits
#print axioms shippedLength_equivalent
#print axioms bounded_capacity
#print axioms shippedSubstring_equivalent
end Forge.JsSubstring
