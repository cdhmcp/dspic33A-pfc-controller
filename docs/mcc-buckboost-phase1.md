# Phase 1 — MCC Configuration Changes for Four-Switch Buck-Boost

## Context

`docs/dspic-functional-blockdiagram-Buck-Boost.png` replaces the single-leg boost
architecture with a **four-switch buck-boost**: two complementary PWM generator pairs,
three mode states (Buck = 1, Buck-Boost = 2, Boost = 3), and a **comparator-based
modulator** fed by DAC ramps.

This document is the **MCC work order** — the first step, done in the MCC GUI before any
hand-written code changes. It is written to be followed while clicking through MCC, and
to be verified against the regenerated output afterward.

Confirmed decisions from discussion:
- **PG1 = Boost leg (RD2/RD3), PG5 = Buck leg (RD5/RD6).** The diagram labels all four
  boxes "PWM 5" and both pairs "Buck H/L"; treated as a copy-paste slip.
- **Op amps run as voltage followers** for Phase 1 bring-up; real compensators later.
- **Modulator uses the Current Limit PCI, cycle-by-cycle** (datasheet §15.8.4).
- Work is phased; Phase 2 adds the comparators, DAC ramps and PCI wiring.

**Scope boundary:** this document covers MCC GUI changes *only*. Code changes
(`pfc_app.c`, `pfc_isr.c`, `pfc_params.h`, trace) are Phase 1b, after this regenerates
cleanly. Comparators, DAC slope ramps and diode emulation are Phase 2.

---

## 0. Before you touch MCC — read this

### 0.1 Three MCC fixups in application code that regeneration will break

These are deliberate hand edits that MCC does not know about. **Verify all three still
compile and are still present after regenerating.** All live in `PFC_App_Init()`:

| Fixup | Line | Why it exists |
|---|---|---|
| `U1CONbits.RXEN = 0U;` | `pfc_app.c:191` | MCC's UART template emits a bare `${rxEnableBit} = 1;` with no conditional (`uart1.c:117`). **No MCC checkbox can stop it.** Regeneration brings it back every time. |
| `PFC_Vref_Set(0U);` | `pfc_app.c:209` | MCC leaves `DAC1DAT = 0xCD00CD` (205 counts, `cmp1.c:82`) — a live setpoint on OPA1(+) before any app code runs. |
| `CMP3_Calibrate();` | `pfc_app.c:205` | `DACCTRL1`'s INL/DNL trim is shared module-wide, so this one call also calibrates DAC1. **Do not add `CMP1_Calibrate()`** — it writes identical bits. |

Interrupt priorities are a **fourth** case and are now handled in §2 — move them into
MCC. (An earlier revision of this document claimed "MCC's interrupt tab does not set
these." **That was wrong** — MCC generates `INTERRUPT_Initialize()` with explicit
priorities. See §2.)

### 0.2 ⚠ The sharpest risk in this whole change: ADC4 `TRG1SRC`

The 2026-07-22 devlog records a fixup `AD4CH0CON1bits.TRG1SRC = 1U` that was **later
removed** because MCC's generated config became correct. Verified: `adc4.c:135-141` now
has `TRG1SRC = 1` in all four channels, and **no guard remains in application code**.

All four ADC4 channels are already allocated:

| Channel | PINSEL | Pin | Function |
|---|---|---|---|
| AD4CH0 | AD4AN2 | RB7 | VAVG (line average) |
| AD4CH1 | AD4AN4 | RB10 | Frequency select |
| AD4CH2 | AD4AN0 | RB4 | Dead time, PG1 |
| AD4CH3 | AD4AN1 | RB6 | Dead time, PG5 |

**If this change touches ADC4 at all, `TRG1SRC` can silently revert to 0.** The failure
mode has no fault and no trace line: stuck in `PFC_STATE_STANDBY` forever with
`g_vavg_raw == 0`.

**Mitigation, and the reason §1 avoids ADC changes entirely:** derive the buck-boost mode
in software from `g_vavg_raw`, which is already sampled. No new ADC channel, no ADC4
touch, risk avoided rather than managed. Phase 1b will also re-add a defensive assertion
on all four `AD4CHnCON1` low bits as a permanent regeneration guard.

### 0.3 Build-file divergence — check after every regeneration

| List | Maintained by | Lists `pfc_*.c`? | Risk |
|---|---|---|---|
| `cmake/.../.generated/file.cmake` | **MCC** | **yes** | MCC can **lose** the hand-written sources — and this is the list the VS Code build actually uses |
| `.vscode/*.mplab.json` | MCC | no (uses a `"fileSet"` glob) | picks them up implicitly, low risk |
| `nbproject/configurations.xml` | **nobody** | yes (hand-added 3×) | **new MCC files get missed** — an MPLAB X build links without them |

The devlog documents the `configurations.xml` trap three times (`tmr2.c` 2026-12-03,
`cmp1.c` 2026-12-09, `pfc_trace.c` + UART files 2026-12-10). The mirror-image risk on
`file.cmake` is **not documented anywhere** — note it if it bites.

⚠ The current `configurations.xml` hand-edits have **never been validated by an actual
MPLAB X IDE build** (the devlog lists this as still-open). This change is a good moment
to finally do that.

### 0.4 Commit before you start

`git status` currently shows modified `.mc3` and `mcc-manifest-autosave.yml`. Commit or
stash first, so the MCC diff from this work is readable in isolation.

---

## 1. What does NOT need an MCC change (verify, don't edit)

Checked against the generated output — these already support the four-switch bridge:

| Requirement | Current state | Evidence |
|---|---|---|
| **Independent duty per leg** | Already available | `MDCSEL = 0` on both generators (`pwm.c:103`, `pwm.c:161`) → each uses its own `PGxDC`, not the shared `MDC`. Only `pfc_isr.c` needs changing (Phase 1b). |
| **Shared, synchronised period** | Already correct | `MPERSEL = 1` on both → both take period from `MPER`. `PG1PER`/`PG5PER` are inert. |
| **Complementary H/L pairs with dead time** | Already correct | `PG1IOCON1 = PG5IOCON1 = 0xC` → `PMOD = Complementary`, `PENH`/`PENL` enabled, both active-high. |
| **PG5 slaved to PG1's timebase** | Already correct | `PG1CON` `MSTEN = 1`, `SOCS = Self-trigger`; `PG5CON` `MSTEN = 0`, `SOCS = PG1 trigger output`; `PG1EVT1 = 0x80001` → `PGTRGSEL = EOC`. |
| **Four pins mapped** | Already correct | RD2 = PWM1H, RD3 = PWM1L, RD5 = PWM5H, RD6 = PWM5L (DS70005591D Table 5). |
| **LEB available for Phase 2** | Free | `PG1LEB = PG5LEB = 0x0` (`pwm.c:131`, `189`). |

**So the PWM module is structurally ready.** The MCC work below is narrower than it
first appears: it is mostly about **safety** (§3), **hygiene** (§2) and **not breaking things** (§0).

⚠ **Preserve the PG5-before-PG1 start ordering** in any code path that enables the
generators. `pfc_app.c:94-95` explains why:

> *"PG5 takes its start-of-cycle from PG1's trigger output (PG5CON SOCS = PG1, PG1EVT1
> PGTRGSEL = EOC), so it must be armed before PG1's first EOC."*

---

## 2. Interrupt priorities — move them into MCC

**Recommendation: set them in MCC, and delete the code overrides.** Reasoning and the
discrepancy it exposes below.

### What is actually true today

MCC **does** generate interrupt priorities — `INTERRUPT_Initialize()` in
`mcc_generated_files/system/src/interrupt.c`:

```c
IPC22bits.AD2CH0IP = 5;   // ADC2
IPC25bits.AD3CH0IP = 5;   // ADC3
IPC15bits.CNCIP    = 1;   // Change notice C (SW0)
IPC6bits.T1IP      = 1;   // Timer1
IPC6bits.T2IP      = 1;   // Timer2
```

`SYSTEM_Initialize()` calls `INTERRUPT_Initialize()` **last** (`system.c:75`), and
`main.c:27` then calls `PFC_App_Init()`, which overrides three of the five
(`pfc_app.c:285-287`):

```c
IPC22bits.AD2CH0IP = 6U;
IPC25bits.AD3CH0IP = 5U;
IPC6bits.T1IP      = 3U;
```

The override ordering works — code runs after MCC — but the arrangement has three
problems.

### ⚠ The discrepancy this exposed

| Source | MCC (`interrupt.c`) | Code (`pfc_app.c`) | Agree? |
|---|---|---|---|
| AD2CH0 | **5** | **6** | ❌ **conflict** |
| AD3CH0 | 5 | 5 | ✅ redundant |
| T1 | **1** | **3** | ❌ conflict |
| T2 | 1 | *(not touched)* | ✅ |
| CNC | 1 | *(not touched)* | ✅ |

Two of the three overrides genuinely disagree with MCC, and **one is pure duplication**:
`IPC25bits.AD3CH0IP = 5U` sets exactly what MCC already set. Anyone reading
`pfc_app.c:285-287` reasonably assumes all three are corrections — one is not.

The `.mc3` stores this as an `intTable` containing **only** `AD2CH0: 5` and
`AD3CH0: 5`. The timers are absent from the table, which is why they fall out at 1.

### Why MCC is the right home

- **One source of truth.** The priority relationships are a *design decision* about the
  two-rate scheduler, not a workaround for an MCC limitation. Unlike `U1CONbits.RXEN`
  (§0.1), where the generator template actively fights the setting and MCC genuinely
  cannot express the intent, **MCC can express all four values** — the `IPC` fields are
  3 bits wide with levels 0–7 valid and 4 as the POR default (DS70005591D §10.7.1).
- **It removes a silent-failure mode.** Today the override and the generated value can
  drift apart with no diagnostic. Verification step 6 in the earlier revision asked you
  to check this by hand after every regeneration — a recurring manual chore that
  disappears if MCC owns the values.
- **It makes the MCC diff honest.** With priorities in the `.mc3`, a future change to
  them shows up in version control as an MCC change, which is what it is.

### Target MCC interrupt table

| Source | Priority | Why |
|---|---|---|
| **AD2CH0** | **6** | Multiplier ISR, 100 kHz; highest because it feeds DAC3 every tick |
| **AD3CH0** | **5** | Duty ISR, runs at switching frequency with a 400-cycle budget |
| **T1** | **3** | 10 µs fast tick — **must** sit above T2 |
| **T2** | **1** | 1 ms slow tick: state machine + the `1/VAVG²` divide |
| CNC | 1 | SW0 change notice, unchanged |

**The T1 > T2 relationship is the load-bearing one.** At equal priority Timer1 cannot
preempt Timer2, so the 1 ms tick's divide and state machine would delay the 10 µs tick.
T2 stays at 1 because **priority 0 effectively disables the interrupt** — the datasheet
states an interrupt "must have a priority level greater than the current CPU priority to
initiate an exception process" (§10.7.1), and the CPU's normal IPL is 0.

### What to do

1. In MCC's interrupt configuration, set **AD2CH0 = 6**, **AD3CH0 = 5**, **T1 = 3**,
   **T2 = 1** (T2 and CNC are already 1; confirm rather than change).
2. **Generate**, and confirm `interrupt.c` now reads `AD2CH0IP = 6` and `T1IP = 3`.
3. **Then delete the three lines** at `pfc_app.c:285-287` and the comment above them,
   replacing it with a one-line pointer to MCC so a future reader knows where the
   priorities now live and why the ordering matters.

⚠ **Do steps 1–2 before step 3**, and verify `interrupt.c` in between. If MCC's
interrupt table cannot be made to hold a non-default timer priority for some reason the
GUI imposes, keep the code override and **fix the comment instead** — the honest fallback
is "MCC owns ADC priorities, code owns the timer relationship," documented as such. Do
not delete the overrides on the assumption that MCC took them.

⚠ **This is the one part of this work order that is not purely additive** — it removes
code. Everything else in §3 only adds a register value. If bench time is short, §3 is
the change that matters for safety; this one is hygiene and can follow.

---

## 3. The one required MCC change: PG5 fault protection

**The gap.** Every `PG5*PCI*` register is `0x0` (`pwm.c:157-197`). PG5 has **no fault
PCI of its own**. Today it is protected only transitively: stopping PG1 starves PG5's
start-of-cycle.

**Why that is not good enough for a bridge.** With PG5 driving the buck leg of a
four-switch bridge, a latched PG1 fault does not itself force PG5's outputs to a safe
state. There is also an up-to-1 ms window where only software has reacted:
`PG1EVT1 = 0x80001` has `FLT1IEN = 0`, so overcurrent is **polled** from the 1 kHz
Timer2 tick (`pfc_app.c:559`, `pfc_app.c:601`), not interrupt-driven.

**The change.** Give PG5 the same Fault-1 PCI that PG1 already has. CMP3 already owns
PSS bit 30, and the same comparator output can feed **multiple** PCI blocks, so this
costs no additional comparator and no additional pin.

### Target register values

| Register | Current | Target | Meaning |
|---|---|---|---|
| `PG5F1PCI2` | `0x0` | **`0x40000000`** | PSS bit 30 = Comparator 3 output (Table 15-4) |
| `PG5F1PCI1` | `0x0` | **`0x0`** (unchanged) | `ACP = 000` level-sensitive — same as PG1's |
| `PG5IOCON2` | `0x800` | **`0x800`** (unchanged) | `FLT1DAT = 0` → pins driven low on fault |

In MCC's PWM generator 5 configuration, set the **Fault 1 PCI source to Comparator 3**,
matching what PWM generator 1 already has. Leave the acceptance mode at level-sensitive
and the fault data state at 0, so PG5 mirrors PG1 exactly.

**Verify after regeneration:** `PG5F1PCI2 = 0x40000000UL` appears in `pwm.c`, and the
MCC comment above it reads `PSS 1073741824` (that comment is how MCC renders bit 30 —
it is easy to mistake for boilerplate; it is not).

### Companion code change (Phase 1b, noted here so it is not forgotten)

`PFC_EnterFault()` (`pfc_app.c:358`) currently clears only PG1's latch:

```c
PG1F1PCI1bits.SWTERM = 1U;
```

**PG5 needs the same**, or its latch will not clear on the retry out of the 5 s cooldown
and the buck leg stays dead after the first fault.

---

## 4. Optional MCC change: Fault interrupt instead of polling

**Not required for Phase 1**, but worth deciding now because it is an MCC checkbox.

Currently `FLT1IEN = 0` on both generators, so the software fault state lags the hardware
shutdown by up to 1 ms. The hardware response is already immediate (`FLT1DAT = 0`
overrides the pins), so **this is a reporting latency, not a safety gap.**

Enabling `FLT1IEN` would require a `_PWM1Interrupt` handler and careful thought about
priority against the existing IPL3/IPL5/IPL6 assignments. **Recommendation: leave it
polled for Phase 1.** The trace already timestamps the fault at 1 ms resolution, which is
adequate for bring-up, and adding an ISR here would change the interrupt-priority picture
that §0.1 warns about.

---

## 5. Deliberately NOT changed in MCC now

| Item | Why deferred |
|---|---|
| Comparator config (CMP1, CMP2, CMP6) | Phase 2. Reserved pins: CMP1/RA4, CMP2/RB8, CMP6/RA11. |
| DAC slope/ramp (`DACxSLPCON`) | Phase 2. Start/stop triggers `SLPSTRT`/`SLPSTOPA`/`SLPSTOPB` can select PWM1 or PWM5 (Tables 18-3/4/5), which is exactly the two generators in use. |
| `PG1LEB` / `PG5LEB` | Phase 2 — leading-edge blanking is part of the Current Limit PCI recipe. |
| Current Limit PCI (`PGxCLPCI1/2`) | Phase 2 — this is the modulator itself. |
| **Any ADC change** | Avoided on purpose, per §0.2. Mode is derived in software from `g_vavg_raw`. |
| Op-amp unity-gain bits | Done in code (`AMPxCON1bits.UGE`), not MCC, so the follower rig can be a compile-time switch. ⚠ **OPA1 also needs `REFEN = 0`** — see §7. |

### Phase 2 reference: the modulator recipe (datasheet Example 15-6, §15.8.4)

Recorded now so the Phase 1 config does not foreclose it:

```c
PG1CLPCI2              = 0x10000000; // CMP1 output as PCI source (PSS bit 28)
PG1CLPCI1bits.ACP      = 0b011;      // Latched acceptance
PG1CLPCI1bits.AQSS     = 0b010;      // LEB active as acceptance qualifier
PG1CLPCI1bits.AQPS     = 1;          // inverted: accept once LEB is over
PG1CLPCI1bits.TERM     = 0b001;      // terminate on active -> inactive
PG1CLPCI1bits.TSYNCDIS = 0;          // termination delayed to EOC (cycle-by-cycle)
PG1CLPCI1bits.PSYNC    = 0;          // not EOC-synced, so limit resets PWM immediately
PG1CLPCI1bits.TQSS     = 0b0000;     // no termination qualifier
PG1LEBbits.PHR         = 1;          // PWM1H rising edge starts the LEB counter
PG1LEB                 = (100 << 4); // 100 PWM clocks of blanking
PG1IOCON2bits.CLDAT    = 0b01;       // current-limit output state: H = 0, L = 1
```

Datasheet §15.8.4, on why the terminator is configured this way:

> *"The duty cycle is truncated when the PCI active signal goes high. To reset the PCI
> block for the next cycle, the PCI terminator is configured to detect the falling edge
> of the comparator (CMP1 Out). The terminator signal is then synchronized to the
> End-of-Cycle (EOC), and the PCI active signal is reset."*

**Diode emulation** is §15.8.5 "External Period Reset Mode" — the **Sync** PCI
(`PGxSPCI1/2`), not the Current Limit PCI, restarting the cycle when inductor current
returns to zero.

---

## 6. Step-by-step MCC work order

Two MCC edits, then one code deletion. Baselines for the diffs are already captured in
`docs/mcc-baseline/` (`pwm.c.baseline`, `adc4.c.baseline`, `file.cmake.baseline`),
and `docs/check-mcc-regen.sh` automates the §8 generated-output checks.

1. **Commit or stash** the current `.mc3` / manifest changes (§0.4).
2. **Open MCC.** Make both edits in one session so there is a single regeneration:
   - **PWM module → PWM Generator 5:** set **Fault 1 PCI source = Comparator 3** (§3).
     Leave acceptance mode level-sensitive and fault data = 0, mirroring PG1.
   - **Interrupt configuration (§2):** set **AD2CH0 = 6**, **AD3CH0 = 5**, **T1 = 3**,
     **T2 = 1**. T2 and CNC should already be 1 — confirm rather than change.
3. **Change nothing else.** In particular do not touch **ADC4** (§0.2), the op amps, or
   PWM Generator 1.
4. **Generate.**
5. **Diff the generated output:**
   - `pwm.c` — the only expected functional change is
     `PG5F1PCI2 = 0x0UL` → `PG5F1PCI2 = 0x40000000UL`
   - `interrupt.c` — expect `AD2CH0IP = 6` and `T1IP = 3`; `AD3CH0IP`, `T2IP`, `CNCIP`
     unchanged at 5, 1, 1
   - Investigate anything else, especially any `adc4.c` change.
6. **Only if `interrupt.c` is correct**, delete `pfc_app.c:285-287` and replace the
   comment above them with a pointer to MCC, noting that T1 > T2 is load-bearing. If
   MCC would not take the timer priorities, keep the overrides and fix the comment
   instead (§2).
7. **Run the §8 verification checklist** before starting Phase 1b.

⚠ Step 6 is the only step that removes code, and it is **gated on step 5**. Everything
else is additive and independently revertible.

---

## 7. Carried into Phase 1b (code) — the OPA1 follower gotcha

Not an MCC change, but it belongs in this document because it is the single most
likely thing to waste bench time.

`AMPxCON1` (DS70005591D §32, p. 1938):

```
Bit 13  UGE    1 = Enables Unity Gain mode
Bit 10  REFEN  1 = Non-inverting input connected to internal device voltage source
               0 = Non-inverting input connected to user pin
```

OPA1 currently has `REFEN = 1` (`opa1.c:71`), routing its (+) input to UREF ← DAC1. **A
unity-gain buffer follows its (+) input.** So `UGE = 1` with `REFEN = 1` makes OPA1
buffer **UREF — the setpoint — not the Vout feedback.** ADC1 would read back the
setpoint, the error signal would be meaningless, and the multiplier would be fed a
constant. On a scope this looks entirely plausible.

**To use OPA1 as a follower, clear `REFEN` to 0** and drive the test signal into **RA4**,
not RA3.

⚠ The datasheet documents `UGE` only as a bit definition — it does **not** publish the
internal topology or state how `UGE` and `REFEN` interact. The above is the only
self-consistent reading, but it is **inference, not a quoted guarantee**, so §8 step 11
treats it as a bench check rather than an assumption.

OPA2 is the working precedent: already unity-gain (`opa2.c:71`) with `REFEN` clear.
OPA3 has `REFEN = 0` already, so `UGE = 1` makes it follow RB5 cleanly — but note this
removes the current amplifier's **inversion**, which the UCC3817 topology depends on, so
loop polarity cannot be judged from follower testing.

---

## 8. Verification

Run after generating, **before** writing Phase 1b code.

> **Steps 1-6 are automated:**
> ```
> bash docs/check-mcc-regen.sh
> ```
> Baselines captured before the change live in `docs/mcc-baseline/`. The script checks
> the PG5 register, all four ADC4 `TRG1SRC` fields, both build-file lists, the app-code
> fixups, the four interrupt priorities, and the T1 > T2 relationship (accounting for a
> code override still winning over MCC). Exits non-zero on any hard failure.
>
> Against the **pre-change** tree it reports `pwm.c identical to baseline`, two `[FAIL]`s
> for the not-yet-set MCC priorities, and three `[WARN]`s for the still-present code
> overrides — **that is the expected starting state**, and `T1=3 > T2=1` should still
> pass. After the work order it should be all-clear.
>
> Steps 7-11 (build and bench) stay manual.

**Generated-output checks**
1. `pwm.c` diff shows **only** `PG5F1PCI2 = 0x40000000UL` as a functional change.
2. `adc4.c:135-141` still shows `TRG1SRC = 1` in all four channels — i.e. the low digit
   of `AD4CH0CON1 = 0x2230001`, `AD4CH1CON1 = 0x4230001`, `AD4CH2CON1 = 0x230001`,
   `AD4CH3CON1 = 0x1230001` (§0.2).
3. `cmp1.c`, `opa1.c`, `uart1.c` unchanged — confirms no collateral edits.
4. `file.cmake` still lists `pfc_app.c`, `pfc_isr.c`, `pfc_trace.c` (§0.3).
5. `nbproject/configurations.xml` — add any new MCC files by hand; MCC will not.
6. **Interrupt priorities (§2).** `interrupt.c` now reads `AD2CH0IP = 6`,
   `AD3CH0IP = 5`, `T1IP = 3`, `T2IP = 1`. Only after confirming that, remove the
   three overrides at `pfc_app.c:285-287` and re-verify the values at run time.

**Build checks**

7. Clean build from VS Code/cmake.
8. **Build once from the MPLAB X IDE** — per §0.3 this has never been done against the
   hand-maintained `nbproject/configurations.xml`, and this is the moment to find out.

**Bench checks (current firmware, before Phase 1b)**

9. Banner, 1 Hz heartbeat on RD0, frequency and dead-time decode all still correct —
   confirms the regeneration changed no behaviour.
10. **PG5 fault path, the actual point of this change.** Trip CMP3 via RA6 and confirm:
    - **all four** pins (RD2/RD3/RD5/RD6) go low
    - both `PG1STATbits.FLT1EVT` **and** `PG5STATbits.FLT1EVT` set
    - ⚠ recovery out of the 5 s cooldown is expected to **fail for PG5 until the
      `PG5F1PCI1bits.SWTERM` code change in Phase 1b**. Seeing the buck leg stay dead
      after the first fault *confirms* the change is needed rather than indicating a
      regression.
11. **OPA1 follower check (§7)**, once the Phase 1b switch exists: with `UGE = 1` and
    `REFEN = 0`, confirm RA2 tracks RA4 across 0–3.3 V. Then set `REFEN = 1` with `UGE`
    still set and confirm RA2 instead parks at the DAC1 setpoint and stops following RA4
    — that positively demonstrates the conflict instead of assuming it.

---

## Phase 1b preview (code, next)

So the MCC work lands in context — not part of this document's scope:

- `PG5F1PCI1bits.SWTERM = 1U` in `PFC_EnterFault()` (§3)
- Per-leg duty in `_AD3CH0Interrupt` (today it writes the same value to `PG1DC` and
  `PG5DC`, `pfc_isr.c:66-67`); watch the **400-cycle ISR budget** at switching frequency
- `pfc_mode_t { BUCK = 1, BUCK_BOOST, BOOST, PFC_MODE_COUNT }` in `pfc_app.h`, with mode
  derived from `g_vavg_raw` in the Timer2 tick and **hysteresis** on the boundaries, or
  line ripple will chatter the legs at 120 Hz
- Per-mode leg parking using the existing `OVRENH`/`OVRENL` + `OVRDAT = 0` pattern
- `PFC_OPAMP_FOLLOWER_MODE` in `pfc_params.h` — named unlike `PFC_DEBUG_MODE` on purpose
- `TRACE_ID_MODE` + `mode_name[]` with its `_Static_assert`, emitted at level 1
- Defensive ADC4 `TRG1SRC` assertion (§0.2)
- **Pre-existing bug worth fixing while here:** `pfc_app.c:557-562` — the `FLT1EVT` check
  in SOFT_START runs *after* the transition to RUNNING with no `break`, so one tick can
  go SOFT_START → RUNNING → FAULT and the trace logs `SOFT_START -> FAULT` with the
  intermediate RUNNING invisible. Every other fault check in RUNNING has its `break`.

⚠ **RA4 is double-booked between phases** — Phase 1b uses it as OPA1's follower input,
Phase 2 wants it as CMP1B for the boost modulator. They cannot coexist, so the follower
rig comes down before the modulator goes in. Verification step 11 also settles the open
`docs/breadboard-plan.md` question of whether RA4 is usable at all.
