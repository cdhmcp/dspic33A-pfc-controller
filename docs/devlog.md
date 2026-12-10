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

## 2026-12-09 - Software-controlled OPA1 reference: Vref soft-start + pre-bias detect

Full reproduction recipe for another project: `docs/vref-softstart-prebias.md`.

### Goal
OPA1's (+) input was hard-wired to AVDD/2, so soft-start could only ramp the *duty clamp* —
which bounds how hard the stage pushes but not where the loop regulates to. On a pre-charged
bus the error amp still woke up with full-scale error and slammed into the clamp. MCC now
routes DAC1 -> UREF -> OPA1(+), so the setpoint is a software value. This closes the
2026-07-10 open question "determine if soft-start uses DAC-controlled Vref or external RC ramp".

### Decisions made
- **Pre-bias is actively detected**, not just tolerated. A plain ramp from zero is already
  pre-bias safe for free (setpoint below Vout -> inverting amp railed low -> Verr=0 -> DAC3=0
  -> duty at min), but it spends an unknown part of the ramp climbing through voltage the bus
  already has. New `PFC_STATE_PREBIAS` sweeps DAC1 up with PWM off, finds where OPA1 leaves
  its low rail, and starts the ramp there — so soft-start takes the same time either way
- **The Vref ramp is the only soft-start mechanism.** Duty clamp jumps straight to
  `duty_max_target` in the new `PFC_PwmEnable()`; `soft_start_step` and
  `SOFT_START_DUTY_INITIAL` are gone
- **Setpoint is derived, not a bare count** — `VREF_DAC_FINAL` from `VOUT_TARGET_MV`, the
  divider legs and `DAC_REF_MV`, with a `_Static_assert` keeping it inside the DAC's
  guaranteed-proportional 205..3890 window. Placeholders give 2059, i.e. 11 counts (~8.9 mV)
  off AVDD/2, so **this commit does not move the regulation point** until retuned to real
  hardware
- **16.16 accumulator for the ramp**, not a flat integer step. The start point now varies run
  to run with the detected pre-bias, so a flat step would give a different ramp duration on
  every start. Fixes the truncation noted in the 2026-12-03 entry rather than inheriting it
- **UREF pin output stays off** (`OUTSEL = 0`) — nothing loads the reference node
- **Sweep topping out without leaving the rail starts anyway** at the final setpoint, with
  `g_prebias_topped` latched. The bus being already at/above target and the Vref chain being
  dead are indistinguishable from ADC1, and a boost stage cannot pull the bus down, so
  faulting would log a fault on a perfectly normal restart into a charged bus

### Issues encountered
- **The MCC change silently broke the DAC3 scope workaround.** `UREFCONbits.OUTSEL = 1U` in
  `PFC_App_Init()` was the A1-silicon DACOUT errata workaround for watching DAC3 (the current
  reference) on a pin. Moving `UREFCON.INSEL` from DAC3 to DAC1 meant that line published the
  *voltage setpoint* instead — and put an external pin on the node feeding OPA1(+). Line
  deleted; `UREF_Initialize()` already leaves `OUTSEL = 0`. **DAC3 pin observability is gone
  until A2 silicon.** UREF is one shared resource: check for stray `UREFCON` writes before
  changing `INSEL`
- **`nbproject/configurations.xml` missing `cmp1.c` / `cmp1.h`** — MCC updated the VS Code and
  cmake source lists but not the NetBeans project, so an MPLAB X IDE build would link without
  DAC1, `CMP1_Initialize()` would never run and the setpoint would silently never move. Added
  by hand. Identical trap to `tmr2.c` in the 2026-12-03 entry; assume MCC will do it again
- **`DAC1DAT` powers up at 205, not 0** (`0xCD00CD` sets DACLOW and DACDAT), so there was a
  live ~5%-of-VDD setpoint on OPA1(+) from `SYSTEM_Initialize()`. Now zeroed explicitly early
  in `PFC_App_Init()`
- **`CMP1_Calibrate()` deliberately not called.** `DACCTRL1`'s INL/DNL trim and `RREN` are
  shared across the whole DAC module, so the existing `CMP3_Calibrate()` already covers DAC1
- **Hang risk found in review, guarded.** `vref_ramp_inc` is an integer division and can come
  out 0 (pre-bias detected within one sweep step of final, or `PREBIAS_BACKOFF_STEPS` set to
  0), which would strand `SOFT_START` forever with PWM live and the duty clamp at maximum.
  `SOFT_START_TIMEOUT_TICKS` (2x the ramp) snaps to final and moves on
- **`-fsyntax-only` does not run the unused-function/variable analysis.** A baseline comparison
  run that way looked clean and made a pre-existing `-Wunused-function` for
  `PFC_FreqSelect_Read` (only called from the `#else` of `PFC_DEBUG_MODE`) appear newly
  introduced. Use `-c` when checking warnings
- **Command-line linking needs `-Wl,--script=p33AK512MPS506.gld`** or the driver defaults to a
  `30Fxxxx` target and fails with "architecture ... is incompatible with 30Fxxxx output"

### State machine
```
INIT → STANDBY → RELAY_WAIT → PREBIAS → SOFT_START → RUNNING → FAULT (cooldown → STANDBY)
                                  ↓                      ↑
                              (sag → STANDBY)   (topped out, skips ramp)
```
`PFC_STATE_PREBIAS` was **inserted** after `RELAY_WAIT`, which renumbers `SOFT_START` onward —
saved debugger watch expressions comparing `g_pfc_state` against a literal need updating.

### Constants needing bench measurement before this is trusted
- **`PREBIAS_RAIL_EXIT_COUNTS`** (default 400) — OPA1's low rail is not 0 V. Measure
  `AD1CH0DATA` with the setpoint at 0 and the bus charged, set to ~2-3x that. Err **low**: too
  low exits the sweep early -> setpoint under real Vout -> zero demand, safe. Too high exits
  late -> setpoint over Vout -> current demand step at PWM enable. `PREBIAS_BACKOFF_STEPS`
  biases the result safe either way
- **`PREBIAS_SETTLE_TICKS`** (default 10ms/step, ~330ms worst-case sweep) — must exceed the
  OPA1 comp-network settling time, or the sweep outruns the amp and *over*estimates the
  pre-bias, which is the unsafe direction. Set it from the actual comp network, not this default
- **`VOUT_TARGET_MV` / divider legs / `DAC_REF_MV`** — placeholders chosen to reproduce AVDD/2

### Carried forward, still not fixed
**OV detect polarity.** `AD1CH0DATA > VOUT_OV_THRESHOLD` reads OPA1's *output* — an inverting
compensated error signal — so a railed-high reading means Vout far **below** target. The check
behaves as an undervoltage trip labelled as overvoltage, and a load-step sag in RUNNING would
fire a spurious OV fault. Flagged since 2026-07-10 and deliberately out of scope here: it
cannot trip during the new sweep or ramp (the check only runs in RUNNING), and flipping the
comparison on an unverified board-level polarity would swap a latent bug for an active one.
A software setpoint does sharpen the underlying problem though — `AD1CH0DATA` parks near
mid-scale in steady state regardless of bus voltage, so it is a poor OV proxy at any polarity.
The durable fix is a direct Vout sense on its own ADC channel. Bench test to settle it: in
RUNNING, raise the bus slightly and watch `AD1CH0DATA` — if it falls, the comparison is
inverted. Fast protection is unaffected; that is the hardware CMP3 -> PCI latch.

### Next steps
- **Prove the DAC1 -> UREF -> OPA1(+) chain before anything else.** With `OUTSEL = 0` there is
  no pin: read UREF back via a spare ADC channel (every core exposes it as `ADnAN7`, "Uref
  Input") or scope OPA1's output. A dead chain presents as `g_prebias_topped = 1` on every
  start, indistinguishable from a legitimately charged bus
- Measure the two constants above, then retune the divider constants to real hardware
- Pre-charged start vs a pre-change build, input-current trace side by side — the headline
  result, and the only thing that proves the sweep earns its complexity
- Build once from the MPLAB X IDE (not just VS Code) to exercise the `nbproject` edit

## 2026-12-10 - Serial program-flow trace over the Curiosity Nano CDC port

Full reproduction recipe for another project: `docs/serial-trace.md`.

### Goal
Everything interesting in this firmware happens inside the 1 kHz Timer2 ISR, and the only
observables were a heartbeat LED, RC8 as an ISR-timing marker, and debugger watch
expressions. The 2026-12-09 entry lists three things that a watch window answers badly or
not at all: whether the pre-bias sweep found the bus or topped out, how long each state
actually dwells, and what the loop was doing in the tick before a fault. The Curiosity Nano
has a USB CDC bridge wired to two unused pins, so all of that becomes a terminal log for
~3.5 KB of flash and no extra hardware.

### Decisions made
- **Pins come from the board guide, not from assumption.** Table 4-4 of
  DS70005634 (`docs-not-tracked/`): **RC10 = dsPIC TX** (to debugger CDC RX),
  RC11 = dsPIC RX. Both were free — `TRISC = 0x0EFF` left them as inputs and only
  RC3/RC8/RD0 were claimed. **TX only**, so RC11 stays unconfigured
- **`PFC_TRACE_*`, deliberately not `PFC_DEBUG_*`.** `PFC_DEBUG_MODE` already means
  "bypass the state machine and force test values". Two knobs with `DEBUG` in the name,
  one of them safety-relevant, is a mix-up waiting to happen
- **Compile-time levels only** (0/1/2). Verbose format strings and call sites preprocess
  away at level 1, so they cost no flash. A runtime level would have kept every string
  resident and added a branch per call site
- **Two-stage, and no critical sections anywhere.** The producer is the 1 kHz tick and
  MCC's `UART1_Write()` blocks on a full FIFO, so the ISR only stores a 12-byte record
  into a lock-free SPSC ring; all formatting and the UART pump run in
  `PFC_App_Background()`. Nothing disables interrupts, so the 10us Timer1 tick cannot
  acquire jitter from a debug feature. Three properties make the ring safe and all three
  are load-bearing (one writer per index, power-of-two masking, payload stored before the
  volatile head is published) — they are commented as such in `pfc_trace.c`
- **One hook for all state transitions**, not twelve. `PFC_StateMachine_Tick()` snapshots
  `g_pfc_state` on entry and diffs on exit. A new transition or a whole new state cannot
  be added without being traced, and there is no row of near-identical calls to drift
- **`PFC_STATE_COUNT` / `PFC_FAULT_COUNT` appended** to the enums purely so the name
  tables can be `_Static_assert`ed against them. Appending renumbers nothing, so unlike
  the `PFC_STATE_PREBIAS` insertion on 2026-12-09 this does not invalidate saved watch
  expressions. A state added without a name string now fails the build
- **Pre-bias top-out is traced at level 1, not 2.** Per the previous entry it is
  indistinguishable from a dead `DAC1 -> UREF -> OPA1(+)` chain, which makes it the single
  most important line during bring-up
- **Backpressure, not truncation.** A line is only formatted when 128 bytes of ring are
  free, so a half-line never reaches the terminal. Over budget, the event queue drops and
  counts, and reports `!! trace dropped N events`. The control loop is never stalled
- **Telemetry is forced on at level 1 when `PFC_DEBUG_MODE` is set**, because that mode
  parks in `PFC_STATE_DEBUG` and produces no transitions — otherwise a debug-mode session
  would print the banner and go silent

### Issues encountered
- **XC-DSC for dsPIC33A has a 32-bit `int`** (verified: `sizeof(int)==4`,
  `sizeof(long)==4`, `sizeof(short)==2`). This is the opposite of xc16 on 33C/33E/PIC24
  and it inverts the usual hand-rolled-formatter hazard: because `uint16_t` promotes to a
  32-bit `int` and `uint32_t` is already int-sized, a single `va_arg(ap, unsigned int)`
  reads both correctly and **no `%l` modifier is needed at all**. The planned
  16-bit-truncation workaround was unnecessary. Copying this formatter to a 16-bit part
  without revisiting that would silently truncate every 32-bit value
- **MCC's dsPIC33A UART driver is polling-only.** The `dspic33a-uart` module ships one
  `uart_polling.c` template and leaves `TransmitInterruptEnable` as `NULL` — there is no
  interrupt-driven variant to select, and `UART1_Write()` spins on a full TX FIFO. Hence
  the firmware doing its own buffering, and `UART1_IsTxReady()` gating every single write
- **The CDC bridge needs DTR asserted** (guide section 3.1.3.4) or the debugger does not
  pass data at all. A correct build with a terminal that does not assert DTR looks exactly
  like a broken build. Tera Term and Data Visualizer are fine; it is worth checking first
- **ISRs are already running during `PFC_App_Init()`.** `SYSTEM_Initialize()` calls
  `INTERRUPT_GlobalEnable()` before `PFC_App_Init()`, so Timer2 is ticking while the
  banner is being written. Harmless here — the banner writes straight to the UART and
  bypasses the ring, and the state machine sits in its no-op `INIT` case — but it is why
  the INIT -> STANDBY / INIT -> DEBUG handoff is logged explicitly: the single diff hook
  only sees transitions made *inside* the tick, and that one happens in `PFC_App_Init()`
- **`nbproject/configurations.xml` needed hand editing again** — third time, after
  `tmr2.c` (2026-12-03) and `cmp1.c` (2026-12-09). Added `pfc_trace.c`/`.h` plus the four
  MCC `uart/` files. Omitting `uart1.c` links clean and then prints nothing, because
  `UART1_Initialize()` never runs. The VS Code fileSet picks up root-level `*.c`/`*.h` by
  glob, so only the NetBeans project needs touching. **Assume MCC will do this again**
- **`PFC_TRACE_LEVEL` is `#ifndef`-guarded** so `-DPFC_TRACE_LEVEL=n` can override it
  without editing the file. That is what made the level matrix below cheap to check
- **MCC always sets `RXEN = 1`, and no MCC setting can stop it.** The generator template
  line is a bare `${rxEnableBit} = 1;` with no conditional
  (`dspic33a-uart/1.1.3/.../uart_polling.c.ftl` line 108). MCC's RXEN option only feeds
  the `U1CON` register word — where it correctly resolves to 0 — and the template then
  overrides it three lines later. So `U1CONbits.RXEN = 0U;` in `PFC_App_Init()` is
  permanent by design, not a workaround for a misconfiguration, and regeneration brings
  the problem back every time. Commented in the source as load-bearing so it does not
  get deleted as redundant cleanup. In application code, not `uart1.c`, which is
  regenerated — same pattern as the existing `AD4CH0CON1bits.TRG1SRC` and `DAC1DAT`
  fixups in that function
- **Found en route: an unmapped PPS input is *not* floating.** `U1RXR` resets to all
  `1`s, which ties the input to VSS (family data sheet section 11.4.6). With RX unmapped
  and RXEN set, the receiver saw a permanently low line — a continuous break/start
  condition — and sat latching FERIF/RXBKIF/RXFOIF. Moot now that RC11 is mapped and
  pulled up (the line idles high), but it is the reason the first `RXEN` patch landed,
  and worth knowing for any other unmapped-but-enabled peripheral input
- **The dsPIC33A baud divisor is `Fosc / BRG`**, not the `Fosc / (16 x (BRG+1))` form
  used on the 16-bit parts. MCC's `U1BRG = 868` off the 100 MHz peripheral clock gives
  115207.4 baud, +0.006% error. Worth knowing before hand-checking a BRG value against
  a 16-bit family reference, which is what the online docs search surfaces first
- **No `ANSELC` / `ANSELD` on this part** — only `ANSELA` and `ANSELB` exist, so PORTC
  is digital-only and RC11 needed no analog de-configuration before being used as a
  digital input with a pull-up. Do not assume the `ANSELx` sweep that `PINS_Initialize()`
  does for PORTA/B has an equivalent for PORTC/D

### RC11 / U1RX: wire the pin, do not arm the receiver
Follow-up decision, after the `RXEN` finding above raised the question of whether to
configure RC11 at all given there is no plan to use RX. Three separable calls:

- **Weak pull-up on RC11: yes, unconditionally.** The board guide (3.1.3.4) recommends
  it for the pin wired to the debugger's CDC TX, which is not driven until the host
  opens the port. RC11 was a floating digital input before this (`TRISC` bit 11 = 1,
  `CNPUC` bit 11 = 0)
- **Map `U1RX` -> RC11: yes.** Costs one SFR write (measured: **+12 bytes of code at
  every trace level, RAM unchanged**). RC11 is hardwired to the CDC TX line and cannot
  usefully be anything else on this board. The real argument is local: every MCC round
  trip in this project has required hand-editing `nbproject/configurations.xml`, three
  times out of three, so doing the pin work now makes a future command interface a pure
  firmware change
- **`RXEN = 1`: no.** Nothing drains the RX FIFO, and the debugger bridges whatever is
  typed in the terminal, so an enabled receiver would fill its 8-deep FIFO and latch
  RXFOIF — after which `UART1_ErrorGet()` reports permanent overruns. Dead state that
  lies about the health of the link, which is the same genre as the live `DAC1DAT` at
  205 and the `UREFCON.OUTSEL` node from the previous entry. Enabling it later is
  `RXEN = 1` plus a reader in `TRACE_Service()`

Verified MCC output: `RPINR13bits.U1RXR = 0x2C` (RP44 = RC11), `CNPUC` `0x0008` ->
`0x0808`, `TRISC` unchanged at `0x0AFF`, no new files, still no UART interrupt enable
anywhere. PPS writes are now wrapped in `PINS_PPSUnlock()`/`PINS_PPSLock()` (macros on
`RPCONbits.IOLOCK`), so PPS ends up locked after init.

- **MCC also set `LATC` bit 10, unprompted — and it is right to.** RC10's output latch
  now idles high before `UART1_Initialize()` runs, acting on the note in `uart1.c`
  ("set LAT bit corresponding to TxPin as high before UART initialization"). UART idle
  is the mark state, so this removes a window between `PINS_Initialize()` and the UART
  being enabled where TX sat low and the receiving end could read a start bit or break
- **First MCC change in this project that needed no `nbproject/configurations.xml`
  edit** — no new files were generated, only register values changed. Checked rather
  than assumed: all 72 `itemPath` entries still resolve and no uart file on disk is
  unregistered

### Measured cost
XC-DSC v4.00 at `-O1`, summed over the allocated-executable and NOBITS sections:

| | code | RAM |
|---|---|---|
| `pfc_trace.c` level 0 | **0 B** | **0 B** |
| `pfc_trace.c` level 1 | 3380 B | 714 B |
| `pfc_trace.c` level 2 | 3460 B | 714 B |
| `pfc_app.c` level 0 | 1188 B (baseline) | 56 B |
| `pfc_app.c` level 1 | 1312 B (+124) | 56 B |
| `pfc_app.c` level 2 | 1464 B (+276) | 60 B |

Level 0 is genuinely free: `pfc_trace.o` is empty and `pfc_app.o` returns to baseline.
The 714 B is 512 (character ring) + 192 (16 records x 12 B) + 10 (indices).

Checked: all three levels x `PFC_DEBUG_MODE` 0 and 1 compile with `-Wall -Wextra` and no
new warnings, and a full 28-source link against the real generated `uart1.c` succeeds at
all three levels. The generated pin mapping, BRG value and interrupt-enable state were
read back and verified rather than assumed — see `docs/serial-trace.md` section 2.

### Bandwidth
115200 8N1 is 11.5 bytes per 1 ms tick, and the CDC has **no flow control**. Worst case is
the level-2 pre-bias sweep at ~4 bytes/ms. **Nothing may print every tick** — a 1 kHz line
of any length overruns immediately. Budget table in `docs/serial-trace.md` section 5.

### Telemetry as an in-place status line
Added after first use on the bench: at 5 Hz the scrolling `RUN ...` line pushed the
~10-line boot banner off a 24-line terminal in about three seconds, and the banner
(build stamp, frequency, dead time, `VREF_DAC_FINAL`, the `PFC_DEBUG_MODE` warning) is
exactly what you want visible while probing.

- **`PFC_TRACE_STATUS_LINE` (default 1)** writes the telemetry line with a bare `CR` and
  no newline, so each sample overwrites the previous one. Banner and state transitions
  stay on screen with one live line below them. Set it to 0 for the old scrolling
  behaviour — verified **byte-identical** to the pre-change build at every level, so it
  is a real escape hatch, not an approximation
- **No ANSI escape codes.** `\r` plus a counted run of spaces does the same job as
  `\r\x1b[K` and survives capture to a log file and terminals without VT100 handling
  (MPLAB Data Visualizer among them). What makes this work is that the telemetry fields
  are fixed-width: every value is bounded (12-bit ADC/DAC codes ≤ 4095, `ffwd` ≤ 32767,
  `duty = PG1DC >> 4` ≤ 15999), so a new sample always fully covers the old one and no
  erase is needed for status-over-status
- **The erase width is measured, not a constant.** A `#define` would rot the first time
  someone edited the format string, so a counting sink records the actual emitted length
- **Only steady-state telemetry is in-place.** The pre-bias sweep and soft-start ramp
  output still scrolls — those are sequences you read back, not values you watch. They
  cannot coincide with telemetry anyway, since it only runs in RUNNING/DEBUG
- **`PFC_TRACE_LINE_RESERVE` raised 128 -> 192.** Worst case is now
  `TRACE_ID_PREBIAS_TOP`'s two lines (~101 bytes) preceded by a `StatusClear()` (~57).
  Those two cannot currently coincide — leaving RUNNING always emits a STATE line first,
  which clears the status — but a buffer bound that rests on a state-machine argument is
  the kind of thing that breaks later. 64 bytes of a 512-byte ring to not need the argument
- Cost: **+148 bytes code, +4 bytes RAM** at levels 1 and 2; still **+0** at level 0

Confirmed by a whole-image link of all six `PFC_TRACE_LEVEL` x `PFC_TRACE_STATUS_LINE`
combinations (26 C sources + 2 assembly sources, `-O1 -Wall -Wextra`, the real linker
script). This is a different measurement from the per-object table above — totals from
the linker's own memory report, not section sums of one `.o`:

| cfg | program | data |
|---|---|---|
| level 0, status 0 | 20428 | 168 |
| level 0, status 1 | 20428 | 168 |
| level 1, status 0 | 23956 | 882 |
| level 1, status 1 | 24104 | 886 |
| level 2, status 0 | 24188 | 886 |
| level 2, status 1 | 24336 | 890 |

Level 0 is identical at both status settings, which is the real check that the status
code sits inside the level guard rather than merely being unreachable. The RAM deltas
against level 0 reconcile with the per-object table: 714 B at level 1 is `pfc_trace.o`'s
714 with no change in `pfc_app.o`, and 718 B at level 2 is that same 714 plus the 4 B
`pfc_app.o` gains at level 2 for the soft-start decimator.

Two notes on the out-of-IDE harness, since reconstructing it cost more time than the
change did (recipe now in `serial-trace.md` section 10): `-mdfp` must point at the pack's
**`xc16` subdirectory**, and the object list needs `dmt_asm.s`, which is where
`_DMT_Calibrate` is defined — `dmt.c` calls a function that exists only in assembly.
Take the flags from `cmake/.../rule.cmake` instead of reconstructing them.
- Needs a terminal >= 56 columns. Narrower and the line wraps, after which the CR no
  longer returns to its start. Not worth guarding in code, but it is in the docs
- Worth knowing before reaching for a rebuild: the banner was never actually *lost*, just
  scrolled. Terminal scrollback has it, and Tera Term `File -> Log...` captures the whole
  session — worth doing on a bring-up run regardless

### Next steps
- Open the terminal and confirm the banner on reset — this also settles whether the DFP
  version mismatch warning (`v1.2.135` pinned, MCC suggests `v1.3.185`) matters
- Confirm the status line behaves: banner + `STATE INIT -> DEBUG` should stay put while
  the `RUN ...` line updates in place. Then force a fault in RUNNING
  (`PFC_DEBUG_MODE = 0`) and check the `STATE RUNNING -> FAULT (...)` line lands cleanly
  with no leftover telemetry characters around it
- **Scope RC8 at level 2 against a level 0 build.** Same 10us period, same pulse width, is
  the measurement that proves the lock-free design added no jitter. Until that is done the
  claim is a design argument, not a result
- Force the overflow path (`PFC_TRACE_TELEM_TICKS` to 1) and confirm it degrades to
  `!! trace dropped N` with the converter still running
- Build once from the MPLAB X IDE to exercise the `nbproject` edit — still outstanding
  from the previous entry, and there is now more riding on it
- With `PFC_DEBUG_MODE = 0`, capture a full start sequence and read off the pre-bias
  crossing code, the ramp duration and the state dwell times — the three things the
  previous entry lists as unmeasured. This is the whole point of the exercise
