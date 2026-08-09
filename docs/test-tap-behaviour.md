# Test script — tap behaviour (pre-1.5.0)

Three changes need a hand and a card. Everything below is audible or visible;
the console is only needed where it says so.

**Build under test:** `c3169cd` on `ota_0`, reported as 1.4.0.
**Trip is ~166 days out**, which matters — it is the distance that used to make
the countdown undemonstrable.

Work through in order. **A, then C, then B** if you only have five minutes: A is
the new risk, C is the regression it could have caused.

---

## A · Same card interrupts its own moment

*The thing that made you flap a card at a reader.*

1. Tap a band with a long sound — **Enchanted Rose Hotel** (Be Our Guest, ~7 s)
   is the best one.
2. While it is still talking, **lift the card clear of the reader**, then tap it
   again.

**Pass** — the clip cuts off mid-word and the new tap's moment starts.
**Fail** — it plays on to the end and your second tap is ignored.

Then the same thing without lifting:

3. Tap it, and while the sound plays, **press the same card down harder / wiggle
   it without taking it out of the field.**

**Pass** — nothing happens; the moment plays out.
**Fail** — it interrupts. That means a gap is being detected where there isn't
one, and a card left on the reader will be unusable.

---

## B · A resting card must not stutter

*This is the regression the fix could have introduced, and it is the one I care
about most.*

1. Put a card on the reader and **leave it there for a full minute.** Don't
   touch it.

**Pass** — one moment plays, then silence. The idle glow comes back and stays.
**Fail** — it restarts every second or two, or loops forever.

If this fails, stop and tell me. It is worse than the bug it fixes: the old
behaviour was "can't skip", this would be "can't put a card down".

---

## C · Nothing became silent

*A tap must always make a sound. Quick regression pass.*

1. Tap each of four or five different bands once.

**Pass** — every single tap plays something.
**Fail** — any tap that produces silence. Note which band.

---

## D · The countdown is reachable again

*The demo that failed.*

1. Tap the **same** band repeatedly — lift and re-tap, about once every few
   seconds, up to eight times.

**Pass** — you hear the countdown at least once, and a cheeky line at least
once, within those eight taps. Roughly: countdown around taps 2–4, cheeky a
little later.
**Fail** — eight taps and no countdown at all.

Note that A makes this easier to test: you can cut a long clip short instead of
waiting it out.

2. Tap a **different** band, then go back to the first.

**Pass** — the cheeky pressure resets (a different card means the joke's premise
is gone), but the countdown keeps building. Practically: switching cards should
not make the countdown *harder* to reach.

---

## E · Ask it to explain itself

Console, at `magicmaker>`:

```
countdown why
```

Expect something like:

```
last tap:
  166 day(s) out
  base 15  + first-today 25  + pressure 0  ->  40%
  rolled 59 -> no
now:
  countdown pressure 20 (global, resets at midnight or when it fires)
  cheeky    pressure 25 (this band, resets on a different band)
```

**Pass** — the numbers move as you tap: pressure climbs on taps that produce
nothing, and drops to 0 the tap after the countdown fires.
**Fail** — pressure never changes, or the countdown fires with pressure still
high.

This is also the answer to "why didn't it play?" — if something feels wrong in
A–D, run this straight afterwards and send me what it says.

---

## What to send back

For anything that fails: which test, which band, and the output of
`countdown why` immediately after. A serial capture is ideal but not required —
the symptom and the band are usually enough.

## Not covered here

The unresolvable-cue fallback (a band enrolled to a sound the device does not
have) cannot be triggered without uploading a custom cue and deleting it. It
will get exercised for real the first time a band is enrolled to a caretaker
sound before that theme is installed.
