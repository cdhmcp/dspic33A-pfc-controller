# Software-controlled OPA1 reference: Vref soft-start + pre-bias detection

**Target:** dsPIC33AK512MPS506 PFC controller, MPLAB X / MCC Melody project.
**Purpose:** reproduce this change on a separate copy of the project that cannot pull from the
original repository.

Companion to `timer2-slow-task-migration.md`, which this builds on — the ramp and the pre-bias
sweep both run in the 1 ms Timer2 tick that document introduced.

---

## 1. Why

OPA1 is the PFC **voltage error amplifier**, and it is an *inverting, RC-compensated* amp:

```
Output bulk caps --R-divider--> OPA1(-)      (comp network wraps output back to this node)
                   reference --> OPA1(+)
                                 OPA1 out --> ADC1 CH0  ("Verr", the multiplier's voltage term)
```

`OPA1(+)` was hard-wired to **AVDD/2**. The regulated bus voltage was therefore fixed in hardware
and the firmware had no way to shape a start-up.

Soft-start was faked by ramping the **duty-cycle clamp** (`g_duty_max_int`). That bounds how hard
the stage may push, but it does not change *where the loop is trying to regulate to*. The
consequence matters most on a pre-charged bus: the error amp still wakes up with a full-scale
error, demands maximum current, and runs into the clamp. You get an inrush step whose size is set
by the clamp rather than by the actual voltage difference.

Putting the reference under software control fixes this at the source. If the setpoint starts at (or
just below) the voltage already on the bus, the error is ~0 and the loop asks for nothing; ramping
the setpoint from there to the target makes the bus follow with no step at all. The same mechanism
gives an ordinary cold start a genuine voltage ramp instead of a duty ramp.

This was anticipated from the first firmware commit — the 2026-07-10 devlog lists *"soft-start ramps
duty cycle limit — OPA1 Vref may be DAC-controlled in future (hook in code)"* and the open question
*"Determine if soft-start uses DAC-controlled Vref or external RC ramp."* This is the answer.

### Why the pre-bias detection is worth the code

Note that a plain ramp from zero is *already* pre-bias safe, for free: with the setpoint below the
real bus voltage, the inverting amp is pinned at its low rail, `Verr = 0`, the multiplier output is
0, `DAC3 = 0`, and the duty sits at minimum. Nothing happens until the setpoint overtakes the bus.

What you *don't* get for free is a predictable soft-start duration — the ramp spends an unknown
fraction of its time climbing through voltage the bus already has. Detecting the level first and
starting the ramp there makes soft-start take the same time regardless of pre-charge. That is the
only reason the sweep exists; if you don't care about ramp duration, skip section 4c and ramp from
zero.

---

## 2. MCC steps

Versions in use when this was done — check yours matches before comparing generated output:

| Component | Version |
|---|---|
| Device | dsPIC33AK512MPS506 |
| DFP | dsPIC33AK-MP_DFP 1.2.135 |
| Compiler | XC-DSC v4.00 |
| MCC device json | 5.15.1 |

> The compiler emits `#pragma message` noting the generated content is "most compatible with
> dsPIC33AK-MP_DFP v1.3.185". It builds fine on 1.2.135; just don't mistake that note for an error.

1. **Add a comparator/DAC instance for DAC1.** From Device Resources, add **CMP1** and give it the
   custom name **`CMP_DAC1`**. The defaults are fine; what matters is:
   - `DAC1CON`: **`DACEN` enabled**, **`DACOEN` disabled** (no pin output — UREF is the path out),
     `IRQM` interrupts disabled, `UPDTRG` = *any write to DACDAT sets UPDATE immediately*.
   - Slope mode (`SLOPEN`) **disabled** — this is a plain static DAC.
2. **Point UREF at DAC1.** Open the **UREF** module and set `INSEL` = **DAC1**.
   Leave `OUTSEL` = **None**. Leave `ON` enabled.
3. **Give OPA1 the UREF reference.** Open **OPA1** and enable its reference input, which sets
   `AMP1CON1.REFEN = 1`.
4. **Generate.**

> **If your project previously used UREF for something else, stop and read section 3.1.** Changing
> `INSEL` silently repurposes the whole UREF path.

---

## 3. Generated deltas to expect

Diff `mcc_generated_files/` after generating. You should see this and nothing else of substance:

| File | Change |
|---|---|
| `cmp/cmp1.h`, `cmp/src/cmp1.c` | **New.** `DAC1CON = 0x800C`, `DAC1DAT = 0xCD00CD`, `DAC1CMP = 0x0`, `DAC1SLPCON = 0x0`; exposes `CMP_DAC1` interface and the inline `CMP1_DACDataWrite()` |
| `uref/src/uref.c` | `UREFCON` `0x8800` → **`0x8600`** (comment changes `INSEL DAC3` → `INSEL DAC1`) |
| `opa/src/opa1.c` | `AMP1CON1bits.REFEN = 1;` in `OPA1_Initialize()` |
| `system/src/system.c` | `#include "../../cmp/cmp1.h"` and `CMP1_Initialize();` added to `SYSTEM_Initialize()` |
| `.vscode/<project>.mplab.json` | `mcc_generated_files/cmp/src/cmp1.c` appended to the source list |
| `cmake/.../.generated/file.cmake` | regenerated (and gitignored) |

**Decode `UREFCON` by hand rather than trusting the comment.** From the device ATDF:

| Field | Mask | Values |
|---|---|---|
| `OUTSEL` | `0x7` | `0` = NONE, `1` = UREF output (to pin) |
| `INSEL` | `0xF00` | `1` AVDD/2, `2` VDD/2, `3` VDDcore, `4` Bandgap, `5` Temp sensor, **`6` DAC1**, `7` DAC2, **`8` DAC3**, `9`–`13` DAC4–8, `14` AVSS, `15` AVDD |
| `ON` | `0x8000` | `1` = enabled |

So `0x8600` = `ON`=1, `INSEL`=6 (DAC1), `OUTSEL`=0 (no pin). If you get `0x8700` you picked DAC2.

### 3.1 The trap: UREF is a single shared resource

In this project UREF was **already in use for something unrelated**. Rev A1 silicon has an erratum
where the `DACOUT` function (DAC on a pin) does not work, so `DAC3` — the *current* reference from
the multiplier — was routed out through UREF purely so it could be scoped on the nano dev board:

```c
// in PFC_App_Init(), now DELETED:
//rev A1 silicon has an errata where you cannot use the DACOUT function (DAC on a pin).
//So we are routing the DAC output through UREF as a workaround for the nano dev board.
//A2 silicon does not have this issue.
UREFCONbits.OUTSEL = 1U;
```

Setting `INSEL` to DAC1 **silently broke that**, and nothing in the build complains:

- The pin no longer shows DAC3. It shows the new *voltage setpoint*.
- Worse, it puts an external pin — and whatever is attached to it — on the node that now feeds
  `OPA1(+)`, i.e. directly on your voltage reference.

**Delete the `OUTSEL = 1U` line.** `UREF_Initialize()` already leaves `OUTSEL = 0`. DAC3 pin
observability is gone until A2 silicon; accept it, or spend a different DAC on it.

**Search your own tree for `UREFCON` before generating.** If anything writes it outside
`uref.c`, that code was built on the old `INSEL` and needs re-reading.

### 3.2 Two more things MCC leaves for you

**`nbproject/configurations.xml` is tracked but not maintained by MCC.** It updated the VS Code
source list and the cmake list, but *not* the NetBeans project — so an **MPLAB X IDE build links
without `cmp1.c`**, `CMP1_Initialize()` never runs, DAC1 stays at its reset value and the setpoint
silently never moves. Exactly the `tmr2.c` trap from the previous change. Add, mirroring `cmp3`:

```xml
<!-- in the header logicalFolder named "cmp" -->
<itemPath>mcc_generated_files/cmp/cmp1.h</itemPath>

<!-- in the cmp/src logicalFolder -->
<itemPath>mcc_generated_files/cmp/src/cmp1.c</itemPath>
```

**`DAC1DAT` powers up at 205, not 0.** `DAC1DAT = 0xCD00CD` sets both `DACLOW` and `DACDAT` to 205
(~5 % of VDD), so there is a live non-zero setpoint on `OPA1(+)` from `SYSTEM_Initialize()` until
your code zeroes it. Zero it explicitly and early.

**You do *not* need `CMP1_Calibrate()`.** `DACCTRL1`'s INL/DNL trim and `RREN` are shared across
the whole DAC module, so the existing `CMP3_Calibrate()` call already covers DAC1. A second call
writes identical bits.

---

## 4. Hand-written source edits

### 4a. `pfc_params.h` — derive the setpoint from hardware

Don't hard-code a DAC count. Derive it, so the number is traceable and a typo is a build error:

```c
// === Output Voltage Setpoint (DAC1 -> UREF -> OPA1(+)) ===
// PLACEHOLDERS - measure the real divider and AVDD on the bench and retune.
#define VOUT_TARGET_MV              400000UL    // regulated bus voltage, mV
#define VOUT_DIV_UPPER_OHM          2400000UL   // divider top leg (bus side)
#define VOUT_DIV_LOWER_OHM          10000UL     // divider bottom leg (OPA1(-) side)
#define DAC_REF_MV                  3300UL      // AVDD = DAC full-scale reference

#define VOUT_FB_MV_AT_TARGET \
    ((unsigned long long)VOUT_TARGET_MV * VOUT_DIV_LOWER_OHM \
        / ((unsigned long long)VOUT_DIV_UPPER_OHM + VOUT_DIV_LOWER_OHM))
#define VREF_DAC_FINAL \
    ((uint16_t)(VOUT_FB_MV_AT_TARGET * 4096ULL / DAC_REF_MV))

_Static_assert(VREF_DAC_FINAL >= DAC_MIN_VALUE && VREF_DAC_FINAL <= DAC_MAX_VALUE,
               "VREF_DAC_FINAL outside the DAC's guaranteed-proportional range "
               "- check VOUT_TARGET_MV / VOUT_DIV_*_OHM / DAC_REF_MV");
```

**The 64-bit intermediate is not optional.** `400000 * 10000` = 4.0e9 exceeds `UINT32_MAX`
(4.295e9 — it fits, but 10× the target voltage does not, and the *next* term overflows regardless).
It is all compile-time constant, so the `unsigned long long` costs nothing at runtime. Verify your
own numbers independently rather than trusting the macro — the arithmetic is
`Vfb = Vtarget * Rlow / (Rhigh + Rlow)`, then `code = Vfb * 4096 / AVDD`.

With the placeholders above: `Vfb` = 1659 mV, **`VREF_DAC_FINAL` = 2059**. That is 11 counts
(~8.9 mV) off AVDD/2 = 2048, chosen deliberately so **this change does not move the regulation
point** until the constants are retuned to real hardware. Pick your placeholders the same way:
reproduce the reference you are replacing, then retune as a separate, measurable step.

`DAC_MIN_VALUE` / `DAC_MAX_VALUE` (205 / 3890) are device parameters, not inventions — the ATDF
gives `DACDATAH_MIN_VALUE` 205 and `DACDATAH_MAX_VALUE` 3890. Outside that window the DAC is not
guaranteed proportional. The static assert keeps the setpoint inside it.

Pre-bias and ramp constants:

```c
// === Pre-Bias Detection ===
// Worst-case sweep time = (VREF_DAC_FINAL / STEP) * SETTLE_TICKS.
// With the values below and VREF_DAC_FINAL ~2060: 33 steps * 10ms = ~330ms.
#define PREBIAS_SWEEP_STEP          64U     // DAC counts per step
#define PREBIAS_SETTLE_TICKS        MS_TO_T2_TICKS(10)  // per step; must exceed OPA1
                                            // comp-network settling or the sweep
                                            // outruns the amp and OVERestimates
#define PREBIAS_BACKOFF_STEPS       1U      // back off after the crossing (errs low = safe)
#define PREBIAS_RAIL_EXIT_COUNTS    400U    // ADC1 counts meaning "off the low rail"

// === Vref Soft-Start Ramp ===
#define VREF_RAMP_FRAC_BITS         16U
#define SOFT_START_TIMEOUT_TICKS    (SOFT_START_TICKS * 2UL)
```

`SOFT_START_TICKS` (200 ms) is reused as the ramp duration. **Remove `SOFT_START_DUTY_INITIAL`** —
the duty clamp no longer ramps.

#### The two constants that need real thought

**`PREBIAS_SETTLE_TICKS`.** OPA1 with its comp network is a slow integrator. If the sweep steps
faster than the amp can respond, the amp is still catching up when you sample it, so the crossing
is detected *late* and the pre-bias is **over**estimated — the unsafe direction. Set this from your
actual comp network time constant, not from the 10 ms here. If in doubt go slower; the only cost is
start-up latency.

**`PREBIAS_RAIL_EXIT_COUNTS` must be measured on your board.** OPA1's low rail is not 0 V, so
"railed" is not "reads zero". Measure it (section 6 step 3) and set this to roughly 2–3× the railed
reading. The failure modes are asymmetric, so **err low**:

| Threshold | Sweep exits | Pre-bias estimate | Consequence |
|---|---|---|---|
| Too low | early | under | setpoint below real Vout → zero demand → **safe**, slightly longer ramp |
| Too high | late | over | setpoint above real Vout → **current demand step** the instant PWM enables |

`PREBIAS_BACKOFF_STEPS` biases the final answer to the safe side regardless.

### 4b. `pfc_app.h` — new state and diagnostics

Insert `PFC_STATE_PREBIAS` **between** `RELAY_WAIT` and `SOFT_START`:

```c
typedef enum {
    PFC_STATE_INIT = 0,
    PFC_STATE_STANDBY,
    PFC_STATE_RELAY_WAIT,
    PFC_STATE_PREBIAS,      // <-- new
    PFC_STATE_SOFT_START,
    PFC_STATE_RUNNING,
    PFC_STATE_FAULT,
    PFC_STATE_DEBUG
} pfc_state_t;
```

This **renumbers `SOFT_START` onward.** Saved debugger watch expressions that compare `g_pfc_state`
against a literal, and any host-side tooling that decodes the state, need updating.

```c
extern volatile uint16_t g_vref_dac;        // DAC1 code currently driving OPA1(+)
extern volatile uint16_t g_prebias_code;    // detected pre-charge level, DAC counts
extern volatile uint8_t  g_prebias_topped;  // sweep reached final without leaving the rail
```

These matter more than usual: with `OUTSEL = 0` there is **no pin** carrying the setpoint, so these
three variables are your primary window into whether the feature works at all.

### 4c. `pfc_app.c` — the setpoint owner

Add `#include "mcc_generated_files/cmp/cmp1.h"`.

**The write helper.** Use the generated `CMP1_DACDataWrite()` rather than poking `DAC1DATbits`: it
also waits out `DAC1CONbits.UPDATE`, which must be clear before the data register is writable again.

```c
static void PFC_Vref_Set(uint16_t code)
{
    if (code > VREF_DAC_FINAL)      // no path may command above the regulation target
    {
        code = VREF_DAC_FINAL;
    }
    g_vref_dac = code;
    CMP1_DACDataWrite(code);
}
```

> **On the blocking spin inside `CMP1_DACDataWrite()`:** it is bounded to a few DAC clocks, which is
> fine in the 1 kHz Timer2 tick where every caller lives. Do **not** reach for this helper from a
> fast ISR. The `DAC3` write in the 100 kHz ADC2 ISR stays a bare `DAC3DATbits.DACDAT = ...`
> register write for exactly this reason.

**Factor out the PWM enable.** It used to be inlined in the `RELAY_WAIT` exit; two different
`PREBIAS` exits now need it:

```c
static void PFC_PwmEnable(void)
{
    PG1IOCON2bits.OVRDAT = 0U;
    PG1IOCON2bits.OVRENH = 0U;
    PG1IOCON2bits.OVRENL = 0U;
    PG5IOCON2bits.OVRDAT = 0U;
    PG5IOCON2bits.OVRENH = 0U;
    PG5IOCON2bits.OVRENL = 0U;

    // The duty clamp is no longer a soft-start mechanism - the Vref ramp owns
    // that - so it goes straight to its final limit.
    g_duty_max_int = duty_max_target;

    // PG5 takes its start-of-cycle from PG1's trigger output (PG5CON SOCS = PG1,
    // PG1EVT1 PGTRGSEL = EOC), so it must be armed before PG1's first EOC.
    PG5CONbits.ON = 1U;
    PG1CONbits.ON = 1U;
    g_pfc_running = 1U;
}
```

**`PFC_App_Init()`:**
- Call `PFC_Vref_Set(0U)` **early**, right after `CMP3_Calibrate()` — this is what overrides the
  205-count POR value.
- Delete `UREFCONbits.OUTSEL = 1U;` (section 3.1).
- Delete the `soft_start_step` computation and the `soft_start_step` static.
- In the `PFC_DEBUG_MODE` branch, OPA1 is disabled so the reference is inert — park it at
  `VREF_DAC_FINAL` anyway so the chain stays measurable on the bench.

**`PFC_EnterFault()`:** add `PFC_Vref_Set(0U)`. Collapsing the setpoint as well as the PWM is what
lets the retry out of the cooldown re-measure the bus from zero.

**`PFC_StateMachine_Tick()` — `RELAY_WAIT` exit.** Move the PWM enable *out*; go measure first:

```c
case PFC_STATE_RELAY_WAIT:
    state_counter++;
    if (state_counter >= RELAY_SETTLE_TICKS)
    {
        g_pfc_state = PFC_STATE_PREBIAS;
        state_counter = 0U;
        prebias_sweep = 0U;
        prebias_settle = PREBIAS_SETTLE_TICKS;
        g_prebias_code = 0U;
        g_prebias_topped = 0U;
        PFC_Vref_Set(0U);
    }
    break;
```

**The new state.** File statics needed: `prebias_sweep`, `prebias_settle` (both `uint16_t`),
`vref_ramp_acc`, `vref_ramp_inc` (both `uint32_t`).

```c
case PFC_STATE_PREBIAS:
    // Sweep the setpoint up with PWM off and watch OPA1's output. While the bus
    // divider sits above the setpoint the (inverting) amp is pinned at its low
    // rail; the swing up marks the crossing = the pre-charge level in DAC counts.
    //
    // Nothing can deliver current meanwhile: g_pfc_running is still 0, so the
    // ADC2 ISR holds DAC3 at 0. ADC1 keeps sampling regardless, since Timer1
    // triggers it unconditionally.

    if (g_vavg_raw < VAVG_BROWN_OUT_THRESHOLD)   // line sagged; attempt is void
    {
        PFC_Vref_Set(0U);
        g_pfc_state = PFC_STATE_STANDBY;
        brown_in_count = 0U;
        state_counter = 0U;
        break;
    }

    if (prebias_settle > 0U)                     // let the amp settle
    {
        prebias_settle--;
        break;
    }
    prebias_settle = PREBIAS_SETTLE_TICKS;

    if ((uint16_t)AD1CH0DATA > PREBIAS_RAIL_EXIT_COUNTS)
    {
        uint16_t backoff = (uint16_t)(PREBIAS_BACKOFF_STEPS * PREBIAS_SWEEP_STEP);
        g_prebias_code = (prebias_sweep > backoff)
                            ? (uint16_t)(prebias_sweep - backoff) : 0U;
        PFC_Vref_Set(g_prebias_code);

        vref_ramp_acc = 0UL;
        vref_ramp_inc = ((uint32_t)(VREF_DAC_FINAL - g_prebias_code)
                            << VREF_RAMP_FRAC_BITS) / SOFT_START_TICKS;

        PFC_PwmEnable();
        g_pfc_state = PFC_STATE_SOFT_START;
        state_counter = 0U;
        break;
    }

    if (prebias_sweep >= VREF_DAC_FINAL)
    {
        // Never left the rail. Either the bus is already at/above the setpoint,
        // or the DAC1 -> UREF -> OPA1 chain is dead. ADC1 cannot tell them apart,
        // so latch a diagnostic and start anyway: there is no ramp left to do,
        // and a boost stage cannot pull the bus down. Duty sits at minimum until
        // the bus droops to target.
        g_prebias_topped = 1U;
        g_prebias_code = VREF_DAC_FINAL;
        PFC_Vref_Set(VREF_DAC_FINAL);
        PFC_PwmEnable();
        g_pfc_state = PFC_STATE_RUNNING;
        state_counter = 0U;
        brown_out_count = 0U;
        ov_count = 0U;
        break;
    }

    prebias_sweep += PREBIAS_SWEEP_STEP;
    if (prebias_sweep > VREF_DAC_FINAL) { prebias_sweep = VREF_DAC_FINAL; }
    PFC_Vref_Set(prebias_sweep);
    break;
```

**The ramp.** Replaces the duty-clamp ramp entirely:

```c
case PFC_STATE_SOFT_START:
    state_counter++;
    vref_ramp_acc += vref_ramp_inc;
    PFC_Vref_Set((uint16_t)(g_prebias_code
                    + (uint16_t)(vref_ramp_acc >> VREF_RAMP_FRAC_BITS)));

    if ((g_vref_dac >= VREF_DAC_FINAL)
            || (state_counter >= SOFT_START_TIMEOUT_TICKS))
    {
        PFC_Vref_Set(VREF_DAC_FINAL);
        g_pfc_state = PFC_STATE_RUNNING;
        state_counter = 0U;
        brown_out_count = 0U;
        ov_count = 0U;
    }
    if (PG1STATbits.FLT1EVT)    // hardware overcurrent during the ramp
    {
        PFC_EnterFault(PFC_FAULT_OVERCURRENT);
    }
    break;
```

`RUNNING` needs no per-tick setpoint write — both entry paths already set it, and writing every
tick would just add a redundant DAC update and its spin at 1 kHz.

---

## 5. Two pieces of arithmetic worth checking yourself

### Why a 16.16 accumulator instead of a flat integer step

The old duty ramp used `step = (target - initial) / SOFT_START_TICKS` in integer counts and added
`step` per tick. That truncates, and the error shows up as ramp duration: the previous change's
notes record the 500 kHz case truncating `2.495 → 2` and stretching a nominal 200 ms ramp to
~250 ms.

The Vref ramp has a worse version of the same problem, because **the start point now varies run to
run** with the detected pre-bias — so a flat integer step would give a different ramp duration on
every start. A 16.16 fixed-point accumulator fixes it:

```
inc = ((final - start) << 16) / SOFT_START_TICKS      // computed once, on entry
acc += inc                                            // each tick
code = start + (acc >> 16)
```

Check the range: the largest intermediate is `(final - 0) << 16`. For `final` = 2059 that is
~135 M, comfortably inside `uint32_t`; even a full-scale 4095 gives ~268 M. And the truncation of
`inc` itself now costs at most `SOFT_START_TICKS * (1/65536)` ≈ 0.003 counts over the whole ramp.

Worked example, cold start with `final` = 2059 and `SOFT_START_TICKS` = 200:
`inc` = `2059 * 65536 / 200` = 674693; after 200 ticks `acc` = 134,938,600, `acc >> 16` = 2059.
Exits at exactly 200 ticks. Same for `start` = 1000: `inc` = 347013, 200 ticks → 1059. Exact.

### Why `SOFT_START_TIMEOUT_TICKS` exists

`vref_ramp_inc` is an integer division, so it can come out **0** — if the pre-bias is detected
within one `PREBIAS_SWEEP_STEP` of `VREF_DAC_FINAL`, or if someone sets `PREBIAS_BACKOFF_STEPS` to
0 and the sweep tops out exactly at target. With `inc` = 0 the accumulator never advances,
`g_vref_dac` never reaches `VREF_DAC_FINAL`, and the state machine is **stranded in `SOFT_START`
forever with PWM live and the duty clamp already at maximum.**

The timeout bounds that. Keep it even if you convince yourself the arithmetic can't reach zero —
it is two lines, and the failure it prevents is the worst one in this change.

---

## 6. Verification

### Compile-time

```bash
CC="/c/Program Files/Microchip/xc-dsc/v4.00/bin/xc-dsc-gcc.exe"
DFP="$HOME/.mchp_packs/Microchip/dsPIC33AK-MP_DFP/1.2.135/xc16"
"$CC" -mcpu=33AK512MPS506 -mdfp="$DFP" -Wall -Wextra -I. -c pfc_app.c -o /tmp/x.o
```

Note `-mdfp` ends in **`/xc16`** — the compiler wants `<mdfp>/bin/c30_device.info`, which lives
under `xc16/bin/` in this pack. Pointing at the DFP root fails with a misleading
"CPU 33AK512MPS506 not recognized".

**Use `-c`, not `-fsyntax-only`, when checking for warnings.** `-fsyntax-only` does not run the
unused-function/variable analysis, so it will not show you a `soft_start_step` you forgot to remove.
(This bit us: a baseline comparison run with `-fsyntax-only` looked clean and made a pre-existing
`-Wunused-function` warning appear to be newly introduced.)

Expect:
- Clean with `PFC_DEBUG_MODE` at both `0U` and `1U`. Since the macro is a hard `#define`, flip it in
  the header to test — a `-D` on the command line will not override it.
- No new warnings. In this tree one pre-existing `-Wunused-function` for `PFC_FreqSelect_Read`
  remains with `PFC_DEBUG_MODE = 1U` (it is only called from the `#else` branch); verify against a
  pristine baseline before blaming your edit.
- The `_Static_assert` fires on inconsistent divider/target/AVDD values — confirm it is live by
  temporarily multiplying `VOUT_TARGET_MV` by 10 and checking the build fails.

**Link, don't just compile** — and build with the **MPLAB X IDE** at least once, which is the only
thing that exercises the `nbproject` edit. Confirm `cmp1.c` appears in the link map. For a
command-line link the driver needs the linker script or it silently defaults to a `30Fxxxx` target
and fails with "architecture ... is incompatible":

```bash
"$CC" -mcpu=33AK512MPS506 -mdfp="$DFP" -Wl,--script=p33AK512MPS506.gld,--local-stack,--stack=16 \
      *.o -o /tmp/test.elf -Wl,-Map=/tmp/test.map
```

### On hardware

Order matters here — step 2 is the one that separates "feature works" from "feature silently does
nothing", and it costs five minutes.

1. **Registers**, in the debugger after `SYSTEM_Initialize()` and `PFC_App_Init()`:
   `UREFCON` = `0x8600`, `AMP1CON1bits.REFEN` = 1, `AMP1CON1bits.AMPEN` = 1,
   `DAC1CONbits.DACEN` = 1, `DACCTRL1bits.ON` = 1, and `DAC1DATbits.DACDAT` = **0**, not 205.
2. **Prove the chain is alive, before trusting any of the logic.** Call `PFC_Vref_Set()` by hand
   (0 → 1024 → 2048) and confirm `OPA1(+)` follows. With `OUTSEL = 0` there is no pin, so either
   scope OPA1's output, or read UREF back through a spare ADC channel — **every ADC core exposes it
   as `ADnAN7` ("Uref Input")**, which is the cheapest internal readback available.
   A dead chain presents as `g_prebias_topped = 1` on every start, which is indistinguishable from
   a legitimately pre-charged bus. Rule it out now.
3. **Measure `PREBIAS_RAIL_EXIT_COUNTS`.** Setpoint at 0, bus charged, record `AD1CH0DATA` — that is
   OPA1's low rail. Set the constant to ~2–3× it, rebuild. See the asymmetry table in section 4a.
4. **Cold start, no pre-charge.** `g_pfc_state` walks
   `STANDBY → RELAY_WAIT → PREBIAS → SOFT_START → RUNNING`. Expect `g_prebias_code` ≈ 0 and
   `PREBIAS` to last about one `PREBIAS_SETTLE_TICKS` (the amp swings up on the first step). Scope a
   clean ~200 ms voltage ramp, bus following without overshoot.
5. **Pre-charged start — the actual feature.** Charge the bus to ~50–70 % of target from an external
   supply, then start. Expect `g_prebias_code` to land near the DAC code for the applied voltage
   (cross-check by hand against the divider), a correspondingly shorter ramp, and **no inrush step**
   at PWM enable. Compare the input-current trace against a pre-change build — this is the headline
   result and the only one that proves the feature earns its complexity.
6. **Bus above target.** Charge above `VOUT_TARGET_MV` and start: expect `g_prebias_topped = 1`, a
   jump straight to `RUNNING`, duty parked at minimum, no fault, no PWM activity while the bus is
   high, and regulation picking up as it bleeds down.
7. **Sweep abort.** Drop the AC input during `PREBIAS`: must return to `STANDBY` with the setpoint
   back at 0, and must *not* proceed to PWM enable.
8. **Fault path.** Force an overcurrent trip. `DAC1DATbits.DACDAT` = 0 throughout `FAULT`, stays 0
   across the 5 s cooldown, and the `STANDBY` re-arm runs a fresh sweep.
9. **Unchanged behaviour.** RC8 fast-tick edge still every 10 µs with the pulse well inside budget
   (all the new work is in the 1 kHz tick), RD0 heartbeat at 1 Hz, brown-in still ~600 ms.

---

## 7. Known issue carried forward, not fixed here

**OV detection polarity is probably inverted — verify it on your board.**

`PFC_STATE_RUNNING` tests:

```c
if ((uint16_t)AD1CH0DATA > VOUT_OV_THRESHOLD)   // "Vout too high"
```

But ADC1 CH0 reads **OPA1's output**, not Vout — an inverting, RC-compensated error signal. Under
that polarity:

- Vout **rises** → divider at `OPA1(-)` rises → OPA1 output **falls**.
- So a railed-**high** `AD1CH0DATA` means Vout is far **below** target.

The check therefore behaves as an *undervoltage* trip wearing an overvoltage label. In `RUNNING` a
load-step sag would rail the amp high and fire a spurious "overvoltage" fault.

This predates the change (the 2026-07-10 verbose devlog already flagged "verify polarity during
bring-up") and is **not** made worse by it: the check only runs in `RUNNING`, so neither the sweep
nor the ramp can trip it. But a software setpoint makes the underlying design question sharper —
`AD1CH0DATA` is a compensated error that parks near mid-scale in steady state regardless of the
actual bus voltage, so it is a poor OV proxy at any polarity.

**Bench test that settles it:** in `RUNNING`, raise the bus slightly with an external supply and
watch `AD1CH0DATA`. If it *falls*, the comparison is inverted and OV is not protecting anything.
The durable fix is a direct Vout sense on its own ADC channel rather than inferring it from the
error amp. Fast protection is unaffected either way — it is hardware: the CMP3 → PCI overcurrent
latch with cycle-by-cycle blanking.

---

## 8. Summary of files touched

| File | Change | Who |
|---|---|---|
| `pfc_params.h` | setpoint derivation + static assert, pre-bias constants, ramp constants, `SOFT_START_DUTY_INITIAL` removed | you |
| `pfc_app.h` | `PFC_STATE_PREBIAS` inserted (renumbers later states), three diagnostic externs | you |
| `pfc_app.c` | `cmp1.h` include, `PFC_Vref_Set()`, `PFC_PwmEnable()`, new `PREBIAS` state, `SOFT_START` reworked to ramp Vref, setpoint zeroed in init and in `PFC_EnterFault()`, stale `OUTSEL = 1U` deleted, `soft_start_step` removed | you |
| `nbproject/configurations.xml` | `cmp1.h` / `cmp1.c` added | **you, by hand** |
| `mcc_generated_files/cmp/cmp1.*` | new | MCC |
| `mcc_generated_files/uref/src/uref.c` | `UREFCON` `0x8800` → `0x8600` | MCC |
| `mcc_generated_files/opa/src/opa1.c` | `AMP1CON1bits.REFEN = 1` | MCC |
| `mcc_generated_files/system/src/system.c` | `CMP1_Initialize()` + include | MCC |
| `.vscode/*.mplab.json`, `cmake/**` | source lists | MCC |

`pfc_isr.c` is **not** touched. The 100 kHz ADC2 ISR and the switching-frequency ADC3 ISR are
unchanged — all of this lives in the 1 kHz Timer2 tick.
