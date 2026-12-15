# Breadboard Bring-Up Plan — Curiosity Nano PFC Proof of Concept

Target: dsPIC33AK512MPS506 Curiosity Nano (DS70005634), no power stage.
Goal: exercise the UCC3817-equivalent control path with signals from an
Analog Discovery 2 (AD2) and resistor networks, with PWM output observed on a
scope rather than driving a MOSFET.

Sources: `docs/dspic-functional-blockdiagram.drawio.png`, MCC generated config
under `dspic33A-pfc-controller.X/mcc_generated_files/`, family data sheet
DS70005591D Table 5 (64-pin pinout), UCC3817 datasheet Figure 12.

---

## 0. Read this first — three blocking facts

### 0.1 The block diagram's pin assignments are stale; MCC is authoritative

The drawio diagram predates the current MCC config and disagrees with it on
several analog pins. The OPAs on this part are **fixed-function** — each
amplifier's inputs and output are hard-wired to specific package pins, with no
remap and no input mux. So the pin assignment is not a choice; it falls out of
which amplifier is used. From DS70005591D Table 5:

| Signal | Pin | Also carries |
|---|---|---|
| OA1OUT | RA2 | AD1AN0, CMP1A |
| OA1IN- | RA3 | AD1AN2, CMP1C |
| OA1IN+ | RA4 | AD1AN1, CMP1B |
| OA2OUT | RB0 | AD2AN0, CMP2A |
| OA2IN- | RB1 | AD2AN2 (also TMS) |
| OA2IN+ | RB2 | AD2AN1, CMP2B |
| OA3OUT | RA5 | AD3AN0, CMP3A |
| OA3IN- | RA6 | AD3AN2, CMP3C, CMPND |
| OA3IN+ | RB5 | AD3AN1, AD4AN5, CMP3B |
| UREF | RA9 | AD1AN3 |

The diagram shows OPA3IN+ on RB5 (correct) but labels the OPA1 network with
RA2/RA3 roles that no longer match, and shows a `Resistor Divider` on RA11 for
CMP3's negative input where MCC now uses the internal `CMPFN` node. **Wire from
the table above and from §1, not from the diagram.** The diagram is still the
right reference for *topology* (what connects to what), just not for pin numbers.

### 0.2 OPA1's (+) input is internal now — do not drive RA4

`OPA1_Initialize()` sets `AMP1CON1bits.REFEN = 1`, and `UREF_Initialize()` sets
`UREFCON = 0x8600` (INSEL = DAC1, ON = 1, OUTSEL = none). That routes
**DAC1 → UREF → OPA1(+) internally**. The RA4 pin is disconnected from the
amplifier.

Consequences for the breadboard:
- **Leave RA4 unconnected.** Driving it does nothing useful and fights nothing,
  but it will confuse you when the loop ignores it.
- The voltage setpoint is a software value (`VREF_DAC_FINAL`, currently 2059
  counts ≈ AVDD/2 by design — the placeholders were chosen to reproduce the old
  hard-wired AVDD/2 reference).
- **`OUTSEL = 0` means UREF is not on a pin.** You cannot scope the setpoint
  directly. Per the 2026-12-09 devlog entry this is deliberate: setting
  `OUTSEL = 1` would put an external pin on the node feeding OPA1(+).
  To observe it, read UREF back through a spare ADC channel — every ADC core
  exposes it as `ADnAN7` — or infer it from OPA1's output on RA2.

This is the **highest-value thing to prove first** (§4, Step 3). A dead
DAC1→UREF→OPA1(+) chain presents as `g_prebias_topped = 1` on every start, which
is indistinguishable from a legitimately pre-charged bus.

### 0.3 DAC3 (the current reference) has no pin on A1 silicon

`DAC3CON = 0x810C` sets `DACOEN`, but the A1 errata breaks the DACOUT
pin function. The old `UREFCON.OUTSEL = 1` workaround was removed on 2026-12-09
when UREF was repointed at DAC1. **DAC3 is unobservable on this silicon.**

Observe the multiplier output indirectly instead: DAC3 feeds CMP3's DAC input,
which is compared against OPA3's output (RA5), which *is* observable. Or add a
trace line — `pfc_trace.c` already exists and `TRACE_Telemetry` runs at 5 Hz in
RUNNING.

---

## 1. Signal inventory — what the breadboard must provide

Derived from the MCC channel config (`PINSEL` fields in `adc*.c`):

| Role | Peripheral | Pin | Source on breadboard |
|---|---|---|---|
| Verr (OPA1 out) | AD1CH0, `PINSEL=AD1AN0` | **RA2** | OPA1 output — scope only |
| Vout feedback | OPA1(-) | **RA3** | Vout divider + comp network |
| Vout setpoint | DAC1→UREF (internal) | *(none)* | software |
| IAC (AC line sense) | AD2CH0, `PINSEL=AD2AN1` | **RB2** | **AD2 W1** via divider |
| VAVG (line RMS FF) | AD4CH0, `PINSEL=AD4AN2` | **RB7** | RC average of IAC |
| OPA2 (VAVG buffer) | unity-gain follower | RB0 out / RB2 in | buffer, see §2.3 |
| CA out (current comp) | AD3CH0, `PINSEL=AD3AN0` | **RA5** | OPA3 output — scope |
| Current sense | OPA3(-) | **RA6** | **AD2 W2** via Zf network |
| CA (+) ref | OPA3(+) | **RB5** | ground / bias divider |
| Freq select | AD4CH1, `PINSEL=AD4AN4` | **RB10** | 20-band divider |
| Dead-time PWM1 | AD4CH2, `PINSEL=AD4AN0` | **RB4** | 10-band divider |
| Dead-time PWM5 | AD4CH3, `PINSEL=AD4AN1` | **RB6** | 10-band divider |
| PWM1H | PG1 | **RD2** | scope |
| PWM1L | PG1 (complementary) | **RD3** | scope |
| PWM5H / PWM5L | PG5 | **RD5 / RD6** | scope |
| Overcurrent trip | CMP3C | **RA6** | shared with OPA3(-) — see §2.4 |
| Heartbeat LED | GPIO | **RD0** | on-board LED0 |
| ISR timing marker | GPIO | **RC8** | scope |
| SW0 (freq override) | GPIO | **RC3** | on-board button |
| UART TX (trace) | U1TX | **RC10** | on-board CDC, no wiring |

Note `PG1IOCON1 = 0xC` → `PMOD = Complementary`, `PENH`/`PENL` both enabled. So
PWM1L on RD3 is the active-high complement of RD2 with the selected dead time.
That makes **RD2/RD3 the best dead-time measurement point** (§4, Step 6).

---

## 2. Circuit blocks to build

Everything runs on **VTG = 3.3 V** from the Nano. Full-scale ADC = 3.3 V = 4095
counts, so **0.806 mV/count**.

### 2.1 Power and grounding (do this before any signal)

```
Nano VTG  ──┬── breadboard +3V3 rail
            └── 10 µF ∥ 100 nF to GND, right at the entry point
Nano GND  ──┬── breadboard GND rail
            ├── AD2 GND  (⚠ single point, see below)
            └── scope GND
```

Three cautions specific to this board:

1. **The debugger monitors VTG within ±100 mV and shuts the regulator off
   outside that window** (guide §3.2.1). A heavy or shorted breadboard load
   presents as a board that will not power up and a rapidly blinking PS LED —
   not as an obvious short. Budget: 500 mA max, and you will use almost none.
2. **Never drive VTG from the AD2's supplies while USB is connected** unless
   VOFF is shorted to GND. The guide states this "may cause permanent damage."
   Power the breadboard *from* the Nano; do not back-feed it.
3. **Single-point ground.** The AD2 and the scope both ground through their USB
   connections to the same PC as the Nano. Tie AD2 GND to the breadboard rail at
   exactly one point to avoid a ground loop through the PC chassis — a loop here
   shows up as mains-frequency hum on a 100 kHz measurement and will look like a
   control-loop problem.

### 2.2 IAC — AC line current sense emulation (AD2 W1 → RB2)

The UCC3817 IAC input is a *current* into the multiplier, set by a resistor from
rectified line. Here it is a voltage into ADC2. The AD2 cannot output negative
voltage into a single-supply ADC, so bias it.

**Configure AD2 W1 directly as a rectified sine** (simplest, no diodes):
- Waveform: custom/arbitrary, `abs(sin)` — or use W1 as a plain sine and apply
  the rectification in software for a first test.
- Frequency: 50 Hz or 60 Hz, giving 100/120 Hz rectified humps.
- Amplitude: **0 to 2.0 V** (offset 1.0 V, amplitude 1.0 V), i.e. 0–2482 counts.

Why 2.0 V and not 3.3 V: leaves headroom so the multiplier product
`IAC × Verr` cannot clip at the top of the DAC range during early testing, and
keeps VAVG comfortably above `VAVG_BROWN_IN_THRESHOLD` (750 counts ≈ 0.60 V).

```
AD2 W1 ──[ 1k ]──┬──── RB2  (AD2AN1 / OA2IN+)
                 └─[ 100pF ]── GND      (anti-alias, fc ≈ 1.6 MHz)
```

The 1 k series resistor is for protection, not filtering. Keep it small: the
ADC sample cap needs a low source impedance. `SAMC = 6.5 TAD` is short, so
**keep total source impedance under ~1 kΩ** or the sample will not settle and
readings will come back low. This is the single most common cause of
"my ADC reads less than it should."

### 2.3 VAVG — averaged line voltage (RB7)

VAVG is the feedforward term; `1/VAVG²` is computed every 1 ms in Timer2. It
needs the *average* of the rectified line, so a slow RC fed from the IAC node.

The diagram routes this through OPA2 as a unity-gain buffer
(`OPA2_UnityGainEnable(true)`, input RB2, output RB0). Two options:

**Option A — use OPA2 as the diagram intends (preferred):**
```
RB2 ──(internal)── OPA2(+)
OPA2 out = RB0 ──[ 100k ]──┬──── RB7  (AD4AN2)
                           └─[ 2.2µF ]── GND
```
fc = 1/(2π·100k·2.2µ) ≈ **0.72 Hz**, ~35 line cycles of averaging. Good
rejection of the 100/120 Hz ripple, settles in ~1 s. The buffer means the RC
does not load the IAC node.

**Option B — skip OPA2 for a first smoke test:**
```
RB2 ──[ 100k ]──┬──── RB7
                └─[ 2.2µF ]── GND
```
Simpler, but the 100 k now loads the AD2 output and the RB2 divider. Acceptable
because the AD2 output impedance is low, but note that RB7's DC level will sag
slightly. Use Option A once the basics work.

⚠ **The 100 k feeding RB7 violates the source-impedance guidance in §2.2.** The
2.2 µF holds the node stiff over one 6.5 TAD sample window, so it works in
practice — the cap, not the resistor, is the source. If RB7 reads low, that
assumption is the first thing to check: drop to 10 k / 22 µF.

Expected value: mean of a 0–2 V rectified sine = 2/π × 1.0 V + offset ≈ 1.27 V
≈ **1575 counts**, well above brown-in (750) and brown-out (600).

### 2.4 Current amplifier — UCC3817 Figure 12 topology (OPA3)

This is the block you specifically called out. The UCC3817 arrangement:
multiplier output drives the **inverting** input through a resistor, the current
sense also enters the inverting node, and `Zf` closes the loop from output back
to that node. The non-inverting input sits at ground. The phase inversion is
intentional and the downstream PWM comparator expects it.

In this design, DAC3 replaces the multiplier output and is **internal** to CMP3,
so the summing junction is partly in silicon. What remains on the breadboard is
the `Zf` compensation network and the sense injection:

```
                        ┌──────[ Zf ]──────┐
                        │                  │
AD2 W2 ──[ Rin 10k ]────┴──── RA6 ─────────┴──── RA5
       (current sense)      OA3IN-        OA3OUT
                                            │
                                            └──── AD3AN0 (sampled at PWM rate)

RB5 (OA3IN+) ──[ 10k ]── GND          ← or a bias divider, see below
```

**Zf (start here, tune on the bench):**
```
Zf = 100k ∥ ( series 1nF )     →  Rf 100k, Cf 1nF
```
- DC gain = Rf/Rin = 100k/10k = **10**
- Pole at 1/(2π·100k·1n) = **1.6 kHz**
- Zero placement depends on the real plant; 1.6 kHz is a reasonable starting
  crossover for a 100 kHz switcher with no actual L and C in the loop.

**RB5 bias — decide this deliberately.** With OPA3(+) at hard ground and OPA3
on a single 3.3 V supply, the output can only swing *up* from its low rail. An
inverting amp referenced to 0 V clips immediately for any positive input. For
bench work you almost certainly want OPA3(+) biased mid-scale:
```
+3V3 ──[ 10k ]──┬── RB5
                ├─[ 100nF ]── GND
GND  ──[ 10k ]──┘
```
This puts the summing node at 1.65 V and lets the output swing both ways.
**This is a deviation from the UCC3817 figure**, which runs bipolar supplies
with a true ground reference. Note it, because it shifts the operating point of
everything downstream — the ADC3 reading at zero current is now ~2048 counts,
not ~0, and `_AD3CH0Interrupt` maps `comp_out` linearly to duty with no offset
subtraction. **At 2048 counts of quiescent reading the duty lands near 50 %
with zero current demand.** Expect that on first power-up and do not mistake it
for a runaway. Either subtract the bias in firmware or accept the offset for
open-loop testing.

⚠ **RA6 is shared between OPA3(-) and CMP3C.** `DAC3CMP = 0x30012` sets
`INPSEL = CMP3C`, `INNSEL = CMPFN`. So the overcurrent comparator's positive
input is the *same physical node* as the current amplifier's summing junction.
That is intentional in the UCC-style architecture (both watch the sense signal),
but it means:
- The comparator sees the summing-junction voltage, which is pinned near
  OPA3(+) by feedback — **not** the raw sense signal. With a mid-scale bias it
  sits at ~1.65 V constantly.
- Loading or probing RA6 perturbs both the comparator trip point and the
  current loop at once.
- `HYSSEL = 45 mV` of hysteresis is configured, which helps, but a 45 mV margin
  on a node that is supposed to be a virtual ground is tight.

**Verify the comparator trip behaviour early** (§4, Step 7). If it trips
spuriously, the shared node is the first suspect, and moving the sense injection
is an MCC change, not a wiring change.

### 2.5 Frequency select divider (RB10, AD4AN4)

20 bands, centers at `102 + i×205` counts, ±75 counts valid, guard bands
between. Out-of-band returns -1 and faults at startup.

Easiest bench approach: **a 10 k potentiometer**, +3V3 to GND, wiper to RB10.
Watch the selected index in the trace output (`TRACE_InitSummary` reports
`freq_index` and `period_int`) and turn until you land in a band.

For repeatable fixed selections, a two-resistor divider:
`Vout = 3.3 × Rb/(Ra+Rb)`, target count `= 102 + i×205`.

| Index | Freq | Target counts | Target V | Ra | Rb |
|---|---|---|---|---|---|
| 0 | 25 kHz | 102 | 0.082 V | 39k | 1k |
| 3 | 100 kHz | 717 | 0.578 V | 47k | 10k |
| 7 | 200 kHz | 1537 | 1.239 V | 16k | 10k |
| 11 | 300 kHz | 2357 | 1.900 V | 10k | 13.7k |
| 15 | 400 kHz | 3177 | 2.561 V | 10k | 34.8k |
| 19 | 500 kHz | 3897 | 3.141 V | 1k | 20k |

±75 counts is ±60 mV, so 1 % resistors are fine; 5 % is marginal at the low end.

**Shortcut: hold SW0 (RC3) at startup** and `PFC_FreqSelect_Read()` returns
`FREQ_DEBUG_INDEX` (3 = 100 kHz) without reading the ADC at all. Use this until
you need to test the divider itself — it removes one whole breadboard block from
early bring-up.

### 2.6 Dead-time dividers (RB4, RB6)

Two independent 10-band dividers, read once at startup. Band 0 (lowest voltage)
= 100 ns, band 9 (highest) = 10 ns — **fails safe to the longest dead time** if
a divider opens or reads low.

Centers at `205 + i×410` counts, ±150 counts. Band 0 extends to 0 and band 9 to
4095, so **both rails are valid**:

- **Tie RB4 and RB6 to GND → 100 ns** on both PWMs. Safest, and a valid reading.
- **Tie to +3V3 → 10 ns.** Band 9's window is extended to `ADC_MAX` precisely so
  a near-VDD divider does not fall out of band and silently revert to 100 ns.

Start with both grounded. Two 0 Ω jumpers is the whole block.

### 2.7 Vout feedback (RA3, OPA1 inverting input)

With no real power stage there is no bus voltage. Two useful configurations:

**Config A — static, for pre-bias sweep testing:**
```
AD2 W2 (or a pot) ──[ 10k ]──┬──── RA3
                             │
                  ┌──[ 1M ]──┴──[ 100pF ]──┐   ← Zf comp network
                  │                        │
                  └──────── RA2 ───────────┘
```
A slow manual sweep on RA3 lets you watch OPA1's output leave its low rail,
which is exactly what `PFC_STATE_PREBIAS` is looking for. **Use this to measure
`PREBIAS_RAIL_EXIT_COUNTS`** (§4, Step 4) — the devlog flags it as the one
constant that must come from a real measurement.

**Config B — closed-loop emulation:** feed a filtered version of PWM1H back into
RA3 through an RC, making a crude integrator that stands in for the boost stage.
```
RD2 ──[ 100k ]──┬── RA3
                └─[ 1µF ]── GND     (fc ≈ 1.6 Hz)
```
This closes a real, if fictitious, loop: more duty → higher average → RA3 rises
→ OPA1 output falls → less duty. Good for watching the loop regulate and for
stability experiments. **Not** a substitute for a real plant, but it will show
soft-start ramping and steady-state regulation.

⚠ RD2 swings 0–3.3 V at the switching frequency. The 100 k/1 µF filter gives
~0.8 mV of ripple at 100 kHz, which is fine, but **do not connect RD2 to RA3
without the filter.**

---

## 3. AD2 channel allocation

Only two AWG outputs, and this design wants at least three stimuli. Allocation:

| AD2 resource | Assigned to | Notes |
|---|---|---|
| **W1** | IAC rectified sine → RB2 | the one thing that must be dynamic |
| **W2** | current sense → OPA3(-) via Rin | or Vout feedback, see below |
| Scope 1+ | rotates: RA2, RA5, RD2 | |
| Scope 2+ | rotates: RB2, RB7, RC8 | |
| Supplies V+ | **leave disconnected** | do not back-feed VTG (§2.1) |

**W2 is contended** between current sense (§2.4) and Vout feedback (§2.7
Config A). Resolve by phase:
- **Phase 1–2** (voltage loop, pre-bias): W2 → RA3, current sense grounded
  through Rin.
- **Phase 3+** (current loop): W2 → OPA3(-), RA3 on the Config B PWM filter or
  a fixed pot.

A 10 k pot on RA3 covers the static case and frees W2 permanently — worth the
one component.

For the current-sense stimulus, W2 as a **sine at the switching frequency**
(100 kHz) riding a DC offset emulates inductor ripple. The AD2's AWG is
specified to 10 MHz but its useful arbitrary bandwidth is lower; at 100 kHz
expect a visibly imperfect waveform. **For dead-time and PWM timing work, use
the real scope, not the AD2** — 100 kHz with 10 ns dead time needs far more
bandwidth than the AD2's 30 MHz analog front end gives you at useful resolution.

---

## 4. Bring-up sequence

Each step gates the next. Do not skip ahead — several of these exist
specifically to catch a silent failure that looks like success.

**Step 0 — bare board, no breadboard.**
Flash with `PFC_DEBUG_MODE = 0`, `PFC_TRACE_LEVEL = 1`. Open the CDC port at
115200 8N1. **Assert DTR** — the guide (§3.1.3.4) is explicit that the bridge
passes no data without it, and a correct build with a terminal that does not
assert DTR is indistinguishable from a broken build. Tera Term and Data
Visualizer both assert it.
- ✅ Banner prints, RD0 blinks at 1 Hz.
- ✅ `TRACE_InitSummary` shows a frequency index and period.
- If no banner: check DTR first, then that `uart1.c` is actually in the build —
  the devlog notes `nbproject/configurations.xml` has needed hand-editing three
  times and omitting `uart1.c` links clean and prints nothing.

**Step 1 — power the breadboard.** VTG and GND only, with the decoupling of
§2.1. Confirm 3.3 V ± 50 mV at the far rail and that the PS LED is steady (not
blinking rapidly).

**Step 2 — dead time and frequency, static.** Ground RB4/RB6; pot or divider on
RB10 (or hold SW0). Reset.
- ✅ Trace reports the expected `freq_index`, `dt_pwm1 = 640`, `dt_pwm5 = 640`.
- A reading of 640 when you expected otherwise means a guard-band miss — the
  decoder returns the 100 ns default rather than faulting.

**Step 3 — prove DAC1 → UREF → OPA1(+). The most important step.**
Per the devlog this chain is unobservable by design and fails silently.
With RA3 held at a known mid-level (pot at ~1.0 V) and no PWM:
- Scope **RA2** (OPA1 output) while the firmware sweeps the setpoint during
  `PFC_STATE_PREBIAS`.
- ✅ RA2 moves. A chain that works produces a visible transition as the swept
  setpoint crosses the RA3 level.
- ❌ `g_prebias_topped = 1` on every reset with RA2 pinned → the chain is dead.
  Confirm by reading UREF back on a spare ADC channel (`ADnAN7`) before
  suspecting anything else.

**Step 4 — measure `PREBIAS_RAIL_EXIT_COUNTS`.** Setpoint at 0, RA3 driven to a
"charged bus" level. Read `AD1CH0DATA` — that is OPA1's low rail, which is not
0 V. Set the constant to **2–3× that reading**, and err low: too low exits the
sweep early → setpoint under Vout → zero demand → safe. Too high exits late →
current demand step at PWM enable.

**Step 5 — measure the OPA1 comp-network settling time**, then set
`PREBIAS_SETTLE_TICKS` from it. Step RA3 and scope RA2's settling. The default
is 10 ms/step; **if the sweep outruns the amplifier it over-estimates the
pre-bias, which is the unsafe direction.** With the 1 M/100 pF network of §2.7
settling is ~100 µs, so 10 ms is generous — but measure rather than assume,
because the network is yours to choose.

**Step 6 — PWM output and dead time.** Scope RD2 and RD3 together on the real
scope, 1 ns/div region around an edge.
- ✅ Period matches the selected frequency.
- ✅ Both outputs low simultaneously for the dead time; 100 ns is easy to see.
- ✅ RC8 goes high at each 10 µs Timer1 tick and low in the ADC2 ISR — **pulse
  width is the ISR execution time.** It must be well under 10 µs; this is the
  budget check the devlog asks for.

**Step 7 — overcurrent comparator.** Inject a step on the sense node and confirm
PWM1H latches off via the PCI fault path. Watch for the shared-node issue of
§2.4 — spurious trips point at RA6 loading, not at the comparator.

**Step 8 — IAC and the multiplier.** W1 live per §2.2.
- ✅ RB7 (VAVG) sits near 1575 counts and is quiet — ripple under a few counts.
  Visible 100/120 Hz ripple on RB7 means the RC of §2.3 is too fast.
- ✅ DAC3 tracks `IAC × Verr / VAVG²`. Not directly observable (§0.3) — infer
  from RA5, or add a trace line.

**Step 9 — closed loop.** Switch RA3 to Config B (§2.7). Watch the soft-start
ramp in the trace at `PFC_TRACE_LEVEL = 2`.

---

## 5. Bill of materials

| Qty | Part | Use |
|---|---|---|
| 1 | Breadboard, 830 tie-point | |
| 1 | 10 µF electrolytic/ceramic | VTG bulk |
| 4 | 100 nF ceramic | decoupling, bias filter |
| 2 | 10 k trimpot | freq select, RA3 level |
| 2 | 1 k | series protection, IAC/sense |
| 4 | 10 k | Rin, OPA3 bias divider, RB5 |
| 1 | 100 k | VAVG filter / Vout feedback |
| 1 | 1 M | OPA1 Zf |
| 1 | 2.2 µF | VAVG filter |
| 1 | 1 µF | Config B PWM filter |
| 2 | 1 nF | OPA3 Zf |
| 2 | 100 pF | anti-alias, OPA1 Zf |
| — | 22 AWG solid hookup wire | |

Resistors 1 %, metal film. 5 % is adequate everywhere except the frequency
divider's low bands.

---

## 6. Open questions for you

These change the plan materially and I could not settle them from the repo:

1. **Is the overcurrent comparator's shared RA6 node (§2.4) intentional?** The
   block diagram shows CMP3's (-) fed from a *resistor divider on RA11*, but MCC
   has `INNSEL = CMPFN` (internal) and `INPSEL = CMP3C` = RA6, shared with
   OPA3(-). One of the two is stale. If the divider is wanted, that is an MCC
   change plus two more resistors.

2. **What is the real `VOUT_TARGET_MV` and divider ratio?** The current values
   (400 V, 2.4 M/10 k) are flagged as placeholders chosen to reproduce AVDD/2.
   Real values change `VREF_DAC_FINAL` and therefore the whole pre-bias sweep
   range. They also need to keep the `_Static_assert` satisfied (205–3890).

3. **Should OPA3(+) be biased mid-scale (§2.4) or grounded as in UCC3817
   Figure 12?** Mid-scale is necessary for bipolar swing on a single supply, but
   it puts ~2048 counts into `_AD3CH0Interrupt`, which maps linearly to duty with
   no offset subtraction — so zero current demand lands at ~50 % duty. Grounded
   matches the datasheet figure but clips. If mid-scale, the ISR probably wants
   an offset subtraction.

4. **Is a real inductor/MOSFET stage planned for this breadboard, or is it
   signal-level only?** This plan assumes signal-level only — no HV, no
   switching node. A real boost stage is not a breadboard project at 100 kHz.

5. **What is the intended current-sense polarity and scale?** UCC3817 senses on
   the negative rail with `Rsense` returning a *negative* voltage. On a
   single-supply part that inverts the whole sense chain. Knowing the real shunt
   value and placement would let me size `Rin` properly instead of guessing 10 k.
