# Phase 2 — MCC Configuration for the Comparator-Based Modulator

## Context

Phase 1 is done and committed (`f71021b`, `c42530e`): PG5 has its own CMP3 fault PCI,
interrupt priorities live in MCC, and frequency / dead time / VAVG all read real
hardware. The breadboard has the VAVG RC network, a fixed frequency divider and both
dead-time selects pulled to ground, and the bench session validated them.

Phase 2 adds the **comparator-based modulator** from
`docs/dspic-functional-blockdiagram-Buck-Boost.png`: two comparators fed by DAC slope
ramps that truncate the PWM cycle-by-cycle, plus a third for diode emulation. This
replaces the software ADC3-to-duty path with hardware peak-current-mode control.
It also **moves overcurrent protection off CMP3 onto CMP7** (§1.1): in the new
topology CMP3 has no usable input.

**This document is organised around what MCC actually exposes.** §2 walks the CMP-DAC
driver's *Mode Settings* panel and §3 the *PWM Generator* panel, field by field. §4
lists everything MCC does **not** expose, with the code that replaces it. Per your instruction: no verification
script — manual checks after you generate.

Confirmed decisions:
- **All four comparators in this one MCC session** (CMP1, CMP2, CMP6, CMP7), plus
  retiring CMP3's comparator function.
- **Keep Clock Generator 7 at 400 MHz.** `T_DAC` = 2 / 400 MHz = 5 ns.
- **Set the Transition Mode Time deliberately** (425 ns) rather than inheriting the
  POR default (`TMODTIME = 1`, about 5 ns).

---

## 0. Before you touch MCC

### 0.1 The app-code MCC fixups still apply

Unchanged from Phase 1 — verify they survive regeneration. All in `PFC_App_Init()`:

| Fixup | Why |
|---|---|
| `U1CONbits.RXEN = 0U;` | MCC's UART template hardcodes `RXEN = 1`; no checkbox stops it |
| `PFC_Vref_Set(0U);` | MCC leaves `DAC1DAT = 0xCD00CD` — a live 205-count setpoint on OPA1(+) |
| `CMP3_Calibrate();` | `DACCTRL1` trim is module-wide, so this also calibrates every other DAC. **Do not add `CMPx_Calibrate()` for the new drivers** |
| ADC4 `TRG1SRC` guard | Phase 1b, four writes before the CH0 prime. Deliberate and permanent |

§4 adds the new code-side items for this phase.

Interrupt priorities are MCC-owned as of Phase 1 — confirm `interrupt.c` still reads
`AD2CH0IP = 6`, `AD3CH0IP = 5`, `T1IP = 3`, `T2IP = 1` afterwards.

### 0.2 ⚠ ADC4 is still the sharpest regeneration risk

All four ADC4 channels remain allocated (CH0 = VAVG/RB7, CH1 = freq/RB10,
CH2 = dt1/RB4, CH3 = dt5/RB6). **This step touches no ADC**, so `TRG1SRC` should be
untouched — but check `adc4.c` in the diff anyway. The failure mode is silent: stuck in
`PFC_STATE_STANDBY` with `g_vavg_raw == 0`, no fault, no trace line. The Phase 1b guard
now protects against it at run time, but a reverted generated value is still worth
seeing in the diff.

### 0.3 Build-file divergence

**New `.c` files this time.** Adding CMP2, CMP6 and CMP7 will create
`mcc_generated_files/cmp/src/cmp2.c`, `cmp6.c` and `cmp7.c`. So:

- `file.cmake` — MCC-owned, will pick them up
- `.vscode/*.mplab.json` — glob-based, picks them up implicitly
- **`nbproject/configurations.xml` — MCC does NOT maintain this. Add `cmp2.c`, `cmp6.c`,
  `cmp7.c` and their headers by hand**, or an MPLAB X build links without them and
  `CMP2_Initialize()` / `CMP6_Initialize()` / `CMP7_Initialize()` never run. Losing
  `cmp7.c` is the worst of the three: with no overcurrent comparator, the fault PCI
  never fires. The devlog records this trap three times already (`tmr2.c`, `cmp1.c`,
  `pfc_trace.c`). **Assume it will happen again — this is the fourth.**

### 0.4 Commit first

Commit or stash anything new so the MCC diff reads in isolation.

---

## 1. What this step adds

| Role | Comparator | + input (INPSEL) | − input (INNSEL) | Path to PWM |
|---|---|---|---|---|
| **Boost modulator** | **CMP1** | CMP1B = **RA4** | **DAC1** (ramp) | PSS bit 28 → PG1 Current Limit PCI |
| **Buck modulator** | **CMP2** | CMP2D = **RB8** | **DAC2** (ramp) | PSS bit 29 → PG5 Current Limit PCI |
| **Diode emulation** | **CMP6** | CMP6C = **RA11** | **DAC6** | PPS input **131** → `PCI9R` → Sync PCI (PSS bit 9) |
| **Overcurrent** | **CMP7** | CMP7B = **RB11** | **DAC7** (threshold) | PPS input **132** → `PCI8R` → PG1+PG5 Fault 1 (PSS bit 8) |
| *(retired)* | CMP3 | — | — | Comparator off; module kept as the **DAC3 driver** |

All four + inputs are on pins that are free and already ANSEL-enabled, and none is
remappable (Table 18-2 marks every comparator input `PPS = No`), so these pin choices
are forced by the comparator selection.

**Wiring from the diagram.** Both modulators compare **OPA3's output (RA5)** against
their ramps, but CMP1B is RA4 and CMP2D is RB8. So **jumper RA5 → RA4 and RA5 → RB8**.
Diode emulation (RA11) and overcurrent (RB11) each take the raw current-sense signal
through their own series resistor, not through the OPA3 summing node.

### 1.1 Why overcurrent moves from CMP3 to CMP7

**CMP3 has no usable input in this topology:**

1. **RA6 is OPA3's *inverting* input** (DS70005591D Table 5, pin 16:
   `OA3IN-/…/CMPND/CMP3C/RA6`; RB5 is `OA3IN+`). In the new diagram RB5 is the
   reference and the RC feedback from RA5 returns to RA6. That makes RA6 a
   virtual-ground summing node, held at about the RB5 voltage whatever the current
   is. A comparator there never sees an overcurrent.
2. **CMP3's other inputs are also OPA3 pins.** CMP3A is RA5 (OPA3 output) and CMP3B is
   RB5 (OPA3 +). None of them carries raw current sense.
3. **CMP3 cannot use its own DAC as a threshold.** DAC3 is the current reference
   (multiplier → DAC3), and a comparator reaches only its own DAC.

**Latent Phase 1 issue, found while checking this.** `cmp3.c` writes
`DAC3CMP = 0x30012`. Decoded against §18.3.4, `INNSEL[2:0] = 0b010` = **CMPNC = RA3**,
not "CMPFN" as MCC's comment (and `breadboard-plan.md`) say. RA3 is OPA1(−), the
**Vout feedback node**. So the Phase 1 overcurrent comparator tripped when RA6 crossed
the Vout feedback voltage, not a fixed limit. Any Phase 1 bench result for overcurrent
held only because the levels happened to line up. Don't treat it as validation of the
fault path's threshold.

**Why CMP7B / RB11:**

- RB11 (pin 32) is unclaimed by any ADC channel, is not a debug or programming pin,
  is not aliased to a shared CMPNx node, and has 8x drive.
- `INNSEL = DACx` gives a **real, software-set threshold** on DAC7, which also fixes
  the RA3 problem above.
- **The cost is the PCI remap.** CMP4–CMP8 have no dedicated PSS bit. That adds a
  little latency, acceptable for a fault path. The modulators keep the direct paths
  (CMP1 on bit 28, CMP2 on bit 29), where latency matters.
- **Do not enable DAC Output on DAC7.** It is odd, so it shares DACOUT1 = RA1 with DAC3.

**Fallbacks if RB11 doesn't work out** (all need the same remap; the PPS index changes):

| Option | Pin | PPS index | Catch |
|---|---|---|---|
| CMP5C | RA10 | 130 | RA10 is also the shared CMPNE node; nothing else may select CMPNE |
| CMP8D | RB9 | 133 | none known |
| CMP4A | RB3 | 129 | also PGD1 / SDA1 |
| CMP5A | RA8 | 130 | **avoid**: DACOUT2, reserved for scoping the DAC2 ramp (§2.3) |

CMP6's other inputs (RA0, RA7) are no use; CMP6 is taken for diode emulation.

⚠ **RA4 conflicts with the Phase 1b op-amp follower rig.** `PFC_OPAMP_FOLLOWER_MODE`
currently uses RA4 as OPA1's follower input. They cannot coexist — **take the follower
rig down before wiring CMP1B.** This is also the bench check that finally settles
whether RA4 is usable as a comparator input at all while `REFEN = 1`.

---

## 2. MCC — CMP-DAC drivers

Add **CMP2**, **CMP6** and **CMP7** as new drivers (generating `cmp2/6/7.c` and `.h`).
CMP1 and CMP3 already exist. That makes five CMP-DAC drivers, and **every one of them
needs the Mode Settings below**, including CMP3, which isn't otherwise changing much.

### 2.1 Mode Settings panel — all five drivers

| MCC field | Register | CMP1 (boost) | CMP2 (buck) | CMP3 (DAC3 ref) | CMP6 (diode em.) | CMP7 (overcurrent) |
|---|---|---|---|---|---|---|
| **DAC Mode** | `SLOPEN` / `HME` / `TWME` | **Slope-Mode** | **Slope-Mode** | leave as is (plain DAC) | **plain DAC** (not slope) | **plain DAC** (not slope) |
| **DAC Output Enable** | `DACOEN` | **off** | **on** (§2.3) | leave as is | **off** | **off** |
| **DACDATAH** | `DACDAT` (ramp start / static level) | **0xA7E** (2686) | **0xA7E** (2686) | leave (code writes it) | **0x800** (2048) placeholder | **0xDAC** (3500) placeholder |
| **DACDATAL** | `DACLOW` (ramp end) | **0x26C** (620) | **0x26C** (620) | leave | unused | unused |
| **SLPDAT** | `SLPDAT` (12.4 format) | **0x18** (24) — 100 kHz only, code overwrites (§4.2) | **0x18** (24) — same | — | — | — |
| **Requested Steady State Time (ns)** | `DACCTRL2.SSTIME` | **690** | **690** | **690** | **690** | **690** |
| **Requested Transition Mode Time (ns)** | `DACCTRL2.TMODTIME` | **425** | **425** | **425** | **425** | **425** |
| **Slope Direction** | `PSE` | **Negative** | **Negative** | — | — | — |
| **Start Signal** | `SLPSTRT` | **PWM1 DAC Trigger** | **PWM5 DAC Trigger** | — | — | — |
| **Stop Signal A** | `SLPSTOPA` | **RPV 14** | **RPV 15** | — | — | — |
| **Stop Signal B** | `SLPSTOPB` | **N/A / none** (see below) | **N/A / none** | — | — | — |

Notes on each field:

- **DACDATAH / DACDATAL range.** MCC clamps both to `0xCD`–`0xF32` (205–3890), the
  DAC's specified proportional range. 620 and 2686 are inside it. The ramp endpoints
  are **bench placeholders** tied to the present multiplier scaling
  (`PFC_MULT_SCALE_SHIFT = 10`, DAC3 peak ≈ 2686 with the 620-count A1 offset floor).
  The next code step writes `DACDAT` from the multiplier at run time. The MCC value only
  matters until then.
- **CMP6 / CMP7 levels.** These assume the raw sense signal on RA11 and RB11 uses the
  same mid-rail level shift as the OPA3 input (`breadboard-plan.md` §3.4: 0 A ≈ 1.65 V
  ≈ 2048 counts). Then diode emulation's zero-crossing threshold sits near 0x800, and a
  high 3500-count overcurrent limit won't nuisance-trip on first power-up. Both get
  their own parameters in code once the sense gain is real. ⚠ **It's unknown whether
  the A1 DAC offset erratum (the 620-count offset carried for DAC3) also applies to
  DAC6/DAC7.**
- **SLPDAT.** 24 is right only at **100 kHz**:
  `(2686 − 620) × 16 / (7 µs / 5 ns) = 23.6`. Equation 18-4,
  `SLPDAT = (DACDAT − DACLOW) × 16 / (T_SLOPE / T_DAC)`, reproduces the datasheet's own
  example (`(2703−1113)×16/((4µs−1.5µs)/4ns) = 40.7 → 41`). The frequency is
  **run-time selectable from 25 to 500 kHz**, so an MCC constant can't be right in
  general. Code recomputes it (§4.2). Enter 24 so the generated value is at least
  sane.
- **Steady State / Transition Mode Time** both live in the single module-wide
  `DACCTRL2`. MCC's "*Ensure same … across all CMP-DAC drivers*" warning means **each
  driver's `_Initialize()` writes the whole register**, and the last one to run wins.
  After generation the init order is CMP1, CMP2, CMP3, CMP6, CMP7, so **a default left
  in CMP7 or CMP3 silently undoes the other four**. At 5 ns per count: 690 ns → `SSTIME`
  = 138, 425 ns → `TMODTIME` = 85. MCC's "Calculated" fields should echo 690 and 425
  exactly. The datasheet requires `SSTIME > TMODTIME`: 138 > 85.
- **Start Signal "PWMx DAC Trigger"** is a *pulse the PWM generator must be told to
  produce*. It comes from the generator's `PGxTRIGD` / `PGxTRIGE` compare events, gated
  by `PGxEVT1.DACTREN1/2`. **Both are 0 in the current `pwm.c`, so selecting this in
  the CMP driver alone gives a ramp that never starts.** The PWM Generator panel
  exposes both (Trigger D Compare + the DAC1 row of Trigger Enable Settings, §3.1).
- **Stop Signal A = PWMxL, via RPV.** The slope selectors offer RPV 14 and RPV 15 as
  their only virtual-pin choices, and both ramps need a stop. Datasheet Example 18-4
  spends both on one DAC (A = PWM1L on RPV14, B = CMP1 on RPV15), which leaves nothing
  for DAC2. Instead give each ramp one RPV, driven by **its own generator's low-side
  output**:
  - DAC1 Stop A = **RPV14 ← PWM1L**
  - DAC2 Stop A = **RPV15 ← PWM5L**

  PWMxL rising is the moment PWMxH turns off, which happens on **both** ways a cycle
  ends: comparator trip (`CLDAT = 0b01` forces H = 0, L = 1) and normal end of duty.
  So one stop covers the trip and the backstop, and Stop B isn't needed. The cost is
  that the ramp stops one dead time after the trip instead of at the trip. That doesn't
  matter, because the Current Limit PCI is latched by then.
  **MCC has no field that says what drives RPV14/15. That's PPS, and it's in §4.1.**
- **Stop Signal B.** Pick "N/A" / "None" if MCC offers it. If it insists on a source,
  set Stop B to the same RPV as Stop A. The two stops are OR'd, so a duplicate is
  harmless.
- **Encoding.** The PDF text layer of Tables 18-3/4/5 is mangled (Example 18-4 writes
  `SLPSTOPA = 0b1101` for "RPV14" while the extracted table reads 14). MCC's dropdown
  names avoid the problem, but **check what it generates** (§7, check 2).

⚠ **About the screenshot you configured.** If that panel (Slope-Mode, **PWM1** DAC
Trigger, **DAC Output Enable on**) is CMP1, turn DAC Output Enable **off**. DAC1 is
odd and would drive DACOUT1 = RA1, which DAC3 already owns. Output enable belongs on
CMP2 only.

### 2.2 Comparator settings (the input / hysteresis panel)

Field names on this panel aren't captured here. Match them to these register values:

| Setting | CMP1 | CMP2 | CMP3 | CMP6 | CMP7 |
|---|---|---|---|---|---|
| Positive input (`INPSEL`) | **CMP1B** (RA4) | **CMP2D** (RB8) | leave CMP3C (unused) | **CMP6C** (RA11) | **CMP7B** (RB11) |
| Negative input (`INNSEL`) | **DAC1** | **DAC2** | **DAC3** (was CMPNC = RA3, §1.1) | **DAC6** | **DAC7** |
| Hysteresis (`HYSSEL`) | **45 mV** | **45 mV** | leave | **45 mV** | **45 mV** |
| Blanking (`CBE`) | **off** to start | **off** to start | leave | **off** | **off** |
| Module enable (`DACEN`) | on | on | on | on | on |

- `INNSEL = DACx` is the only choice that reaches the comparator's own DAC, which
  matches the diagram (ramp or threshold on the inverting input).
- **45 mV is `HYSSEL = 0b11`.** `0b10` is 30 mV (§18.3.4; `DAC3CMP = 0x30012`
  confirms bits 17:16 = `11` for CMP3 today).
- **`CBE` is a blanking enable, not an output enable.** `1` gates the output off during
  the DAC's recovery transition after a slope completes. `0` leaves it always active.
  CMP3 trips the Fault PCI today with `CBE = 0`. `DACEN` turns on the DAC and its
  comparator together. Never blank CMP6/CMP7. On CMP1/CMP2, try `CBE = 1` (with the
  `TMCB` blanking time) only if the comparator chatters as the DAC snaps back from
  `DACLOW` to `DACDAT`. The PWM LEB (§4.5) blanks the switching edge, not this.
- **CMP1 today has `DAC1CMP = 0x0`**: `INPSEL` = CMP1A (RA2, OPA1's output). Changing
  it to CMP1B is the step that matters.

### 2.3 DAC2 on RA8 — the observability escape hatch

The A1 errata means DAC3 has no usable pin, which is why the current reference is
unobservable. **DAC2 is even, so it routes to DACOUT2 = RA8**, which is free. Turning
on DAC Output Enable for CMP2 is additive: a DAC can drive its pin and its comparator
at once (§18.4.2, and Example 18-4 does exactly that). This makes the buck ramp
directly scopeable.

Only one DAC per output buffer: odd DACs (1,3,5,7) → DACOUT1 = RA1, even (2,4,6,8) →
DACOUT2 = RA8. **Do not also enable it on DAC6.** Both are even and would combine on RA8.

---

## 3. MCC — PWM Generator panel (PG1 and PG5)

The PWM Generator panel exposes **only the Fault PCI source, trigger compares and
trigger enables** among the things this phase needs. **Current Limit PCI, LEB,
`CLDAT`, Sync PCI and `TRGMOD` are not in the panel. They're code, §4.4–§4.6.** That's
consistent with today's `pwm.c`, where `PGxCLPCI*`, `PGxLEB` and `PGxSPCI*` are
all `0x0`.

### 3.1 Fields to change

| MCC field | Register | PG1 (boost) | PG5 (buck) | Now |
|---|---|---|---|---|
| **Fault Input Source 1** | `PGxF1PCI2` (`PSS`) | **`0x100`** | **`0x100`** | `0x40000000` (Bit 30: CMP3 Output) |
| **Fault Input Polarity 1** | `PGxF1PCI1.PPS` | Active-high (keep) | Active-high (keep) | Active-high |
| **Trigger D Compare** | `PGxTRIGD` | **`0x640`** | **`0x640`** | `0x0` |
| **Trigger Enable Settings → DAC1 row, Trigger D** | `PGxEVT1.DACTREN1` | **☑** | **☑** | ☐ |
| **Trigger Enable Settings → DAC1 row, Trigger E** | `PGxEVT1.DACTREN2` | ☐ (keep) | ☐ (keep) | ☐ |

- **Fault Input Source 1 = `0x100`** is bit 8, "RPn Input PCI8R". After you type it,
  the "Fault Input Sources Selected" box should name PCI8R instead of "Bit 30: CMP3
  Output". The CMP7 → PCI8 routing itself is PPS (§4.1). Until it exists, this fault
  input watches nothing.
- **Fault Input Polarity 1 stays Active-high.** CMP7's output goes high when RB11
  exceeds the DAC7 threshold, the same sense CMP3 had.
- **Trigger D Compare = `0x640`** is `100 << 4`: 100 PWM clocks = **250 ns** after start
  of cycle. The field takes the raw register value, including the four fractional
  bits, which is why its limit is `0xFFFF0`. The ramp starts as LEB (§4.5) ends, so
  blanking and ramp don't overlap. It's a fixed offset, independent of the run-time
  frequency, so it can live in MCC.
- **The "DAC1" row is the generator's own DAC trigger output, not DAC module 1.**
  Ticking Trigger D there is what makes "PWM1 DAC Trigger" (on PG1) and "PWM5 DAC
  Trigger" (on PG5) exist for the CMP-DAC Start Signal (§2.1). Leave Trigger E off:
  TRIGD and TRIGE are OR'd into one output, so ticking both gives two start pulses per
  cycle.
- Expected generated words: `PG1EVT1` `0x80001` → **`0x84001`**, `PG5EVT1` `0x80000` →
  **`0x84000`** (`DACTREN1` is bit 14).

### 3.2 Fields to leave alone

| MCC field | Value | Why |
|---|---|---|
| Use Generator / Use Master Period | on / on | PG1 and PG5 share `MPER`; code sets the period from the frequency select |
| Enable PWM during Initialization | **off** | Must stay off: every §4 item has to land **before** the code turns the generators on |
| Duty Cycle, Phase, Dead Time Low/High | 0 | Code sets duty and dead time at run time from the dead-time selects |
| Master Update Enable (MSTEN) | on (PG1) | PG1 broadcasts updates to PG5 |
| Data Update Settings / Update Trigger | SOC / Duty Cycle | unchanged |
| PWM-L/H Override, Polarity | disabled / Active-high | unchanged |
| Fault Input Source 2 / Polarity 2 | `0x0` | Fault 2 unused |
| Start of Cycle Trigger | Self-trigger (PG1); PG1 trigger output (PG5) | PG5 follows PG1 |
| Trigger Output Selection | EOC event | drives PG5's start of cycle |
| Trigger A Compare + ADC1 row, Trigger A | `0x0`, ☑ | Code writes `PG1TRIGA` = 50 % of period at run time for the ADC |
| Trigger B/C/E/F Compare, ADC2 row | 0 / ☐ | unused |

---

## 4. Not exposed by MCC — do these in code

Everything here goes in `PFC_App_Init()`, **after the MCC `_Initialize()` calls and
before the generators are turned on** (`PG1CONbits.ON` / `PG5CONbits.ON`). Done any
later, the bridge switches with no overcurrent protection, no cycle-by-cycle limit and
ramps that never stop. Items marked *conditional* are only needed if MCC turns out not
to expose them. Check Pin Manager first, and don't duplicate what MCC generates.

Suggested home: one new `static void PFC_Phase2_HwInit(void)` called just before the
PWM enable, so every hand-written register for this phase is in one place.

### 4.1 PPS: virtual pins and PCI inputs *(conditional — check Pin Manager first)*

MCC already writes PPS in `pins.c` (`RPINR13bits.U1RXR` for the UART) and locks it
afterwards, so a hand-written block must unlock first:

```c
PINS_PPSUnlock();
RPOR35bits.RP143R = 2U;    // PWM1L -> RPV14 -> DAC1 Stop Signal A (Table 11-21: PWM1L = 2)
RPOR35bits.RP144R = 10U;   // PWM5L -> RPV15 -> DAC2 Stop Signal A (PWM5L = 10)
RPINR8bits.PCI8R  = 132U;  // CMP7  -> PCI8  -> PG1/PG5 Fault 1 (Table 11-19: CMP7 = 132)
RPINR8bits.PCI9R  = 131U;  // CMP6  -> PCI9  -> Sync PCI        (CMP6 = 131)
PINS_PPSLock();
```

The bitfield names are confirmed in `p33AK512MPS506.h` (DFP 1.2.135). If Pin Manager
does list RPV14/RPV15 or PCI8/PCI9 as assignable, use it and drop the matching line.
**The RPV lines are the likeliest to be missing**: virtual pins have no package pin to
click on in the pin grid.

### 4.2 SLPDAT per selected frequency *(always — MCC can't do this)*

The ramp must end at least `T_SS` (690 ns) before the next cycle, or the DAC can't
settle back to `DACDAT`. With the frequency selectable from 25 to 500 kHz, a fixed 7 µs
ramp is impossible above about 120 kHz. Compute SLPDAT from the period right after
`MPER` is set (`pfc_app.c`, after `MPER = period_reg …`):

```
slope_pwm  = period_int − TRIGD_counts − SS_counts − margin
           = period_int − 100          − 276       − 40        (PWM counts, 2.5 ns each)
SLPDAT     = ceil( (DACDAT − DACLOW) × 16 × 2 / slope_pwm )    (×2: one T_DAC = 2 PWM counts)
```

| Freq | `period_int` | Ramp length | SLPDAT (2686→620) |
|---|---|---|---|
| 25 kHz | 15999 | 39.0 µs | 5 |
| 100 kHz | 3999 | 8.96 µs | 19 |
| 500 kHz | 799 | 0.96 µs | 173 |

- **Round up.** A slightly steep ramp reaches `DACLOW` a little early, which is the safe
  side. A shallow one runs into the next cycle. At 25 kHz the 12.4 resolution is coarse
  (5 vs 4.24 exact), so the ramp ends about 6 µs early there.
- Write `DAC1SLPDAT` and `DAC2SLPDAT` only while `DACxCONbits.UPDATE == 0`. The
  generated `UPDTRG` = "any write sets UPDATE immediately", so a write applies at once.
- Once the next step writes `DACDAT` from the multiplier every cycle, SLPDAT depends on
  `DACDAT − DACLOW` and must be recomputed with it, or held constant by moving
  `DACLOW` with `DACDAT`. That's a design choice for the next step, flagged here.

### 4.3 PWM DAC trigger *(not needed — the panel exposes it, §3.1)*

Kept only as a cross-check: if the generated `PGxTRIGD` / `PGxEVT1` don't match §3.1,
the equivalent is `PGxTRIGD = 100UL << 4;` and `PGxEVT1bits.DACTREN1 = 1U;`. Without
it the ramps never start, the comparators see a flat `DACDAT`, and they act as fixed
peak-current limits. That looks almost right on a scope, which is what makes it easy
to miss.

### 4.4 Current Limit PCI + `CLDAT` *(always — not in the panel)*

Per datasheet §15.8.4 / Example 15-6. **This is the modulator.** Without it the
comparators trip and nothing happens to the PWM.

```c
// PG1 <- CMP1 (boost), PG5 <- CMP2 (buck): cycle-by-cycle truncation
PG1CLPCI2 = 1UL << 28;            // PSS bit 28: Comparator 1 output
PG5CLPCI2 = 1UL << 29;            // PSS bit 29: Comparator 2 output

PG1CLPCI1bits.ACP      = 0b011U;  // Latched acceptance
PG1CLPCI1bits.AQSS     = 0b010U;  // Qualifier: LEB active ...
PG1CLPCI1bits.AQPS     = 1U;      // ... inverted -> accept only after LEB expires
PG1CLPCI1bits.TERM     = 0b001U;  // Auto-terminate when CMP returns inactive
PG1CLPCI1bits.TSYNCDIS = 0U;      // ... but only at EOC -> one truncation per cycle
PG1CLPCI1bits.PSYNC    = 0U;      // Not EOC-synced: a trip truncates immediately
PG1CLPCI1bits.TQSS     = 0b000U;  // No termination qualifier
// same six lines for PG5CLPCI1bits

PG1IOCON2bits.CLDAT = 0b01U;      // On CL event: PWM1H = 0, PWM1L = 1
PG5IOCON2bits.CLDAT = 0b01U;      // On CL event: PWM5H = 0, PWM5L = 1
```

| Register | Expected after this | Decode |
|---|---|---|
| `PG1CLPCI2` / `PG5CLPCI2` | `0x10000000` / `0x20000000` | CMP1 / CMP2 |
| `PG1CLPCI1` / `PG5CLPCI1` | **`0x03001A00`** | ACP 26:24 = 011, TERM 14:12 = 001, AQPS 11 = 1, AQSS 10:8 = 010 |
| `PG1IOCON2` / `PG5IOCON2` | `0x800` → **`0x810`** | `CLDAT` bits 5:4 = 01; `OSYNC` (0x800) unchanged |

- `CLDAT = 0b01` is also what makes **PWMxL a valid slope stop** (§2.1): a trip drives L
  high, the same edge a normal end of duty produces.
- `CLMOD` (IOCON2) stays 0.
- This must run **after `PWM_Initialize()`**, which writes all of these registers back
  to `0x0` / `0x800`.

### 4.5 Leading-edge blanking *(always — not in the panel)*

```c
// PHR = 1 (bit 27): PWMxH rising edge starts the LEB counter
// LEB = 100 PWM clocks (bits 19:4)   -> 250 ns at 400 MHz
PG1LEB = (1UL << 27) | (100UL << 4);   // 0x08000640
PG5LEB = (1UL << 27) | (100UL << 4);
```

⚠ **Don't copy Example 15-6 literally.** It does `PG1LEBbits.PHR = 1;` and then
`PG1LEB = 100 << 4;`, and the whole-register write **clears `PHR` again**, leaving the
LEB counter with no trigger. Write the register in one go as above, or set
`PG1LEBbits.LEB = 100U;` and `PG1LEBbits.PHR = 1U;` as two bitfield writes. (Example
15-7's `PG1LEBbits.LEB = (80 << 4)` makes the opposite mistake and blanks 16 times
longer than intended.) The datasheet calls `100 << 4` "500 nS" because it assumes a
200 MHz PWM clock; here it's 250 ns. Tune it on the bench to cover the turn-on spike.

### 4.6 Sync PCI — diode emulation *(always — not in the panel; ship it gated off)*

There **is** a worked example: **Example 15-7, "External Period Reset Mode"** (§15.8.5).
An earlier revision of this document said there wasn't. Per that example, CMP6's output
restarts the PWM cycle once the inductor current returns to zero, qualified so it can
only happen during the off time. Adapted to this part:

```c
#define PFC_DIODE_EMULATION_ENABLE  0   // pfc_params.h: leave 0 until §7 checks 14-18 pass

#if PFC_DIODE_EMULATION_ENABLE
PG1EVT1bits.PWMPCI     = 0b000U;  // "PCI Source #1" = PWM1 output (MCC already sets PWM1)
PG1SPCI2               = 1UL << 9;// PSS bit 9: RPn Input PCI9R (CMP6 via PPS, §4.1)
PG1SPCI1bits.PPS       = 1U;      // Invert: active when current falls BELOW the DAC6 threshold
PG1SPCI1bits.ACP       = 0b011U;  // Latched
PG1SPCI1bits.AQSS      = 0b100U;  // Qualifier: PCI Source #1 (PWM1H) ...
PG1SPCI1bits.AQPS      = 1U;      // ... inverted -> only during PWM1H off time
PG1SPCI1bits.TERM      = 0b001U;  // Auto-terminate
PG1SPCI1bits.TSYNCDIS  = 1U;      // Terminate immediately (ready for next cycle)
PG1SPCI1bits.PSYNC     = 0U;      // Act immediately
PG1SPCI1bits.TQSS      = 0b000U;
PG1CONbits.TRGMOD      = 1U;      // Re-triggerable: a sync PCI event restarts the cycle
#endif
```

- **Example 15-7's `PG1SPCI2 = 0b11011` is not valid on this part.** It's a holdover
  from a different PSS encoding. On dsPIC33AK the source is a one-hot bit (Table 15-4),
  so CMP6 via PCI9R is `1 << 9`.
- `SOCS` is already "Self-trigger" on PG1, which per the example means "local EOC OR'd
  with PCI sync". Nothing to change there. `TRGMOD` is "Single Trigger" today and isn't
  in the panel.
- **`PPS = 1` assumes** CMP6 goes high while current is above the near-zero DAC6
  threshold and low when it drops below. Flip it if the bench shows the opposite.
- ⚠ **Open design question, why it ships gated off.** The diagram routes CMP6 to both
  PG1 and PG5 (blue lines to Boost L and Buck L). PG1 and PG5 share the master period,
  and PG5 starts its cycle from PG1's trigger output. Restarting PG1's cycle early will
  drag PG5 with it, and whether PG1's trigger output fires on a re-trigger isn't stated.
  Which generator does the period reset, in which mode, belongs to the mode-selection
  step. Bring up the modulators first with this compiled out.

### 4.7 Comment and parameter fixes *(next code step, not blocking generation)*

The app code assumes **DAC3 is CMP3's trip threshold**, which §1.1 shows was never true:

- `pfc_params.h` (`DAC3_A1_ERRATA_OFFSET` block: "DAC3 also sets CMP3's trip
  threshold … INNSEL = CMPFN"). That consequence is void; the offset never touched
  overcurrent.
- `pfc_isr.c` `_AD2CH0Interrupt()`: the stopped-branch reasoning ("DAC3 doubles as
  CMP3's threshold, a floor of 0 is the most sensitive trip setting") is void. The
  `DAC3DAT = 0` write is still right for zero demand.
- `pfc_app.c` fault-PCI comment ("Fault-1 PCI fed from CMP3") — now CMP7 via PCI8.
- Give the CMP7 overcurrent threshold and the CMP6 diode-emulation threshold their own
  parameters in `pfc_params.h`, independent of the current reference.

---

## 5. Deliberately NOT changed

| Item | Why |
|---|---|
| Any ADC channel | §0.2 — all four ADC4 channels allocated, no reason to touch them |
| Clock tree | Keeping CLKGEN7 at 400 MHz |
| CMP3 **DAC side** | Still the current reference and the `DACCTRL1` trim. Only `INNSEL`, the shared timing fields and its fault use change |
| Fault 1 PCI **acceptance logic** (`F1PCI1`) | Only the source (Fault Input Source 1) moves (§3.1) |
| Interrupt priorities | MCC-owned as of Phase 1 — confirm, do not change |
| Op-amp settings | Code-side (`AMPxCON1bits.UGE`), not MCC |
| DAC Output Enable on DAC1 / DAC6 / DAC7 | DAC1 and DAC7 are odd → RA1 (DAC3's); DAC6 is even and would collide with DAC2 on RA8 |

---

## 6. Step-by-step

1. **Commit or stash** the working tree (§0.4).
2. **Back up the generated files you will diff**: `pwm_hs/src/pwm.c`,
   `cmp/src/cmp1.c`, `cmp/src/cmp3.c`, `system/src/pins.c`, `system/src/interrupt.c`,
   `adc/src/adc4.c`.
3. **Open MCC**, make every change below in one session:
   - Add the **CMP2**, **CMP6** and **CMP7** drivers.
   - **Mode Settings** on all five drivers per the §2.1 table, including
     **690 / 425 ns on every one**.
   - **Comparator settings** per §2.2, including CMP3 `INNSEL` → DAC3.
   - **PWM Generator panel, PG1 and PG5** (§3.1): Fault Input Source 1 = `0x100`,
     Trigger D Compare = `0x640`, DAC1 row Trigger D ☑. Enable PWM during
     Initialization stays **off**.
   - **Pin Manager**: assign RPV14 ← PWM1L, RPV15 ← PWM5L, PCI8 ← CMP7, PCI9 ← CMP6 if
     it offers them. Note which ones it doesn't.
4. **Do not touch** ADC4, the clock tree, the Fault 1 acceptance logic, or the
   interrupt table.
5. **Generate.**
6. **Hand-add `cmp2.c`, `cmp6.c`, `cmp7.c` and their headers to
   `nbproject/configurations.xml`** (§0.3). MCC will not.
7. **Code**, in one `PFC_Phase2_HwInit()` before the PWM enable: the §4.1 PPS lines
   MCC didn't generate, §4.2 SLPDAT, §4.4 Current Limit PCI + `CLDAT`, §4.5 LEB, and
   §4.6 Sync PCI behind `PFC_DIODE_EMULATION_ENABLE = 0`.
8. Work through §7.

---

## 7. Manual checks after generating

No script — read these in the diff and on the bench.

**In the generated output**

1. **Comparator words.** `cmp2.c`, `cmp6.c` and `cmp7.c` exist. Decode each `DACxCMP`
   rather than trusting the MCC comment (on CMP3 it said "CMPFN" while the word selected
   CMPNC). Layout (§18.3.4): `INNSEL` = bits 2:0, `INPSEL` = 5:3, `CBE` = 10,
   `HYSSEL` = 17:16. Expected with 45 mV and `CBE = 0`:

   | Driver | `INPSEL` | `INNSEL` | Expected `DACxCMP` |
   |---|---|---|---|
   | CMP1 | CMP1B `001` | DAC1 `000` | `0x30008` |
   | CMP2 | CMP2D `011` | DAC2 `000` | `0x30018` |
   | CMP3 | CMP3C `010` | DAC3 `000` | `0x30010` |
   | CMP6 | CMP6C `010` | DAC6 `000` | `0x30010` |
   | CMP7 | CMP7B `001` | DAC7 `000` | `0x30008` |

2. **Slope words.** `DAC1SLPCON` / `DAC2SLPCON` are no longer `0x0`: `SLOPEN = 1`,
   `PSE = 0`, and `SLPSTRT` / `SLPSTOPA` decode to PWM1 / RPV14 and PWM5 / RPV15. Check
   the encodings against the **rendered** PDF pages 1398-1399, not the text layer (§2.1).
   `DAC1DAT` / `DAC2DAT` = `0x0A7E026C`, `DACxSLPDAT` = `0x18`.
3. **`DACCTRL2` is `0x008A0055` in every `cmpN.c`** (`SSTIME = 138`, `TMODTIME = 85`).
   Grep all five files. One stray `0x8A0001` undoes the rest, depending on init order.
4. **DAC output enable** (`DACxCON` bit 8) set on DAC2 only. DAC3 keeps its current
   setting; DAC1/6/7 clear.
5. **`pwm.c` still has `PGxCLPCI*`, `PGxLEB`, `PGxSPCI*` = `0x0` and `PGxIOCON2` =
   `0x800`.** That's expected: the panel doesn't expose them, and §4.4–§4.6 overwrite
   them in code. If MCC *did* generate non-zero values, the panel exposes more than
   the screenshots showed. Then drop the matching code rather than writing twice.
6. `Enable PWM during Initialization` still off: `PG1CON` / `PG5CON` bit 15 (`ON`)
   clear in `pwm.c`.
7. `PG1TRIGD` / `PG5TRIGD` = `0x640`, and `PG1EVT1` = `0x84001`, `PG5EVT1` = `0x84000`.
   If not, re-check the §3.1 panel fields (§4.3 has the code equivalent).
8. **PPS.** Either `pins.c` contains the RPV14/RPV15/PCI8R/PCI9R assignments, or the
   §4.1 block is in `PFC_App_Init()`. Exactly one of the two for each line.
9. **Fault path moved:** `PG1F1PCI2` and `PG5F1PCI2` both **`0x00000100`**;
   `PG1F1PCI1` / `PG5F1PCI1` still `0x0`.
10. **Unchanged:** `adc4.c` (all four `TRG1SRC` still 1), `interrupt.c` priorities still
    6/5/3/1.
11. `file.cmake` lists `cmp2.c` / `cmp6.c` / `cmp7.c` alongside the app files, and
    `system.c` calls all five `CMPx_Initialize()`.

**Code-written registers — read back in the debugger** (breakpoint just before
`PG1CONbits.ON = 1`)

| Register | Expected |
|---|---|
| `PG1CLPCI2` / `PG5CLPCI2` | `0x10000000` / `0x20000000` |
| `PG1CLPCI1` / `PG5CLPCI1` | `0x03001A00` |
| `PG1IOCON2` / `PG5IOCON2` | `0x810` |
| `PG1LEB` / `PG5LEB` | `0x08000640` — if `0x640`, `PHR` got clobbered (§4.5) |
| `DAC1SLPDAT` / `DAC2SLPDAT` | the §4.2 value for the selected frequency (19 at 100 kHz), not MCC's `0x18` |
| `RPOR35` | `RP143R = 2`, `RP144R = 10` |
| `RPINR8` | `PCI8R = 132` (`0x84`), `PCI9R = 131` (`0x83`) |
| `PG1SPCI2` | `0x0` while `PFC_DIODE_EMULATION_ENABLE = 0`; `0x200` once enabled |

**Build**

12. Clean build from VS Code/cmake. Note the pre-existing `config_bits.c` DFP mismatch
    (MCC wants v1.3.185; 1.0.81 / 1.2.135 / 1.7.283 are installed) — unrelated to this
    change, but it is why a command-line link currently fails.
13. Build once from the MPLAB X IDE to exercise the hand-edited `nbproject` list. Still
    never done — and this step adds three files that depend on it.

**Bench — ramps first, modulation second**

14. **Scope DAC2's ramp on RA8.** Expect a sawtooth at the PWM rate, flat at ~2.16 V
    (2686), starting down 250 ns into the cycle, stopping when PWM5L rises, and back at
    the top before the next cycle. **If it's flat, there's no start pulse**: check
    §3.1 (`DACTREN1`, `TRIGD`) before anything else. **If it ramps all the way to
    ~0.50 V (620) every cycle regardless of duty, Stop A isn't arriving**: check the
    RPV15 ← PWM5L assignment (§4.1).
15. **Ramp ends before the next cycle** at the frequency actually selected: at least
    690 ns of flat `DACDAT` before each new ramp. If not, the §4.2 SLPDAT computation
    isn't running or used the wrong period.
16. **Comparator trip truncates the cycle.** Drive the sense input across the ramp and
    confirm PWM1H/PWM5H shorten. Watch for the LEB window masking the turn-on edge.
17. **Regression:** boot banner, 1 Hz heartbeat, frequency and dead-time decode, and
    the telemetry line all still behave as they did after Phase 1b.
18. **CMP7 overcurrent works.** Drive RB11 above the `DAC7DAT` threshold and confirm
    all four PWM pins go low and both `FLT1EVT` bits set. Then confirm the **old path
    is dead**: driving RA6 or RA3 alone must *not* trip. If nothing trips on RB11,
    check `PCI8R = 132` first, then `DAC7CMP`. Since the Phase 1 threshold was RA3
    rather than a DAC (§1.1), this is the **first real test of the overcurrent
    threshold**.

**Known-unknowns, expected rather than alarming**

- **RA4 / CMP1B** may not work while OPA1 has `REFEN = 1` — undocumented interaction
  (§1). Fallbacks, all needing a `PCInR` remap: CMP5C/RA10, CMP8D/RB9, CMP4A/RB3,
  CMP5A/RA8 (conflicts with DACOUT2). CMP7B/RB11 is now the overcurrent input, so the
  boost modulator and overcurrent must not take the same fallback.
- **Whether a slope stop is edge- or level-sensitive** isn't stated. In a mode where a
  leg is parked with PWMxL held high, that leg's ramp may never restart. That's harmless
  while its comparator is unused in that mode, but check it when mode switching lands.
- **DAC6/DAC7 A1 offset** — unknown whether the DAC3 bottom-of-range erratum applies.
  It only matters once those thresholds are set low.
- **Diode emulation will need iteration** (§4.6). Example 15-7 exists but targets a
  different PSS encoding, and the PG1 → PG5 sync interaction is unresolved.
- **Ramp endpoints are placeholders** tied to the current multiplier scaling.

---

## Next step (code, after this generates clean)

- Remove the software ADC3→duty path from `_AD3CH0Interrupt`, or gate it, now that
  hardware sets duty. **The 400-cycle budget note on that ISR stops mattering** if the
  modulator takes over.
- Write `DACxDAT` / `DACxLOW` from the multiplier instead of `DAC3DAT`, so the ramp's
  start point is the current reference — and keep SLPDAT consistent with it (§4.2).
- Mode selection (`pfc_mode_t`, hysteresis, per-mode leg parking) and `TRACE_ID_MODE`.
- Revisit the **DAC3 A1 errata offset** — if the modulator moves the current reference
  onto DAC1/DAC2, the offset needs to move with it or be reconsidered.
- Take down the **op-amp follower rig** before wiring RA4 (§1).
- The §4.7 comment and parameter fixes.
