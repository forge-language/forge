import Init

/-!
Value semantics of the byte-based JS `str_sub` and its short-ASCII specialization.
Replay both proof files from the repository root with `proofs/check-js-substring.sh`.

Strings are lists of UTF-16 code units (represented by naturals). In the
primitive-string/BigInt theorem the two endpoint functions stand for Number
conversion and normalization against the supplied length. Quantifying over
arbitrary such functions includes clipping, rounding and positive infinity.
The bound functions must agree between the two calls on equal lengths.
The regex is modeled by testing each unit, and slice and subarray by list
ranges. The private encoded buffer does not change during decoding. Fresh and
reused non-streaming fatal decoders are modeled by the same stateless function.
The connection of these primitive models to ECMAScript/WHATWG and the emitted
C string literal is external. FFI coercion, modified builtins and resource
failures are outside this theorem.
-/

namespace Forge.JsSubstring

abbrev Units := List Nat
abbrev Bytes := List UInt8

/-- TextEncoder first converts UTF-16 to Unicode scalar values (USVString). -/
def scalars : Units → List Char
  | [] => []
  | u :: us =>
    if 0xd800 ≤ u ∧ u < 0xdc00 then
      match us with
      | v :: vs =>
        if 0xdc00 ≤ v ∧ v < 0xe000 then
          Char.ofNat (0x10000 + (u - 0xd800) * 1024 + (v - 0xdc00)) :: scalars vs
        else Char.ofNat 0xfffd :: scalars (v :: vs)
      | [] => [Char.ofNat 0xfffd]
    else
      Char.ofNat (if 0xdc00 ≤ u ∧ u < 0xe000 then 0xfffd else u) :: scalars us

def encode (us : Units) : Bytes :=
  (scalars us).flatMap String.utf8EncodeChar

def utf16 (c : Char) : Units :=
  if c.toNat < 0x10000 then [c.toNat]
  else [0xd800 + (c.toNat - 0x10000) / 1024, 0xdc00 + (c.toNat - 0x10000) % 1024]

/-- Decode one-byte scalars directly. The remaining multibyte suffix is
    validated and decoded by Lean's standard strict UTF-8 decoder. -/
def decodeRaw : Bytes → Option Units
  | [] => some []
  | b :: bs =>
    if b.toNat < 128 then (decodeRaw bs).map (b.toNat :: ·)
    else (String.fromUTF8? ⟨(b :: bs).toArray⟩).map (fun s => s.data.flatMap utf16)

def stripBom : Units → Units
  | [] => []
  | c :: cs => if c = 0xfeff then cs else c :: cs

def decode (bs : Bytes) : Option Units := (decodeRaw bs).map stripBom

def ascii (us : Units) : Prop := ∀ u ∈ us, u < 128

private theorem encodeChar_ascii {u : Nat} (h : u < 128) :
    String.utf8EncodeChar (Char.ofNat u) = [u.toUInt8] := by
  have hv : u.isValidChar := Or.inl (by omega)
  have le : (Char.ofNat u).val ≤ 0x7f := by
    change (Char.ofNat u).val.toNat ≤ 127
    simp [Char.ofNat, hv, Char.ofNatAux, UInt32.toNat, BitVec.ofNatLt]
    omega
  rw [String.utf8EncodeChar, if_pos le]
  simp [Char.ofNat, hv, Char.ofNatAux, UInt32.toUInt8, Nat.toUInt8,
    UInt8.ofNat, BitVec.ofNatLt, BitVec.ofNat]
  rfl

theorem encode_ascii {us : Units} (h : ascii us) : encode us = us.map Nat.toUInt8 := by
  induction us with
  | nil => rfl
  | cons u us ih =>
    have hu := h u (by simp)
    have rest := ih (fun v hv => h v (by simp [hv]))
    have high : ¬ (0xd800 ≤ u ∧ u < 0xdc00) := by omega
    have low : ¬ (0xdc00 ≤ u ∧ u < 0xe000) := by omega
    change (scalars (u :: us)).flatMap _ = _
    rw [scalars.eq_def]
    simpa [high, low, encodeChar_ascii hu, encode] using congrArg (u.toUInt8 :: ·) rest

private theorem decodeRaw_ascii {us : Units} (h : ascii us) :
    decodeRaw (us.map Nat.toUInt8) = some us := by
  induction us with
  | nil => rfl
  | cons u us ih =>
    have hu := h u (by simp)
    have byte : u.toUInt8.toNat = u := by
      change u % 256 = u
      exact Nat.mod_eq_of_lt (by omega)
    have rest := ih (fun v hv => h v (by simp [hv]))
    simp [decodeRaw, byte, hu, rest]

theorem decode_ascii {us : Units} (h : ascii us) : decode (us.map Nat.toUInt8) = some us := by
  rw [decode, decodeRaw_ascii h]
  cases us with
  | nil => rfl
  | cons u us =>
    have hu := h u (by simp)
    have noBom : u ≠ 0xfeff := by omega
    simp [stripBom, noBom]

def copied (xs : List α) (a e : Nat) := (xs.take e).drop a
def viewed (xs : List α) (a e : Nat) := (xs.drop a).take (e - a)

theorem copy_eq_view (xs : List α) (a e : Nat) : copied xs a e = viewed xs a e :=
  List.drop_take e a xs

/-- All endpoints, including reversed or out-of-range ones. -/
theorem byte_slice_eq_ascii_slice {us : Units} (h : ascii us) (a e : Nat) :
    decode (copied (encode us) a e) = some (viewed us a e) := by
  rw [encode_ascii h, copy_eq_view]
  have hr : ascii (viewed us a e) :=
    fun u hu => h u (List.mem_of_mem_drop (List.mem_of_mem_take hu))
  simpa [viewed, List.map_drop, List.map_take] using decode_ascii hr

inductive Outcome where
  | null
  | fatal
  | string (us : Units)
  deriving DecidableEq

def result : Option Units → Outcome
  | none => .fatal
  | some s => .string s

abbrev Bound := Int → Nat → Nat

def baseline (us : Units) (a n : Int) (index : Bound) : Outcome :=
  if a < 0 ∨ n < 0 then .null else
  let bs := encode us
  result (decode (copied bs (index a bs.length) (index (a+n) bs.length)))

def candidate (us : Units) (a n : Int) (index : Bound) : Outcome :=
  if a < 0 ∨ n < 0 then .null else
  if us.length ≤ 64 && us.all (· ≤ 127) then
    .string (viewed us (index a us.length) (index (a+n) us.length))
  else
    let bs := encode us
    result (decode (viewed bs (index a bs.length) (index (a+n) bs.length)))

theorem substring_equivalent (us : Units) (a n : Int) (index : Bound) :
    candidate us a n index = baseline us a n index := by
  unfold candidate baseline
  split
  · rfl
  · split
    · rename_i guardTrue
      have h : ascii us := by
        simp only [Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at guardTrue
        intro u hu
        have := guardTrue.2 u hu
        omega
      have len : (encode us).length = us.length := by simp [encode_ascii h]
      dsimp only
      rw [len, byte_slice_eq_ascii_slice h]
      rfl
    · dsimp only
      rw [copy_eq_view]

-- Widening the guard to include U+0080 would turn an invalid one-byte cut
-- into a successful UTF-16 slice.
#guard decode (copied (encode [128]) 0 1) == none && viewed [128] 0 1 == [128]
#guard decode (encode [0xfeff, 65]) == some [65]

-- Moving the end forward by one returns an extra code unit.
example : decode (copied (encode [0, 127]) 0 1) ≠ some (viewed [0, 127] 0 2) := by
  rw [byte_slice_eq_ascii_slice (by simp [ascii] : ascii [0, 127])]
  decide

#print axioms substring_equivalent
end Forge.JsSubstring
