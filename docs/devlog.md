# PFC Controller Development Log

## 2026-07-10 — Initial firmware implementation

### Goal
Implement application firmware for dsPIC33AK512MPS506 PFC controller mimicking TI UCC2818-EP functionality. Analog compensation (OPA1 = voltage error amp, OPA3 = current comp), digital multiplier, ADC-to-PWM translation.

### Decisions made
- **Single-phase only** — draw.io page 1/3 (2-phase interleaved) is deprecated; page 2 is the reference
- **ADC2 ISR is the master** — performs the multiplier computation (IAC x Verr / VAVG^2) and writes DAC3
- **ADC3 ISR handles ADC-to-PWM** — reads OPA3 output, maps linearly to PG1DC duty cycle
- **VAVG^2 computed at 10 kHz** (Timer1 callback) — acceptable because RMS voltage changes slowly vs switching frequency
- **Frequency selection via ADC4 CH1** — 20 bands (25–500 kHz in 25 kHz steps), resistor divider, validated at startup with guard bands for 1% tolerance + noise
- **+1 offset in VAVG path** — prevents divide-by-zero in 1/VAVG^2 feedforward
- **Soft-start ramps duty cycle limit** — OPA1 Vref may be DAC-controlled in future (hook in code)

### Files created
- `pfc_params.h` — all constants, thresholds, frequency/period lookup table
- `pfc_app.h` — state enum, fault codes, shared variable externs, prototypes
- `pfc_isr.c` — ADC2 ISR (multiplier), ADC3 ISR (duty cycle), TMR1_TimeoutCallback (scheduler)
- `pfc_app.c` — init, freq select, state machine, fault handling, relay control
- `main.c` — modified to call PFC_App_Init() and PFC_App_Background()

### Issues encountered
- **Linker error: multiple definition of `_T1Interrupt`** — The Timer1 MCC driver does NOT declare its ISR as `__attribute__((weak))` unlike the ADC drivers. It uses a callback pattern instead. Fix: override `TMR1_TimeoutCallback()` (which IS weak) instead of `_T1Interrupt`.

### State machine
```
INIT → STANDBY → RELAY_WAIT → SOFT_START → RUNNING → FAULT (cooldown → STANDBY)
```

### ADC bit width clarification
- MCC comments say "ACCNUM 4 samples, 13 bits result" but this is misleading
- MODE=0b00 = "Single sample initiated by TRG1SRC trigger" — only one conversion per trigger
- ACCNUM field is only used when MODE selects multi-sample/accumulation modes
- ADC produces 12-bit results (0–4095) — no MCC changes needed
- Updated all code to use 12-bit math (ADC_SHIFT=12, ADC_MAX=4095, freq band scaling for 4096 range)

## 2026-07-22 - Debug mode and ADC4 trigger fix

### Issues found
- ADC4 CH0 (VAVG) has same trigger issue as CH1: TRG1SRC=0 means software trigger doesn't work
- State machine blocks DAC3 testing (needs 850ms of valid VAVG before multiplier runs)

### Changes
- Added `AD4CH0CON1bits.TRG1SRC = 1U` in PFC_App_Init() (alongside existing CH1 fix)
- Added `PFC_DEBUG_MODE` define in pfc_params.h (set to 1 for bench testing)
- Debug mode bypasses state machine: sets g_pfc_running=1, starts PWM timebase with output forced low, enables ADC triggering immediately

### Test procedure (debug mode)
1. Verify heartbeat LED (RD0) blinks - Timer1 running
2. Watch g_vavg_raw in debugger - ADC4 CH0 working
3. Scope DAC3 output (RA1) - should track RB2 input shape
4. All with PWM output safely held low

### Next steps
- Compile clean build
- Add source files to MPLAB X project if not auto-detected
- Hardware bring-up: start at low frequency (25 kHz), verify each subsystem
- Tune thresholds in pfc_params.h to match actual resistor divider ratios
- Determine if soft-start uses DAC-controlled Vref or external RC ramp

## 2026-12-03 - Two-rate scheduler: Timer1 fast (10us), Timer2 slow (1ms)

Full reproduction recipe for another project: `docs/timer2-slow-task-migration.md`.

### Goal
Timer1 was speeding up from 25us to 10us for faster control-loop sampling, but it was
also carrying the state machine and the 1/VAVG^2 divide. Split the two rates: Timer1
keeps only the ADC software triggers, a new Timer2 at 1ms owns all slow work.

### Decisions made
- **Timer2 added in MCC at 1ms (1 kHz)**, Timer1 requested period 25us -> 10us
  (`PR1` 2499 -> 999, `PR2` = 99999; timer peripheral clock is 100 MHz)
- **State machine, heartbeat and 1/VAVG^2 move to `TMR2_TimeoutCallback`** — overriding
  the weak callback, same pattern as Timer1, not `_T2Interrupt`
- **`VAVG_UPDATE_DECIMATION` removed** — the 1ms tick is already the intended 1 kHz
  feedforward rate, so the decimation counter had no job left
- **VAVG (ADC4 CH0) sampling stays in Timer1** at 100 kHz — keeps all four software
  triggers in one burst and guarantees Timer2 a fresh value
- **Timer1 priority raised to 3** (`IPC6bits.T1IP` in `PFC_App_Init()`, next to the ADC
  priorities). MCC leaves both timers at 1, and at equal priority Timer1 cannot preempt
  Timer2 — the 1ms divide + state machine would have delayed the 10us tick. Timer2 stays
  at 1; priority 0 disables the interrupt on dsPIC33, so Timer1 had to move up
- **OV debounce is now 3ms / 3 samples** (was 25 samples inside 1ms). Fast protection is
  hardware: CMP3 -> PCI overcurrent latch and the OPA1 analog loop
- **Timing constants are now derived** from `TMR2_TICK_US` via `MS_TO_T2_TICKS(ms)`, so a
  future tick-rate change is one edit instead of seven recomputed literals

### Issues encountered
- **Tick period was mislabelled all along.** `pfc_params.h` and `pfc_isr.c` both said
  "40us / 25 kHz" but MCC had Timer1 at 25us / 40 kHz — transposed. Every timeout was
  running at 0.625x its label: brown-in 375ms not 600ms, fault cooldown 3.1s not 5s,
  heartbeat 313ms not 500ms. Resolved by honouring the labelled millisecond values, so
  these durations all got longer in real time. Worth measuring on bring-up.
- **ADC2 ISR rate comment was wrong.** It claimed "switching frequency, up to 500 kHz,
  400 cycle budget". `AD2CH0CON1` TRG1SRC is a software trigger — ADC1/2/4 all fire from
  the Timer1 callback, so ADC2 runs at the Timer1 rate (now 100 kHz, ~2000 cycles). Only
  ADC3 is PWM-triggered (`AD3CH0CON1` TRG1SRC = PWM1 Trigger1), so the tight budget note
  belonged there. This is the easiest thing to mis-assume when reading the ISRs.
- **A comment was swallowing the line below it.** The note above the ADC triggers ended in
  a trailing backslash, which splices the next line into the `//` comment (line splicing
  runs before comment removal). It compiled but warned under `-Wcomment`.
- **`nbproject/configurations.xml` is tracked but not maintained by MCC.** MCC added
  `tmr2.c` to `.vscode/*.mplab.json` and the generated cmake list, but not to the NetBeans
  project — an MPLAB X IDE build would have linked without Timer2. Added by hand.
- **Syntax-checking from the shell needs `-mdfp=<DFP>/xc16`**, not the DFP root: the
  compiler wants `<mdfp>/bin/c30_device.info`, which lives under `xc16/bin/` in this pack.
  Pointing at the root fails with a misleading "CPU 33AK512MPS506 not recognized".

### Soft-start note
`soft_start_step` divisor dropped 5000 -> 200, so its integer truncation is coarser. At
100 kHz the ramp lands in ~206ms; at 500 kHz the step truncates 2.495 -> 2 and the ramp
stretches to ~250ms. Pre-existing behaviour, not introduced here. Accumulate a fractional
remainder if the ramp duration ever needs to be exact.

### Next steps
- Scope RC8: rising edge every 10us, pulse well under 10us (ADC2 ISR budget check)
- Confirm RD0 heartbeat at 1 Hz, not ~50x that
- Measure the state transition times — they changed, see above
