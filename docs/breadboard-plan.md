# Breadboard Bring-Up Plan — Curiosity Nano PFC Proof of Concept

Target: dsPIC33AK512MPS506 Curiosity Nano (DS70005634). **Signal level only — no
power stage, no HV, no switching node.**
Goal: exercise the UCC3817-equivalent control path with signals from an
Analog Discovery 2 (AD2) and resistor networks, with PWM observed on a scope
rather than driving a MOSFET.

Sources: `docs/dspic-functional-blockdiagram-Buck-Boost.png` (topology),
`docs-not-tracked/PFCBB_Controller_CurrentSense.docx`, MCC generated config under
`dspic33A-pfc-controller.X/mcc_generated_files/` (pins), family data sheet
DS70005591D, UCC3817 datasheet (SLUS395) Figures 11-12.

> **Revision 2026-12-16.** Updated for the four-switch buck-boost architecture
> and its comparator-based modulator. Three corrections to the first revision are
> marked **[CORRECTED]** below — most importantly §0.3, which previously claimed
> the PWM fault PCI was inert. It is not.

---

## 0. Read this first — four blocking facts

### 0.1 Use the Buck-Boost diagram for topology, MCC for pins

The new diagram changes the power topology to a **four-switch buck-boost** with
three mode states (Buck = 1, Buck-Boost = 2, Boost = 3) and replaces the
ADC-to-duty software path with a **comparator-based modulator** fed by DAC ramps.

Neither diagram is authoritative for pin numbers. The OPAs and comparators on
this part are **fixed-function** — inputs and outputs are hard-wired to specific
package pins, with no remap (Table 18-2 lists `PPS = No` for every comparator
input). The pin assignment is not a choice; it falls out of which peripheral is
used. From DS70005591D Table 5 (64-pin VQFN/TQFP, MPS506):

| Signal | Pin | Also carries |
|---|---|---|
| OA1OUT | RA2 | AD1AN0, CMP1A |
| OA1IN- | RA3 | AD1AN2, CMP1C, **CMPNC** |
| OA1IN+ | RA4 | AD1AN1, CMP1B |
| OA2OUT | RB0 | AD2AN0, CMP2A |
| OA2IN- | RB1 | AD2AN2, CMP2C (also TMS) |
| OA2IN+ | RB2 | AD2AN1, CMP2B |
| OA3OUT | RA5 | AD3AN0, CMP3A |
| OA3IN- | RA6 | AD3AN2, CMP3C, **CMPND** |
| OA3IN+ | RB5 | AD3AN1, AD4AN5, CMP3B |
| UREF | RA9 | AD1AN3, CMP5B, CMP7A |

**Wire from this table and from §1, not from either diagram.**

### 0.2 OPA1's (+) input is internal — do not drive RA4 as an op-amp input

`OPA1_Initialize()` sets `AMP1CON1bits.REFEN = 1` (`opa1.c:71`), and
`UREF_Initialize()` sets `UREFCON = 0x8600` (INSEL = DAC1, ON = 1, OUTSEL = none,
`uref.c:47`). That routes **DAC1 → UREF → OPA1(+) internally**; the RA4 pad is
disconnected from the amplifier.

- **Leave RA4 unconnected for now.** (§6 proposes reclaiming it as CMP1B for the
  boost modulator — that is a *comparator* input, not an op-amp input, and needs
  bench verification first.)
- The setpoint is a software value (`VREF_DAC_FINAL`, currently 2059 counts ≈
  AVDD/2 by design — placeholders chosen to reproduce the old hard-wired
  AVDD/2 reference, so this does not yet move the regulation point).
- **`OUTSEL = 0` means UREF is not on a pin.** You cannot scope the setpoint.
  Per the 2026-12-09 devlog entry this is deliberate: `OUTSEL = 1` would put an
  external pin on the node feeding OPA1(+). Read UREF back through a spare ADC
  channel (every core exposes it as `ADnAN7`) or infer it from RA2.

This is the **highest-value thing to prove first** (§5 Step 3). A dead
DAC1→UREF→OPA1(+) chain presents as `g_prebias_topped = 1` on every start, which
is indistinguishable from a legitimately pre-charged bus.

### 0.3 [CORRECTED] CMP3 is a LIVE overcurrent channel on PG1 Fault1

The first revision of this document said the PCI configuration was inert. **That
was wrong.** `pwm.c:117` sets `PG1F1PCI2 = 0x40000000` — bit 30, which Table 15-4
("PCI Source Selection") defines as **Comparator 3 output**. The MCC comment
`// PSS 1073741824;` obscures this. The configuration is complete and the
application depends on it:

- `cmp3.c:79` — `DAC3CMP = 0x30012`: `INPSEL = CMP3C` (RA6), **`INNSEL = CMPNC`
  (RA3)**, 45 mV hysteresis. *[CORRECTED 2026-12-22: an earlier revision read this as
  `CBE = 1`, `INNSEL = CMPFN`, following MCC's comment. Decoded against §18.3.4, bit 10
  (`CBE`, a post-slope blanking enable, not an output enable) is `0`, and
  `INNSEL[2:0] = 0b010` = CMPNC = RA3.]*
- `pfc_app.c:559`, `pfc_app.c:601` — `if (PG1STATbits.FLT1EVT) PFC_EnterFault(...)`
- `pfc_app.c:358` — `PG1F1PCI1bits.SWTERM = 1U` clears the latch on fault entry
- `pfc_isr.c:28` — the ADC2 ISR writes `DAC3DATbits.DACDAT` every cycle. *[CORRECTED:
  this revision claimed that made DAC3 the moving current limit compared against RA6.
  It doesn't. `INNSEL` selects RA3, not DAC3, so CMP3 actually compares RA6 against
  the **Vout feedback node** (OPA1−).]*

> **⚠ SUPERSEDED for the buck-boost build (2026-12-22).** In the new diagram RA6 is
> OPA3's inverting summing node (RB5 = OA3IN+ is the reference, RC feedback from RA5
> returns to RA6), so it sits near the RB5 voltage regardless of current. CMP3 has no
> other usable input (CMP3A = RA5, CMP3B = RB5), and its own DAC is the current
> reference. **Overcurrent moves to CMP7: CMP7B = RB11 vs DAC7, routed by
> `PCI8R = 132` into the PG1/PG5 Fault 1 PCI.** See `mcc-buckboost-phase2.md` §1.1
> and §3.5 / §4.1. The text below describes the Phase 1 build as it was.

So **CMP3 already is the "peak overcurrent" comparator of the new diagram.** Do
not reassign it. Three consequences for bench work:

1. **`PFC_DEBUG_MODE` disarms it.** `pfc_app.c:317` sets `PG1F1PCI2 = 0x0UL` in
   debug builds — **no hardware overcurrent protection at all** in that mode.
2. **The software fault entry lags up to 1 ms.** `PG1EVT1 = 0x80001` has
   `FLT1IEN = 0`, so there is no FLT1 interrupt; the flag is polled from the 1 kHz
   Timer2 tick. The *hardware* PWM shutdown is immediate (`FLT1DAT = 0` in
   `PG1IOCON2 = 0x800` drives the pins low), so this is safe — but the trace and
   state machine report the fault late.
3. **PG5 has no fault PCI of its own.** Every `PG5*PCI*` register is `0x0`
   (`pwm.c:157-197`). PG5 is protected only transitively: `PG5CON = 0x40010008`
   sets SOCS = PG1 trigger output, so stopping PG1 starves PG5's start-of-cycle.
   For a four-switch bridge that is probably not sufficient — see §8.

### 0.4 DAC3 has no pin on A1 silicon — but DAC2 does

`DAC3CON = 0x810C` sets `DACOEN`, but the A1 errata breaks the DACOUT pin
function. The old `UREFCON.OUTSEL = 1` workaround was removed on 2026-12-09 when
UREF was repointed at DAC1. **DAC3 is unobservable on this silicon.**

There is a way out for the deferred ramp work, though. §18.4.2 (p. 1418):

> "The individual DAC registers have an output enable bit, DACOEN (DACxCON[8]),
> which enables the DAC output voltage to be routed to an external output pin,
> DACOUTx. [...] the odd numbered DAC outputs connect to DACOUT1 with the even
> channels connecting to DACOUT2."

- **Odd DACs (1,3,5,7) → DACOUT1 = RA1.  Even DACs (2,4,6,8) → DACOUT2 = RA8.**
- One DAC per buffer only — setting two `DACOEN` bits of the same parity shorts
  them ("a combination of the signals").
- `DACOEN` is **additive**: a DAC can drive its pin *and* serve its comparator
  simultaneously (datasheet Example 18-4 does exactly this).

So a ramp on **DAC2 can be watched on RA8** — which is why §6 puts the buck
modulator on CMP2. Note Figure 18-1's "DAC 1/2/3/4/5 Buffer Amplifier 1" label
contradicts the odd/even rule in the body text; treat the body text as correct.

---

## 1. Signal inventory

Derived from the `PINSEL` fields in the generated `adc*.c` and the OPA/CMP/PWM
config. Pin roles verified against DS70005591D Table 5.

### Existing (built and working today)

| Role | Peripheral | Pin | Source on breadboard |
|---|---|---|---|
| Verr (OPA1 out) | AD1CH0, `PINSEL=AD1AN0` | **RA2** | OPA1 output — scope only |
| Vout feedback | OPA1(-) | **RA3** | PWM-filtered loop, §3.6 |
| Vout setpoint | DAC1→UREF (internal) | *(none)* | software |
| IAC (AC line sense) | AD2CH0, `PINSEL=AD2AN1` | **RB2** | **AD2 W1** via divider |
| VAVG (line RMS FF) | AD4CH0, `PINSEL=AD4AN2` | **RB7** | RC average of IAC |
| OPA2 (VAVG buffer) | unity-gain follower | RB0 out / RB2 in | §3.3 |
| CA out (current comp) | AD3CH0, `PINSEL=AD3AN0` | **RA5** | OPA3 output — scope |
| Current sense | OPA3(-) | **RA6** | **AD2 W2**, level-shifted §3.4 |
| CA (+) ref | OPA3(+) | **RB5** | mid-rail bias divider, §3.4 |
| Peak overcurrent | **CMP7** (CMP7B) vs DAC7 → `PCI8R` → PG1+PG5 FLT1 | **RB11** | raw sense via own series R — *was CMP3/RA6, superseded §0.3* |
| Boost modulator in | CMP1B | **RA4** | jumper from RA5 (OPA3 out) |
| Buck modulator in | CMP2D | **RB8** | jumper from RA5 (OPA3 out) |
| Diode emulation in | CMP6C | **RA11** | raw sense via own series R |
| Freq select | AD4CH1, `PINSEL=AD4AN4` | **RB10** | 20-band divider / SW0 |
| Dead-time PWM1 | AD4CH2, `PINSEL=AD4AN0` | **RB4** | tie GND = 100 ns |
| Dead-time PWM5 | AD4CH3, `PINSEL=AD4AN1` | **RB6** | tie GND = 100 ns |
| Heartbeat LED | GPIO | **RD0** | on-board LED0 |
| ISR timing marker | GPIO | **RC8** | scope |
| SW0 (freq override) | GPIO | **RC3** | on-board button |
| UART TX (trace) | U1TX (RP43) | **RC10** | on-board CDC, no wiring |

### Four-switch bridge PWM map (new topology)

`PG1IOCON1 = PG5IOCON1 = 0xC` → `PMOD = Complementary`, both `PENH`/`PENL` set.
Each generator drives a complementary pair with the selected dead time:

| Generator | H pin | L pin | Role in new diagram |
|---|---|---|---|
| PG1 | **RD2** | **RD3** | Boost H / Boost L |
| PG5 | **RD5** | **RD6** | Buck H / Buck L |

RD2/RD3 and RD5/RD6 are the **best dead-time measurement points** (§5 Step 6).

### Not yet implemented — reserved by this plan (see §6, §7)

| Role | Comparator | Input pin | Status |
|---|---|---|---|
| Buck modulator | CMP2 (DAC2 ramp) | **RB8** | pin free, firmware pending |
| Boost modulator | CMP1 (DAC1 ramp) | **RA4** | needs §5 Step 7 verification |
| Diode emulation | CMP6 (DAC6) | **RA11** | pin free, firmware pending |
| Mode calculation | ADC3 → software | RA5 | diagram shows ADC3 selecting mode 1/2/3 |

---

## 2. Why the op amps would saturate, and what to do instead

This is the central bench-rig problem, and it affects **both** amplifiers for two
different reasons.

**OPA1 (voltage error amp).** A pot on RA3 against a fixed DAC1 setpoint presents two
stiff sources to a compensated amplifier whose DC feedback is a capacitor — i.e. an
integrator. *Any* static offset between pot and setpoint integrates until the output
rails, however carefully the pot is trimmed, and it then drifts with temperature. The
network of §3.7 solves this structurally rather than by trimming: C_Z blocks DC, so
the amplifier is a true integrator with **zero steady-state error** once the loop is
closed.

**OPA3 (current amp).** Same high-gain problem, plus a single-supply problem: with
OPA3(+) hard-grounded per UCC3817 Figure 12, the output can only swing *up* from
its low rail, so any positive input at the inverting node clips immediately.

The fix for both is one idea: **stop asking the amplifier to match an absolute
externally-set voltage, and give it a path that finds its own operating point.**

- For **Vout**, close a real (if fictitious) loop — §3.6.
- For **current sense**, bias both inputs to mid-rail so the amplifier has room to
  swing in both directions — §3.4.

---

## 3. Circuit blocks

Everything runs on **VTG = 3.3 V** from the Nano. Full-scale ADC = 3.3 V = 4095
counts → **0.806 mV/count**.

### 3.1 Power and grounding (do this before any signal)

```
Nano VTG  ──┬── breadboard +3V3 rail
            └── 10 µF ∥ 100 nF to GND, right at the entry point
Nano GND  ──┬── breadboard GND rail
            ├── AD2 GND  (⚠ single point, see below)
            └── scope GND
```

Three cautions specific to this board:

1. **The debugger monitors VTG within ±100 mV and shuts the regulator off outside
   that window** (guide §3.2.1). A heavy or shorted breadboard load presents as "the
   board will not boot" plus a rapidly blinking PS LED — not as an obvious short.
   Budget is 500 mA; you will use almost none.
2. **Never drive VTG from the AD2 supplies while USB is connected** unless VOFF is
   shorted to GND. The guide says this "may cause permanent damage." Power the
   breadboard *from* the Nano.
3. **Single-point ground.** The AD2, the scope and the Nano all ground through USB
   to the same PC. Tie AD2 GND to the breadboard rail at exactly one point; a loop
   here shows up as mains hum on a 100 kHz measurement and looks like a control-loop
   problem.

### 3.2 IAC — AC line current sense emulation (AD2 W1 → RB2)

The UCC3817 IAC input is a *current* into the multiplier from the rectified line.
Here it is a voltage into ADC2.

**Configure AD2 W1 as a rectified sine** — custom/arbitrary `abs(sin)`, or a plain
sine with the rectification done in software for a first test.
- Frequency 50/60 Hz → 100/120 Hz rectified humps
- Amplitude **0 to 2.0 V** (offset 1.0 V, amplitude 1.0 V) = 0–2482 counts

Why 2.0 V and not 3.3 V: leaves headroom so `IAC × Verr` cannot clip at the top of
the DAC range during early testing, and keeps VAVG well above
`VAVG_BROWN_IN_THRESHOLD` (750 counts ≈ 0.60 V).

```
AD2 W1 ──[ 1k ]──┬──── RB2  (AD2AN1 / OA2IN+)
                 └─[ 100pF ]── GND      (anti-alias, fc ≈ 1.6 MHz)
```

The 1 k is protection, not filtering. Keep it small: `SAMC = 6.5 TAD` is a short
sample window, so **keep total source impedance under ~1 kΩ** or the sample will
not settle and readings come back **low**. This is the most common cause of "my ADC
reads less than it should."

### 3.3 VAVG — averaged line voltage (RB7)

VAVG is the feedforward term; `1/VAVG²` is recomputed every 1 ms in Timer2. It needs
the *average* of the rectified line, so a slow RC fed from the IAC node, buffered by
OPA2 (`OPA2_UnityGainEnable(true)`, input RB2, output RB0):

```
RB2 ──(internal)── OPA2(+)
OPA2 out = RB0 ──[ 100k ]──┬──── RB7  (AD4AN2)
                           └─[ 2.2µF ]── GND
```

fc = 1/(2π·100k·2.2µ) ≈ **0.72 Hz**, ~35 line cycles of averaging; settles in ~1 s.
The buffer keeps the RC from loading the IAC node.

⚠ **The 100 k violates the source-impedance guidance in §3.2.** The 2.2 µF holds the
node stiff over one 6.5 TAD window, so the cap — not the resistor — is the source,
and it works in practice. If RB7 reads low, that assumption is the first thing to
check: drop to 10 k / 22 µF.

Expected: mean of a 0–2 V rectified sine = 2/π × 1.0 V + offset ≈ 1.27 V ≈
**1575 counts**, comfortably above brown-in (750) and brown-out (600).

### 3.4 Current amplifier — mid-rail level shift [CORRECTED]

**The finding that drives this section.** The UCC3817 senses current on the
*negative* side of the shunt, and its CAI/MOUT pins are explicitly rated for it:

> "Place a resistor between this pin and the GND side of current sense resistor.
> This input and the inverting input (MOUT) remain functional down to and below
> GND." — UCC3817 datasheet, CAI pin description

**The dsPIC cannot do this.** Its limits:
- Op-amp input common-mode range `VICM` = **AVSS to AVDD** (Table 40-41, CM11)
- Absolute maximum on any non-5V-tolerant pin = **−0.3 V** (Table 40-1)

§32.4.4 does say the complementary PMOS/NMOS input pair allows operation "slightly
below the negative supply," but that is uncharacterized and −0.3 V is a *stress*
limit, not a design margin. A faithful below-ground sense would need a Schottky
clamp whose forward drop (~0.3 V) consumes the entire allowance.

**The UCC3817 itself shows the fix** — it level-shifts for its own peak-limit
comparator:

> "PFC peak current limit. The threshold for peak limit is 0 V. Use a resistor
> divider from the negative side of the current sense resistor to VREF to level
> shift this signal to a voltage level defined by the value of the sense resistor
> and the peak current limit." — UCC3817, PKLMT pin description

Apply the same technique to the whole sense chain. **0 A maps to mid-rail**, and
current of either sign swings either way from there:

```
                        ┌──────[ Zf ]──────┐
                        │                  │
AD2 W2 ──[ Rin 10k ]────┴──── RA6 ─────────┴──── RA5
       (current sense)      OA3IN-        OA3OUT
+3V3 ──[ 10k ]──────────┘   & CMP3C          │
       (bias to 1.65V)                       └──── AD3AN0 (sampled at PWM rate)
       + 100nF from the bias node to GND

RB5 (OA3IN+) bias — mid-rail, NOT grounded:
  +3V3 ──[ 10k ]──┬── RB5
                  ├─[ 100nF ]── GND
  GND  ──[ 10k ]──┘
```

**Zf (start here, tune on the bench):** `Rf 100k ∥ Cf 1nF`
- DC gain = Rf/Rin = 100k/10k = **10**
- Pole at 1/(2π·100k·1n) = **1.6 kHz** — a reasonable starting crossover for a
  100 kHz switcher with no real L and C in the loop

**Two costs, stated plainly:**

1. **Firmware will need an offset term.** `_AD3CH0Interrupt` (`pfc_isr.c:45-71`)
   maps `comp_out` linearly to duty with **no offset subtraction**, so ~2048 counts
   of quiescent reading lands near **50 % duty at zero current demand**. Expect that
   on first power-up and do not mistake it for a runaway. *(Documentation only — no
   code change is being made here.)*
2. **Usable span halves** — roughly ±1.65 V instead of 0–3.3 V.

**Mid-rail on RB5 is a deliberate deviation from UCC3817 Figure 12**, which runs a
true ground reference on bipolar supplies. On a single 3.3 V supply, grounding it
clips immediately.

> **Superseded for buck-boost:** overcurrent leaves RA6 for CMP7B/RB11 (§0.3, §6.2),
> which removes the virtual-ground problem described below. The paragraph is kept as
> the Phase 1 record.

⚠ **RA6 is shared three ways**: OPA3(−), CMP3C (the live overcurrent comparator per
§0.3) and `CMPND`. That sharing is intentional and matches the UCC architecture —
both the current amplifier and the peak-limit comparator watch the sense node. But
note the comparator sees the *summing junction*, which feedback pins near OPA3(+),
not the raw sense signal. Probing RA6 perturbs the current loop and the trip point
at once. The configured 45 mV hysteresis helps, but it is a tight margin on a node
meant to be a virtual ground.

### 3.5 Frequency and dead-time selection

**Frequency (RB10, AD4AN4).** 20 bands, centers at `102 + i×205` counts, ±75 counts
valid, guard bands between; out-of-band returns −1 and faults at startup. Easiest:
a **10 k potentiometer** (+3V3 / GND / wiper to RB10), turned until the trace output
(`TRACE_InitSummary` reports `freq_index` and `period_int`) shows the band you want.

Fixed dividers, `Vout = 3.3 × Rb/(Ra+Rb)`, target count `= 102 + i×205`:

| Index | Freq | Counts | Target V | Ra | Rb |
|---|---|---|---|---|---|
| 0 | 25 kHz | 102 | 0.082 V | 39k | 1k |
| 3 | 100 kHz | 717 | 0.578 V | 47k | 10k |
| 7 | 200 kHz | 1537 | 1.239 V | 16k | 10k |
| 11 | 300 kHz | 2357 | 1.900 V | 10k | 13.7k |
| 15 | 400 kHz | 3177 | 2.561 V | 10k | 34.8k |
| 19 | 500 kHz | 3897 | 3.141 V | 1k | 20k |

±75 counts = ±60 mV, so 1 % resistors are fine; 5 % is marginal at the low end.

> **Shortcut: hold SW0 (RC3) at startup** and `PFC_FreqSelect_Read()` returns
> `FREQ_DEBUG_INDEX` (3 = 100 kHz) without reading the ADC at all. This removes an
> entire breadboard block from early bring-up.

**Dead time (RB4, RB6).** Two independent 10-band dividers, read once at startup.
Band 0 (lowest voltage) = 100 ns down to band 9 (highest) = 10 ns, so a divider that
fails low or opens gives the **safest** dead time. Band 0 extends to 0 and band 9 to
4095, so **both rails are valid readings**:

- **Tie RB4 and RB6 to GND → 100 ns** on both PWMs. Start here: two jumpers.
- Tie to +3V3 → 10 ns.

A reading of 640 (the 100 ns default) when you expected otherwise means a guard-band
miss — `PFC_DeadTime_Decode()` returns the default rather than faulting.

### 3.6 Vout feedback — close a real loop (RA3) [CORRECTED]

The first revision made a pot the primary approach. Per §2 that saturates. **Use the
PWM-filtered loop as the primary configuration:**

```
RD2 (PWM1H) ──[ 100k ]──┬── RA3  (OA1IN-)
                        └─[ 1µF ]── GND          fc ≈ 1.6 Hz
```

Duty ↑ → average ↑ → RA3 ↑ → OPA1 output ↓ → duty ↓. The loop settles wherever duty
produces an average matching the DAC1 setpoint, **with no trimming at all**, and it
tracks the setpoint as soft-start ramps it. This is what makes the Vref ramp,
pre-bias detection and steady-state regulation observable.

Caveats:
- The plant is **fictitious** — a single pole, not an L-C boost stage. Loop-gain
  conclusions do not transfer to real hardware.
- **Polarity must be right or it latches instead of regulating.** If RA3 rising does
  not drive RA2 down, stop and recheck before tuning anything.
- ⚠ RD2 swings 0–3.3 V at the switching frequency. 100 k/1 µF gives ~0.8 mV of
  ripple at 100 kHz. **Never connect RD2 to RA3 without the filter.**

**Keep a 10 k pot on RA3 as a second, documented configuration** for the pre-bias
sweep (§5 Step 4). There the sweep is hunting for the rail-exit crossing rather than
trying to sit in the linear region, so a static source is exactly right. The two
configurations serve different purposes — do not conflate them.

### 3.7 OPA1 compensation network — real topology, bench-scaled values

The goal is a network with the **same topology and the same pole/zero structure the
real application will have**, so the bench exercises the actual compensator rather
than a placeholder.

#### The real design, from TI's own procedure

UCC3817 §8.2.2.4 "Voltage Loop" gives the topology (Figure 10) and the equations.
Reproducing TI's worked example (385 V, 250 W, 220 µF, 120 Hz) with their formulas
gives V_OPK = **3.91 V**, matching the datasheet exactly, which confirms the
procedure is being applied correctly:

```
VOPK = POUT / (2·π·fR·COUT·VOUT)                          (16)
GVA  = VVAOUT · 0.015 / (2·VOPK)                          (17)
Cf   = 1 / (2·π·fR·GVA·RIN)                               (18)
fVI  = sqrt( POUT / (2·π²·VVAOUT·VOUT·RIN·COUT·Cf) )       (19)
Rf   = 1 / (2·π·fVI·Cf)                                   (20)
Cz   = 1 / (2·π·(fVI/10)·Rf)                              (21)
```

TI's answer: R_IN = 1 M, **C_f = 150 nF, R_f = 100 k, C_Z = 2.2 µF**, f_VI ≈ 10 Hz.
(Their R_f and C_Z are rounded up from the formula results of 78 k and 1.4 µF.)

Running the same procedure for **this** design — 400 V (`VOUT_TARGET_MV`), the
2.4 M/10 k divider from `pfc_params.h`, and `VVAOUT = 3.0 V` for OPA1's usable
single-supply output span (≈0.2–3.1 V) rather than the UCC3817's 5 V:

| Output | C_OUT | V_OPK | C_f | f_VI | R_f | C_Z |
|---|---|---|---|---|---|---|
| 400 V / 250 W | 220 µF | 3.77 V | 92.5 nF | 14.7 Hz | 117 k | 0.93 µF |
| 400 V / 500 W | 470 µF | 3.53 V | 86.6 nF | 14.7 Hz | 125 k | 0.87 µF |
| 400 V / 1 kW | 1000 µF | 3.32 V | 81.4 nF | 14.7 Hz | 133 k | 0.81 µF |

**The values barely move across a 4:1 power range** — f_VI pins at ~15 Hz and R_f
stays inside 117–133 k. That insensitivity is the useful result: one network covers
the plausible design space. **Round to standard values: C_f = 100 nF, R_f = 120 k,
C_Z = 1 µF.**

#### The one value that must change for the bench: R_IN

R_IN is not a free parameter in the real circuit — it is the **top leg of the Vout
divider** (TI: *"the value of R_IN is already determined, because of its function as
one half of a resistor divider from VOUT"*). At 2.4 M against R_f = 120 k the
compensator's midband gain is **R_f/R_IN = −26 dB**, i.e. strongly attenuating. That
is correct for the real plant, because the boost stage supplies large gain that the
241:1 divider then knocks back down.

**The fake plant has no such gain.** The §3.6 PWM filter is 0–3.3 V in, 0–3.3 V out:
a DC gain of ~1. Keeping R_IN = 2.4 M leaves total loop gain below 0 dB at every
frequency, so the loop never closes and OPA1 parks near a rail — the exact failure
§2 is trying to avoid.

**So scale R_IN to the fake plant and leave the compensator alone.** With a plant
gain of ~1, a midband gain of ~1 is wanted:

```
RIN = 120k   ->  Rf/RIN = 1.00  (0 dB)
```

#### Recommended bench network

```
                 ┌──[ Cz 1µF ]───[ Rf 120k ]──┐
                 │                            │
                 ├─────────[ Cf 100nF ]───────┤
                 │                            │
RD2 ──[100k]──┬──┴──── RA3 (OA1IN-)           └──── RA2 (OA1OUT)
              │         virtual earth at Vref
            [1µF]
              │              (RIN = the 100k above, see note)
             GND
```

Note the 100 k PWM filter resistor **is** R_IN — one resistor does both jobs, which
is exactly how the real circuit works (the divider's top leg is also the compensator
input resistor). The 1 µF to ground is the plant pole, standing in for the output
capacitor.

| Component | Value | Role | Real-design equivalent |
|---|---|---|---|
| R_IN | **100 k** | plant filter + compensator input | 2.4 M divider top leg |
| C_plant | **1 µF** | fake output capacitor | 220 µF bulk cap |
| **R_f** | **120 k** | midband gain, sets f_VI | **same — real value** |
| **C_f** | **100 nF** | HF pole, 120 Hz ripple rejection | **same — real value** |
| **C_Z** | **1 µF** | DC-blocking zero at f_VI/10 | **same — real value** |

#### Predicted behaviour — what to expect on the scope

| Quantity | Value |
|---|---|
| Compensator pole (R_f‖C_f) | **13.3 Hz** |
| Compensator zero (R_f + C_Z) | **1.33 Hz** |
| Fake plant pole (100 k/1 µF) | **1.59 Hz** |
| Loop crossover | **≈1.3 Hz** |
| Phase margin | **≈90°** |
| Step settling (3τ) | **≈370 ms** |
| Loop gain at 120 Hz | **−57 dB** |

- **Phase margin ~90°** — one dominant pole, so unconditionally stable, well damped,
  no peaking. It will look boring on a scope, which is correct.
- **The real plant pole lands at 1.1 Hz** (640 Ω × 220 µF at 400 V/250 W), and the
  fake one at 1.59 Hz — close enough that the loop dynamics are genuinely comparable.
- **C_Z blocks DC**, so at DC the only feedback is C_f and OPA1 is a true integrator.
  **This is what makes the rig self-centering** and answers the §2 saturation problem
  directly: zero steady-state error regardless of component tolerance, no trimming.
  It is also TI's stated reason for C_Z (*"to reduce loading on the voltage divider"*).
- **With R_f/R_IN ≈ 1, OPA1's output mirrors the plant voltage around V_ref**, so the
  full 0–3.3 V plant range maps across the full output range. Good observability, no
  dead zone.
- **The loop is slower than soft-start** (770 ms crossover period vs
  `SOFT_START_TICKS` = 200 ms). The Vref ramp will look like an open-loop sweep with
  the loop catching up afterwards. Real PFC behaves the same way — this is not a bug.

#### If you want to test the *real* R_IN as well

Build the 2.4 M version on the same breadboard and drive RA3 from the **pot**
(§3.6 second configuration) rather than the PWM filter. That exercises the real
divider impedance, the real DC operating point and the real settling time of the
comp network — which is what §5 Step 5 needs — without requiring the loop to close.
⚠ At 2.4 M the summing node is a very high-impedance point: keep leads short, and
expect mains hum pickup to dominate unless it is shielded or kept under a few cm.

### 3.8 OPA3 compensation — note on the current loop

UCC3817 §8.2.2.5 gives the current-loop procedure, but it depends on L_BOOST and
R_SENSE, neither of which exists on this breadboard. The §3.4 values
(R_in 10 k, Z_f = 100 k ∥ 1 nF, pole at 1.6 kHz) remain a **starting point chosen
for bench observability, not a scaled real design**. Once the real inductor and shunt
are known, rerun equation (22) and retune. The topology is right; the values are not
yet claimed to be.

---

## 4. AD2 channel allocation

| AD2 resource | Assigned to | Notes |
|---|---|---|
| **W1** | IAC rectified sine → RB2 | the one stimulus that must be dynamic |
| **W2** | level-shifted current sense → RA6 | permanently; see below |
| Scope 1+ | rotates: RA2, RA5, RD2 | |
| Scope 2+ | rotates: RB2, RB7, RC8 | |
| Supplies V+ | **leave disconnected** | do not back-feed VTG (§3.1) |

The earlier revision flagged W2 as contended between current sense and Vout
feedback. **The PWM-filtered loop of §3.6 resolves that** — Vout no longer needs a
generator, so W2 belongs to the current sense permanently.

For the current-sense stimulus, W2 as a **sine at the switching frequency** on a
mid-rail DC offset emulates inductor ripple. At 100 kHz expect a visibly imperfect
arbitrary waveform from the AD2. **For dead-time and PWM timing work use the real
scope, not the AD2** — 10 ns dead time at 100 kHz needs far more bandwidth than the
AD2's front end gives at useful resolution.

---

## 5. Bring-up sequence

Each step gates the next. Several exist specifically to catch a silent failure that
looks like success.

**Step 0 — bare board, no breadboard.**
Flash with `PFC_DEBUG_MODE = 0`, `PFC_TRACE_LEVEL = 1`. Open the CDC port at
115200 8N1. **Assert DTR** — guide §3.1.3.4 is explicit that the bridge passes no
data without it, and a correct build with a terminal that does not assert DTR is
indistinguishable from a broken one. Tera Term and Data Visualizer both assert it.
- ✅ Banner prints, RD0 blinks at 1 Hz, `TRACE_InitSummary` shows freq and period.
- No banner → check DTR first, then that `uart1.c` is in the build. The devlog notes
  `nbproject/configurations.xml` has needed hand-editing three times; omitting
  `uart1.c` links clean and prints nothing.

**Step 1 — power the breadboard.** VTG, GND and the §3.1 decoupling only. Confirm
3.3 V ±50 mV at the far rail and a steady (not rapidly blinking) PS LED.

**Step 2 — dead time and frequency, static.** Ground RB4/RB6; pot on RB10 or hold
SW0. Reset.
- ✅ Trace reports the expected `freq_index`, `dt_pwm1 = 640`, `dt_pwm5 = 640`.

**Step 3 — prove DAC1 → UREF → OPA1(+). The most important step.**
Per §0.2 this chain is unobservable by design and fails silently. With RA3 on the pot
at ~1.0 V and PWM off, scope **RA2** while the firmware sweeps the setpoint in
`PFC_STATE_PREBIAS`.
- ✅ RA2 moves — a working chain produces a visible transition as the swept setpoint
  crosses the RA3 level.
- ❌ `g_prebias_topped = 1` on every reset with RA2 pinned → chain is dead. Confirm by
  reading UREF back on a spare ADC channel (`ADnAN7`) before suspecting anything else.

**Step 4 — measure `PREBIAS_RAIL_EXIT_COUNTS`.** Setpoint at 0, RA3 (pot) driven to a
"charged bus" level. Read `AD1CH0DATA` — that is OPA1's low rail, which is not 0 V.
Set the constant to **2–3× that reading**, and **err low**: too low exits the sweep
early → setpoint under real Vout → zero demand → safe. Too high exits late →
current demand step at PWM enable.

**Step 5 — measure the OPA1 comp-network settling time**, then set
`PREBIAS_SETTLE_TICKS` from it. Step RA3 and scope RA2.

⚠ **The §3.7 network makes the current default wrong.** `PREBIAS_SETTLE_TICKS` is
10 ms/step, which was fine for a fast placeholder network but not for the real one:

| Branch | Time constant | 3τ |
|---|---|---|
| R_f · C_f = 120 k × 100 nF | 12 ms | **36 ms** |
| R_f · C_Z = 120 k × 1 µF | 120 ms | **360 ms** |

The C_Z branch dominates, and **if the sweep outruns the amplifier it *over*estimates
the pre-bias — the unsafe direction** (setpoint ends up above real Vout → current
demand step the instant PWM is enabled). Budget from the measured settling, not the
default. The worst-case sweep is `VREF_DAC_FINAL / PREBIAS_SWEEP_STEP` = 2059/64 =
**32 steps**, so:

| Settle/step | Total sweep |
|---|---|
| 10 ms (current default) | 0.32 s — **too fast for this network** |
| 100 ms | 3.2 s |
| 200 ms | 6.4 s |

A multi-second pre-bias sweep is a real cost of using realistic compensation. Options
if that is unacceptable: increase `PREBIAS_SWEEP_STEP` (coarser but faster — the
`PREBIAS_BACKOFF_STEPS` safety margin still errs low), or accept that the C_Z zero
could be placed higher than f_VI/10 for bench work at some loss of fidelity.
**Measure first, then decide** — this is exactly the constant the 2026-12-09 devlog
entry flags as needing a real bench number.

**Step 6 — PWM output and dead time.** Scope RD2/RD3 together (and RD5/RD6) on the
real scope, around an edge.
- ✅ Period matches the selected frequency.
- ✅ Both outputs of a pair low simultaneously for the dead time.
- ✅ RC8 goes high each 10 µs Timer1 tick and low in the ADC2 ISR — **the pulse width
  is the ISR execution time**, and must be well under 10 µs. This is the budget check
  the devlog asks for.

**Step 7 — RA4 / CMP1B feasibility (gates the §6 boost-modulator choice).**
With OPA1 running and `REFEN = 1`, drive RA4 from a 10 k pot and watch RA2.
- ✅ RA2 undisturbed → CMP1B is usable as the boost modulator input.
- ❌ RA2 moves → fall back to CMP7B on RB11 (§6 fallback list).

**Step 8 — overcurrent comparator (CMP3, already live per §0.3).**
Inject a step on the sense node and confirm PWM1H latches off and
`PG1STATbits.FLT1EVT` sets.
- Then rebuild with `PFC_DEBUG_MODE = 1` and confirm the trip **stops** happening —
  that proves the `pfc_app.c:317` disarm, and is worth knowing before you rely on
  debug mode for anything else.
- Spurious trips → suspect RA6 loading first (§3.4).

**Step 9 — IAC and the multiplier.** W1 live per §3.2.
- ✅ RB7 (VAVG) sits near 1575 counts and is quiet — visible 100/120 Hz ripple means
  the §3.3 RC is too fast.
- ✅ DAC3 tracks `IAC × Verr / VAVG²`. Not directly observable (§0.4) — infer from
  RA5 or add a trace line.

**Step 10 — closed loop.** Switch RA3 to the §3.6 PWM-filtered configuration. Watch
the soft-start ramp at `PFC_TRACE_LEVEL = 2`.
- ✅ The loop settles to a steady duty rather than railing; stepping the DAC1 setpoint
  moves the operating point in the expected direction.
- ❌ Latched at 0 % or 95 % → polarity inverted (§3.6).

---

## 6. Comparator selection and pin constraints

**This section answers "the comparators are not selected yet — can you identify my
choices?"**

### 6.1 The two constraints that decide everything

**Constraint 1 — the input mux is asymmetric and relative.** `DACxCMP`
(DS70005591D §18.3.4, p. 1411):

```
INPSEL[2:0]  positive input        INNSEL[2:0]  negative input
  0b000  CMPxA                       0b000  DACx  (that comparator's OWN DAC)
  0b001  CMPxB                       0b001  AVSS
  0b010  CMPxC                       0b010  CMPNC   (shared, RA3)
  0b011  CMPxD                       0b011  CMPND   (shared, RA6)
  0b100  Bandgap 0.8V                0b100  CMPNE   (shared, RA10)
  0b101  ALLCMP (= CMPP, RB6)        0b101  CMPNF   (shared, RA11)
```

- `CMPxA..D` are **relative to comparator x** — CMP3 cannot select CMP1's pins, and
  Table 18-2 marks every comparator input `PPS = No` (not remappable).
- **The signal goes on + and the DAC on −.** A comparator reaches only its *own* DAC.
  This matches the new diagram, where DAC ramps feed the inverting inputs.
- Five pins are **aliased** between a positive channel and a shared negative node:
  RA3 (CMP1C/CMPNC), RA6 (CMP3C/CMPND), RA10 (CMP5C/CMPNE), RA11 (CMP6C/CMPNF),
  RB6 (CMP7D/CMPP). One analog net feeds both muxes.

**Constraint 2 — only CMP1/CMP2/CMP3 reach a PWM PCI directly.** Table 15-4:

| PSS bit | Source |
|---|---|
| 31 (0x80000000) | CLC1 output |
| **30 (0x40000000)** | **Comparator 3 output** |
| **29 (0x20000000)** | **Comparator 2 output** |
| **28 (0x10000000)** | **Comparator 1 output** |
| 22..8 | RPn Input PCI22R..PCI8R |

CMP4–CMP8 have no dedicated bit. They reach a PCI only by writing their PPS input
index (CMP4 = 129 … CMP8 = 133, Table 11-19) into one of the 15 shared
`RPINRx.PCInR` registers, then selecting that `RPn Input PCInR` bit — costing a
shared PCI input and adding remap latency.

**So the two modulator comparators, which gate PWM cycle-by-cycle and need minimum
latency, should claim the dedicated PSS paths.** Fault and mode-decision roles
tolerate the remap better.

Also worth knowing: all 8 comparators exist on the 64-pin part, comparator
propagation delay is **5 ns**, and with the digital filter disabled the comparator
signal reaches the PWM directly for minimum latency (p. 1415). Enabling the filter
adds delay through the pulse stretcher.

### 6.2 Recommended assignment

| Role | Comparator | + input (INPSEL) | − input (INNSEL) | PWM path | Pin status |
|---|---|---|---|---|---|
| **Peak overcurrent** | **CMP7** | CMP7B = **RB11** | DAC7 (threshold) | `PCI8R` = 132 → PSS 8 → PG1+PG5 FLT1 | **free**, 8× drive |
| **Buck modulator** | **CMP2** | CMP2D = **RB8** | DAC2 (ramp) | PSS 29 | **free**, header-accessible |
| **Boost modulator** | **CMP1** | CMP1B = **RA4** | DAC1 (ramp) | PSS 28 | **idle**, verify §5 Step 7 |
| **Diode emulation** | **CMP6** | CMP6C = **RA11** | DAC6 | `PCI9R` = 131 → PSS 9 → Sync PCI | **free** |
| *(retired)* | CMP3 | — | `INNSEL` → DAC3 | fault PSS 30 removed | module kept as DAC3 driver |

**Why each:**

- **CMP7 → overcurrent.** *[Revised 2026-12-22; the earlier revision kept CMP3.]*
  CMP3 has no usable input in the buck-boost topology: RA6 is OPA3's inverting
  summing node (a virtual ground near RB5), CMP3A/B are OPA3's output and + input,
  and DAC3 is the current reference, so there's no threshold DAC either (§0.3). CMP7B
  on RB11 is free, not a debug pin and not aliased to a CMPNx node, and DAC7 gives a
  real software threshold. The PCInR remap latency is acceptable for a fault path;
  the modulators keep the dedicated PSS bits. Do not enable `DACOEN` on DAC7 (odd →
  DACOUT1 = RA1, shared with DAC3).
- **CMP2 → buck modulator.** CMP2D on RB8 is the cleanest free analog pin:
  unclaimed, already ANSEL-enabled, brought out on the Nano header, and CMP2 owns
  PSS bit 29 so it needs no remap. CMP2A/B/C are OPA2's pins, but 2D alone suffices.
  **Bonus: DAC2 is even, so its ramp can be observed on DACOUT2 = RA8** (§0.4) —
  which is the main reason to prefer CMP2 here over CMP5/CMP7.
- **CMP1 → boost modulator.** CMP1 owns PSS bit 28. Its inputs are RA2 (OA1OUT),
  RA3 (OA1IN−) and RA4 (OA1IN+), and **RA4 is electrically idle** because
  `AMP1CON1.REFEN = 1` routes OPA1's + input to internal UREF. CMP1's comparator
  block is also unconfigured (`DAC1CMP = 0x0`, `INPSEL` = CMP1A) — DAC1 currently serves
  only the UREF path. ⚠ **This is the one choice with a caveat**: RA4 remains
  physically bonded to OPA1's + input mux, and the interaction between driving that
  pad and `REFEN = 1` is not documented. **Verify per §5 Step 7 before committing.**
- **CMP6 → diode emulation.** CMP6's whole block is free with three input choices
  (RA0, RA7, RA11); RA11 is header-accessible. Diode emulation is a lower-rate
  decision than the modulators, so paying the PCInR remap here is the right trade.

**Fallbacks if RA4 does not work out**, in preference order — all need a `PCInR`
remap: **CMP5C on RA10** → **CMP8D on RB9** → **CMP4A on RB3** → **CMP5A on RA8**.
*(CMP7B/RB11 used to head this list; it is now the overcurrent input.)* The same
list is the overcurrent fallback if RB11 doesn't work out, so the boost modulator
and overcurrent must not both take the same one. CMP5C/RA10 aliases CMPNE, so
nothing else may select CMPNE. Note RA8 is DACOUT2 and RA1 is DACOUT1, so using
either as a DAC output pin costs that comparator channel — don't spend RA8 on both a
CMP5 input and the DAC2 ramp observation.

### 6.3 Free-pin reference

`ANSELA = ANSELB = 0x0FFF` blanket-enables analog on **all 24** port A/B pins, so
none of these need an ANSEL change. Unclaimed by any peripheral:

**RA0** (CMP6A), **RA7** (CMP6B), **RA8** (CMP5A/DACOUT2), **RA10** (CMP5C/CMPNE),
**RA11** (CMP6C/CMPNF), **RB3** (CMP4A), **RB8** (CMP2D), **RB9** (CMP8D),
**RB11** (CMP7B).

*Phase 2 claims RB8 (CMP2D), RA11 (CMP6C), RB11 (CMP7B) and RA8 (DACOUT2 for
observing the DAC2 ramp). That leaves RA0, RA7, RA10, RB3 and RB9.*

Before Phase 2, CMP2, CMP5, CMP6, CMP7 and CMP8 blocks were entirely unused; CMP4's block is unused
though RB4 and RB7 are ADC-claimed.

⚠ **RA1 anomaly.** `TRISA = 0x0FFD` clears bit 1 (output) while `ANSELA` sets it
(analog), and nothing ever writes `LATA1`. Harmless today, but **clear this before
using RA1** as CMP4D or DACOUT1.

Board-reserved, awkward to repurpose: **RC2** (PGC3) and **RC5** (PGD3) are the
debugger pair; **RC10/RC11** are the CDC UART; **RD0** (LED0) and **RC3** (SW0) are
on-board but trivially replaced.

---

## 7. Deferred — comparator modulator and DAC ramp generation

**Out of scope for this revision** (firmware does not exist yet). Recorded here so
the §6 choices do not have to be undone later.

The hardware is purpose-built for this. §18.4.3.2.1 (p. 1419):

> "The slope generator function can be utilized in Peak Current-mode control-based
> power supply applications [...] The slope function modifies the non-slope PDM DAC
> value repeatedly, at a user-defined rate, until the DAC data value reaches its
> endpoint."

What the later plan will need, already reserved by §6:

- **CMP1 + DAC1** (boost) and **CMP2 + DAC2** (buck), both on dedicated PSS paths
- **RA8 (DACOUT2)** kept free to observe DAC2's ramp on a scope — the escape hatch
  for the A1-silicon DAC3 blindness (§0.4)
- `SLPSTRT` can be driven from **PWM1 or PWM5** (Table 18-3), which is exactly the
  two generators in use; `SLPSTOPA`/`SLPSTOPB` are **OR'd**, so one can terminate at
  end-of-PWM-cycle while the other terminates on comparator trip
- `SLPDAT` is the ramp rate in **12.4 format**; `DACDAT`/`DACLOW` hold the endpoints
  and must stay within **205..3890**
- Hysteretic mode (`HME = 1`, `SLOPEN = 0`) additionally exposes `PWM_Req_on` /
  `PWM_Req_off` as PPS inputs (indices 142/143 for DAC1) — an alternative to ramp
  modulation if variable-frequency bang-bang is ever wanted

⚠ Table 18-3/18-4/18-5 column alignment is damaged in text extraction of the PDF.
The PWM1=1 … PWM8=8 mapping is corroborated by datasheet Example 18-4
(`SLPSTRT = 0b0001` commented "PWM1 Trigger"), but **confirm against the rendered
PDF pages 1398-1399 before coding.**

---

## 8. Bill of materials

| Qty | Part | Use |
|---|---|---|
| 1 | Breadboard, 830 tie-point | |
| 1 | 10 µF electrolytic/ceramic | VTG bulk |
| 5 | 100 nF ceramic | decoupling, bias-node filters |
| 2 | 10 k trimpot | freq select, RA3 pre-bias level |
| 2 | 1 k | series protection (IAC) |
| 6 | 10 k | Rin, OPA3(+) bias divider, RA6 bias divider |
| 1 | 100 k | VAVG filter |
| 1 | 100 k | R_IN / plant filter (§3.7) |
| 1 | **120 k** | **OPA1 R_f** (§3.7) |
| 1 | **100 nF** | **OPA1 C_f** (§3.7) |
| 2 | **1 µF** | **OPA1 C_Z** + fake plant cap (§3.7) |
| 1 | 2.2 µF | VAVG filter |
| 1 | 1 nF | OPA3 Zf |
| 1 | 100 pF | IAC anti-alias |
| 2 | 1 M + 2.4 M | optional: real-R_IN variant (§3.7 last block) |
| — | 22 AWG solid hookup wire | |

Resistors 1 %, metal film. 5 % is adequate except on the frequency divider's low
bands and the mid-rail bias dividers (where mismatch directly offsets the zero-current
point).

No clamp diodes — the §3.4 mid-rail approach makes them unnecessary.

---

## 9. Open questions

**Resolved since the first revision:**
- ~~Is the shared RA6 node intentional?~~ **Yes** — and already built. CMP3's
  comparator is live on PG1 FLT1 (§0.3).
- ~~OPA3(+) biased mid-scale or grounded?~~ **Mid-rail** (§3.4), a noted deviation
  from UCC3817 Figure 12 forced by single-supply operation.
- ~~Real power stage planned?~~ **No** — signal level only, confirmed.
- ~~Current-sense polarity and scale?~~ **Negative-wrt-ground confirmed** as the
  UCC3817 intent, and **level-shifted to mid-rail** on the dsPIC because its pins
  cannot go below AVSS (§3.4).

**Still open:**

1. **Real `VOUT_TARGET_MV` and divider ratio.** The current values (400 V,
   2.4 M/10 k) are placeholders chosen to reproduce AVDD/2. Real values change
   `VREF_DAC_FINAL` and the whole pre-bias sweep range, and must keep the
   `_Static_assert` satisfied (205..3890).

2. **Does PG5 need its own fault PCI?** Per §0.3 every `PG5*PCI*` register is 0;
   PG5 is protected only by PG1 starving its start-of-cycle. For a four-switch
   bridge where PG5 drives the buck leg, that is probably insufficient — a latched
   PG1 fault does not itself force PG5's outputs to a safe state. **CMP2 owns PSS
   bit 29 and could serve both the buck modulator and a PG5 fault**, but that needs
   a decision about which role takes the comparator.

3. **RA4/CMP1B verification** (§5 Step 7) — gates the boost-modulator choice. The
   fallback list in §6.2 is ranked and ready either way.

4. **What sets the mode (Buck/Buck-Boost/Boost) in the new diagram?** It shows ADC3
   feeding a "Mode Calculation" block, but ADC3 CH0 is currently the OPA3 output
   (the current-amp signal) and `AD3CH0CON1` is PWM-triggered. Whether mode
   selection reuses that channel, adds a channel, or derives the mode from
   Vin/Vout in software is not yet determined, and it affects whether another
   analog pin is needed.
