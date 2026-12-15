# Serial program-flow trace over the Curiosity Nano CDC port

Prints state transitions, faults and bring-up detail to the dsPIC33AK512MPS506
Curiosity Nano's built-in virtual COM port. No extra hardware, and the debugger
keeps working at the same time.

Reproduction recipe for another project is at the end.

---

## 1. Hardware

The Curiosity Nano's on-board debugger contains a USB CDC bridge hard-wired to
two of the target's pins. From the board user guide
(`docs-not-tracked/dsPIC33AK512MPS506-Curiosity-Nano-User-Guide-DS70005634.pdf`,
section 4.2.4.1, Table 4-4 "On-Board Debugger Connections"):

| dsPIC pin | Debugger pin | Function |
|-----------|--------------|----------|
| **RC10**  | CDC RX       | **UART TX** — the dsPIC transmits. This is the trace output |
| RC11      | CDC TX       | UART RX — mapped and pulled up, but the **receiver is disabled**. See section 2 |

Neither pin was claimed by this project. `PINS_Initialize()` left `TRISC = 0x0EFF`
(RC10/RC11 as inputs); only RC3 (SW0), RC8 (ISR marker) and RD0 (heartbeat) were in
use. There is no clash with the debugger's own RC2/RC3/RC5 lines.

RC11 is configured even though the trace is TX-only. It is physically hardwired to the
debugger's CDC TX line and cannot usefully be anything else on this board, the board
guide recommends a pull-up on it, and doing it now means adding a command interface
later is a pure firmware change — no MCC round trip, which in this project has meant a
hand-edit of `nbproject/configurations.xml` every time. The receiver stays off; see
"MCC always sets RXEN" below.

**CDC limitations** (user guide section 3.1.3.3) — these are the debugger's, not the
dsPIC's, and they constrain the design:

- Baud must be **1200 bps to 500 kbps**. Outside that range it is silently clamped
  to the nearest limit, so a typo produces wrong output rather than no output.
- 8-bit characters only. Parity optional. One or two stop bits.
- **No hardware flow control.** Nothing throttles the dsPIC if the host falls
  behind, which is why the firmware does its own budgeting (section 5).

---

## 2. MCC configuration

Add the **UART1** module (`dspic33a-uart`).

**Pin Manager**

| Signal | Pin | Notes |
|--------|-----|-------|
| `U1TX` | **RC10** | MCC writes `RP43R` (PORTC starts at RP33, so RC10 = RP43) and clears `TRISC` bit 10 |
| `U1RX` | **RC11** | RP44. Also tick **Weak Pull-Up** on RC11 |

**UART1 settings**

| Setting | Value |
|---------|-------|
| Baud rate | **115200** |
| Data bits | 8 |
| Parity | None |
| Stop bits | 1 |
| Flow control | None |
| Receiver | MCC's setting is ignored — see "MCC always sets RXEN" below |
| Interrupts | none (see below) |

The dsPIC33A MCC UART driver is **polling-only** — the module ships a single
`uart_polling.c` template and leaves `TransmitInterruptEnable` as `NULL` in its
interface struct. There is no interrupt-driven variant to choose, so the firmware
supplies its own buffering.

MCC generates `mcc_generated_files/uart/{uart1.h, uart_interface.h, uart_types.h}`
and `mcc_generated_files/uart/src/uart1.c`, and adds `UART1_Initialize()` to
`SYSTEM_Initialize()`.

### What the generated code actually does

Read back and verified rather than assumed. In `mcc_generated_files/system/src/pins.c`:

| Register | Value | Meaning |
|----------|-------|---------|
| `RPOR10bits.RP43R` | `0x0013` | RC10 → U1TX |
| `RPINR13bits.U1RXR` | `0x002C` (44) | RP44 = RC11 → U1RX |
| `TRISC` | `0x0AFF` | bit 10 cleared (TX output); bit 11 still 1 (RX input) |
| `CNPUC` | `0x0808` | bit 3 = SW0, bit 11 = RC11 pull-up |
| `LATC` | `0x0400` | bit 10 high — see below |

The PPS writes are wrapped in `PINS_PPSUnlock()` / `PINS_PPSLock()` (macros on
`RPCONbits.IOLOCK` in `pins.h`), so PPS is left **locked** after init. A runtime attempt
to remap a pin would silently do nothing.

**`LATC` bit 10 matters.** MCC sets RC10's output latch high before the UART is
initialized, acting on its own note in `uart1.c` ("set LAT bit corresponding to TxPin as
high before UART initialization"). UART idle is the mark state, i.e. high, so this stops
the pin sitting low — which the receiving end would read as a start bit or break — in
the window between `PINS_Initialize()` and `UART1_Initialize()`.

In `mcc_generated_files/uart/src/uart1.c`:

- `U1BRG = 868` from the 100 MHz peripheral clock, giving 115207.4 baud — **+0.006%
  error**, far inside UART tolerance. Note the dsPIC33A divisor is `Fosc / BRG`, not
  the `Fosc / (16 × (BRG+1))` form used on 16-bit parts, so do not sanity-check this
  value against a dsPIC33C/PIC24 reference.
- `U1STAT = 0x2E0080` sets only read-only status bits (7, 17, 18, 19, 21). Bits 8–15,
  the interrupt enables, are all clear, and no `U1RXIE`/`U1TXIE`/`U1EIE` or `IEC` bit
  is written anywhere. **No UART interrupt can fire**, which matters because there is
  no handler for one.

### MCC always sets RXEN — cleared in `PFC_App_Init()`

`UART1_Initialize()` ends with `U1CONbits.RXEN = 1`, and **this cannot be changed in
MCC.** The generator's template line is a bare `${rxEnableBit} = 1;` with no
conditional around it (`dspic33a-uart/1.1.3/output/uart-a-core-ftl/uart_polling.c.ftl`,
line 108). MCC's own RXEN setting only feeds the `U1CON` register word — where it
correctly resolves to 0 — and the template then overrides it three lines later.
There is no checkbox to look for, and every regeneration brings it back.

So `PFC_App_Init()` clears it:

```c
U1CONbits.RXEN = 0U;
```

In application code rather than `uart1.c`, because that file is regenerated. Same
pattern as the other MCC fixups already in that function
(`AD4CH0CON1bits.TRG1SRC`, the `IPCx` priority writes, zeroing `DAC1DAT`).

**Why disable it at all**, given the pin is wired and idling high: nothing drains the
RX FIFO. The debugger bridges whatever is typed in the terminal, so with `RXEN` set the
8-deep FIFO fills and latches `RXFOIF`, after which `UART1_ErrorGet()` reports permanent
overruns — dead state that lies about the health of the link. Transmission is unaffected
either way (`UART1_IsTxReady()` reads only `TXBF` and `TXEN`), and the data sheet is
explicit that unused pin-selectable peripherals should be disabled completely.

> Do not delete that line as redundant cleanup. It is load-bearing and permanent.

### If RX is ever added

The pin work is already done — `U1RX` is mapped to RC11 and the pull-up is enabled — so
this is a pure firmware change with no MCC round trip:

1. Change the line above to `U1CONbits.RXEN = 1U;`.
2. Poll `UART1_IsRxReady()` / `UART1_Read()` from `TRACE_Service()`, which already runs
   in the main loop and is the only place allowed to touch the UART.

The pull-up is what makes this safe, and it is not optional: the board guide warns that
the debugger's CDC TX line is not driven until the host opens the port, and there is no
external pull-up — a floating RX pin gives framing errors and junk characters. It is
enabled now (`CNPUC` bit 11) regardless of whether RX is used.

---

## 3. Terminal setup

Open **Curiosity Virtual COM Port** (Windows Device Manager → Ports) at
**115200 8N1, no flow control**.

> **The terminal must assert DTR.** User guide section 3.1.3.4: the debugger treats
> DTR as "a CDC session is active" and does not bridge data at all until it is
> asserted. If the build is correct and nothing appears on screen, this is almost
> always why.

- **Tera Term** — asserts DTR by default. Works out of the box.
- **MPLAB Data Visualizer** — works, and is the better choice if you also want to
  plot values later.
- **PuTTY** — set Connection → Serial → Flow control to `None`; DTR is still
  asserted.
- **`screen` / `minicom`** on Linux/macOS — fine; device appears as
  `/dev/ttyACM*` or `/dev/tty.usbmodem*`.

Press the board's reset to see the banner.

---

## 4. Levels

`PFC_TRACE_LEVEL` in `pfc_params.h`. It is wrapped in `#ifndef`, so a build can
override it with `-DPFC_TRACE_LEVEL=n` without editing the file.

| Level | Output |
|-------|--------|
| **0** | Nothing. Every call site preprocesses to `((void)0)`; `pfc_trace.c` compiles to an empty object |
| **1** | Boot banner and summary, state transitions, faults, pre-bias top-out |
| **2** | Adds the telemetry line, per-step pre-bias sweep detail, soft-start ramp progress |

Measured cost on this project (XC-DSC v4.00, `-O1`), as the delta from a level-0 build:

| | code | RAM |
|---|---|---|
| level 0 | 0 B | 0 B |
| level 1, `STATUS_LINE=0` | 3528 B | 714 B |
| level 1, `STATUS_LINE=1` (default) | 3676 B | 718 B |
| level 2, `STATUS_LINE=0` | 3760 B | 718 B |
| level 2, `STATUS_LINE=1` (default) | 3908 B | 722 B |

The 714 B of RAM is the 512-byte character ring, 192 bytes of event queue
(16 records × 12 B) and 10 bytes of indices. Flash cost is against 512 KB available.

Level 0 is byte-identical at both `STATUS_LINE` settings, which is the check that the
status-line code really is inside the level guard and not merely unreachable.

**Naming:** this is `PFC_TRACE_*`, deliberately not `PFC_DEBUG_*`. `PFC_DEBUG_MODE`
already exists and means "bypass the state machine and force test values" — a far
more consequential switch. Two knobs with `DEBUG` in the name would be a trap.

### `PFC_TRACE_STATUS_LINE` — keeping the banner on screen

Independent of the level. Also `#ifndef`-guarded, so `-DPFC_TRACE_STATUS_LINE=0` works.

| Value | Telemetry rendering |
|-------|---------------------|
| **1** (default) | The `RUN ...` line rewrites itself in place using a bare CR. The boot banner and every state transition stay on screen with one live line updating below them |
| **0** | One scrolling line per sample. At 5 Hz the ~10-line banner is off a 24-line terminal in about 3 seconds, so you need the terminal's scrollback to read it |

Only steady-state telemetry is affected. The pre-bias sweep and soft-start ramp lines
always scroll — those are sequences you read back, not values you watch — and they
cannot coincide with telemetry anyway, since it only runs in `RUNNING`/`DEBUG`.

**Needs a terminal at least 56 columns wide.** The telemetry line is 56 characters
including the CR; narrower and it wraps, after which the CR no longer returns to the
start of it and you get a scrolling line again.

**No ANSI escape codes are used.** `\r` plus a counted run of spaces does the same job as
`\r\x1b[K` and survives capture to a log file and terminals without VT100 handling
(MPLAB Data Visualizer among them). The erase width is *measured* at write time rather
than taken from a constant, so editing the telemetry format cannot leave a stale width
behind. Cost: +148 bytes of code, +4 bytes of RAM.

### If you just want the startup info once, with no rebuild

Both of these work today at `PFC_TRACE_STATUS_LINE = 0`:

- Scroll up. The banner is still in the terminal's scrollback (Tera Term keeps thousands
  of lines by default).
- Tera Term `File -> Log...` captures the whole session to disk, which is worth doing on
  a bring-up run regardless.

### Interaction with `PFC_DEBUG_MODE`

`PFC_DEBUG_MODE = 1` parks the firmware in `PFC_STATE_DEBUG` and never runs the state
machine, so there are no transitions to trace. The telemetry line is therefore
enabled at level 1 as well as level 2 whenever `PFC_DEBUG_MODE` is set — otherwise a
debug-mode session would print the banner and then go silent. See `PFC_TRACE_TELEM`
in `pfc_trace.h`.

---

## 5. Bandwidth budget

115200 8N1 is 11,520 bytes/s — **11.5 bytes per 1 ms Timer2 tick**. The 512-byte
ring is about 44 ms of buffer. There is no flow control, so the firmware must not
ask for more than this.

| Source | Rate | Bytes/line | Bytes/ms |
|--------|------|-----------|----------|
| Telemetry (`PFC_TRACE_TELEM_TICKS`) | 5 Hz | ~55 | 0.3 |
| Pre-bias step | 100 Hz (10 ms/step) | ~40 | 4.0 |
| Soft-start sample (`PFC_TRACE_SS_TICKS`) | 50 Hz | ~30 | 1.5 |
| State transitions | event-driven | ~35 | negligible |

Worst case is the pre-bias sweep at ~4 bytes/ms against an 11.5 bytes/ms budget.

**Nothing may print on every tick.** A 1 kHz line of any length overruns
immediately. If you need per-tick data, raise the baud rate (the debugger goes to
500 kbps) or log to RAM and dump afterwards.

When the budget is exceeded the trace degrades rather than breaking: the event queue
fills, `TRACE_Event()` drops records and counts them, and the next line that fits
reads `!! trace dropped N events`. The control loop is never stalled.

---

## 6. Message catalogue

### Boot (blocking writes, straight out of the UART)

```

=== dsPIC33AK512MPS506 PFC controller ===
build  : Dec 10 2026 16:52:01
trace  : level 1, 115200 8N1, UART1 TX on RC10 (CDC)
*** PFC_DEBUG_MODE=1: state machine BYPASSED, PWM duty driven
*** straight from OPA3/ADC3. No soft-start, no pre-bias, no faults.
freq   : idx 3 = 100 kHz, period 3999 counts
dtime  : pwm1 640 counts (100 ns), pwm5 640 counts (100 ns)
vref   : final 2059 DAC counts for 400000 mV bus
---
```

At level 2 one extra line appears before `---`:

```
verbose: telemetry 200 ms, soft-start samples 20 ms
```

The `*** PFC_DEBUG_MODE ***` pair only appears when that mode is set. On the
frequency-select startup failure you get instead:

```
INIT FAULT: FREQ_SELECT - startup aborted
```

### Level 1

```
STATE STANDBY -> RELAY_WAIT
STATE RELAY_WAIT -> PREBIAS
STATE PREBIAS -> SOFT_START
STATE SOFT_START -> RUNNING
STATE RUNNING -> FAULT (OVERCURRENT)
STATE FAULT -> STANDBY
```

Pre-bias top-out is level 1, not level 2 — per the devlog it is indistinguishable
from a dead `DAC1 -> UREF -> OPA1(+)` chain, and that is the first thing bring-up
needs to know:

```
  prebias TOPPED OUT at code=2059 ad1=38
  bus already >= target, OR DAC1->UREF->OPA1 chain dead
```

### Level 2 — pre-bias sweep

```
  prebias step code= 640 ad1=  31
  prebias step code= 704 ad1=  38
  prebias CROSS code=704 ad1=412 -> start=640 inc=464977
```

`ad1` is `AD1CH0DATA`, OPA1's output. It sits at the amp's low rail until the swept
setpoint overtakes the real bus voltage; `PREBIAS_RAIL_EXIT_COUNTS` is the
threshold. `inc` is the 16.16 ramp increment per tick — **`inc=0` is the stall that
`SOFT_START_TIMEOUT_TICKS` backstops**, which is why it is printed rather than
inferred from a long ramp.

### Level 2 — soft-start ramp

```
  ss vref= 640 t=  20
  ss vref= 784 t=  40
  ss DONE vref=2059 t=200 timeout=0
```

`t` is `state_counter` in 1 ms ticks, so `t` on the `DONE` line is the measured ramp
duration. `timeout=1` means the `SOFT_START_TIMEOUT_TICKS` backstop ended the ramp
instead of the setpoint reaching target — that means the ramp arithmetic needs a
look, and it is captured before the setpoint snaps to final because afterwards the
two cases are indistinguishable.

### Level 2 (or debug mode) — telemetry

With `PFC_TRACE_STATUS_LINE = 1` (the default) this is a **single live line** that
rewrites itself 5 times a second. A whole debug-mode session looks like this, and stays
looking like this — the banner does not scroll away:

```
=== dsPIC33AK512MPS506 PFC controller ===
build  : Dec 10 2026 16:52:01
trace  : level 1, 115200 8N1, UART1 TX on RC10 (CDC)
*** PFC_DEBUG_MODE=1: state machine BYPASSED, PWM duty driven
*** straight from OPA3/ADC3. No soft-start, no pre-bias, no faults.
freq   : idx 3 = 100 kHz, period 3999 counts
dtime  : pwm1 640 counts (100 ns), pwm5 640 counts (100 ns)
vref   : final 2059 DAC counts for 400000 mV bus
---
STATE INIT -> DEBUG
RUN vavg= 812 verr=2041 vref=2059 ffwd=32767 duty= 1832     <- updates in place
```

At `PFC_TRACE_STATUS_LINE = 0` the same line is emitted once per sample and scrolls.

| Field | Source | Meaning |
|-------|--------|---------|
| `vavg` | `g_vavg_raw` | ADC4 CH0, rectified line voltage average |
| `verr` | `AD1CH0DATA` | OPA1 output — the compensated voltage error, **not** Vout |
| `vref` | `g_vref_dac` | DAC1 code currently driving OPA1(+) |
| `ffwd` | `g_inv_vavg_sq` | 1/VAVG² feedforward, Q15 |
| `duty` | `PG1DC >> 4` | current duty in integer period counts |

All five are sampled together inside the Timer2 ISR, so they belong to the same
tick rather than being smeared across a main-loop pass.

Two cautions when reading this line:

- `verr` is OPA1's **output**, an inverting compensated error signal. It parks near
  mid-scale in steady state regardless of bus voltage. It is not a Vout reading.
  See the "OV detect polarity" note carried forward in `devlog.md`.
- In `PFC_DEBUG_MODE` the 1/VAVG² divide is compiled out of `TMR2_TimeoutCallback`,
  so `ffwd` is pinned at `VAVG_SQ_NUMERATOR` (32767) and is not telling you anything.

### Overflow

```
!! trace dropped 3 events
```

---

## 7. Design

The producer is the 1 kHz Timer2 ISR and `UART1_Write()` blocks while the TX FIFO is
full, so the trace is split in two and **never disables interrupts** — the 10 µs
Timer1 tick must not acquire jitter from a debug feature.

```
  Timer2 ISR (1 kHz, IPL 1)          main loop (PFC_App_Background)
  ------------------------           -----------------------------
  TRACE_EVT(id, w0..w4)              TRACE_Service()
    -> store 12-byte record            -> drain records, format into char ring
    -> publish evt_head                -> while (!empty && UART1_IsTxReady())
    -> return (a few stores)                UART1_Write(...)
```

**The event queue is a lock-free SPSC ring.** Three properties make that safe and
all three are load-bearing — see the comment block at the top of `pfc_trace.c`:

1. `evt_head` is written only by the producer, `evt_tail` only by the consumer.
2. `PFC_TRACE_EVTQ_SIZE` is a power of two, so an index advances by masking. A
   modulo by a non-power-of-two would be a non-atomic read-modify-write.
3. The payload is stored *before* `evt_head` is published, and `evt_head` is
   `volatile`, so the compiler cannot sink the payload stores past it.

**The character ring needs no protection at all** — both the formatter and the UART
pump run in the main loop, so it is single-threaded by construction.

**One hook covers every state transition.** `PFC_StateMachine_Tick()` snapshots
`g_pfc_state` on entry and diffs it on exit, instead of carrying a trace call at each
of the ~12 transition sites. A new transition — or a whole new state — cannot be
added without being traced, and there is no row of near-identical calls to keep in
step.

**`PFC_STATE_COUNT` / `PFC_FAULT_COUNT`** were appended to the enums in `pfc_app.h`
purely so `pfc_trace.c` can `_Static_assert` its name tables against them. Appending
renumbers nothing, so saved debugger watch expressions are unaffected. A state added
without a name string now fails the build instead of printing `???`.

**Backpressure, not truncation.** A line is only formatted when at least
`PFC_TRACE_LINE_RESERVE` (192) bytes are free, so the terminal never receives a half
line. If the ring is short, the record stays queued and the UART is drained first.
192 covers the worst case — `TRACE_ID_PREBIAS_TOP`'s two lines (~101 bytes) preceded by
a status-line erase (~57) — without needing an argument about whether those two can
actually coincide.

**The formatter** supports `%u %d %x %X %s %c %%` with optional zero- or
space-padded width (`%4u`, `%04x`). No floats, no `%p`, no library calls, no dynamic
allocation.

> There are deliberately **no length modifiers**, and none are needed: XC-DSC for
> dsPIC33A has a **32-bit `int`** (verified: `sizeof(int) == 4`, `sizeof(long) == 4`,
> `sizeof(short) == 2`). A `uint16_t` argument is promoted to `int` and a `uint32_t`
> is already int-sized, so both arrive as 32 bits and `va_arg(ap, unsigned int)`
> reads either correctly.
>
> **Do not copy this formatter to a dsPIC33C/33E/PIC24 project** without revisiting
> that. Those are 16-bit `int`, where `%u` would silently truncate a `uint32_t` and
> a `%lu` path would be required.

---

## 8. Adding a new trace point

1. Add an id to `trace_id_t` in `pfc_trace.h`, documenting what the five payload
   words mean. **Append** it, so existing ids keep their values.
2. Add a `case` to the `switch` in `TRACE_Service()` with the one format string for
   that id. Keep the line under `PFC_TRACE_LINE_RESERVE` bytes. Scrolling lines need
   nothing special for the status line — `StatusClear()` runs before the `switch` for
   every id except `TRACE_ID_TELEM`, so a new event wipes the live line automatically.
3. Call `TRACE_EVT(...)` (level 1) or `TRACE_EVT_V(...)` (level 2 only) from the
   site. Five payload words are always passed; pad with `0U`.
4. Check it against the budget in section 5 before adding anything periodic.

Never call `TRACE_EVT` from the ADC2 or ADC3 ISRs — those run at 100 kHz and up to
500 kHz respectively. The event queue would overflow in microseconds and the format
cost would blow the ISR budget. Use a counter and let the 1 kHz tick report it.

---

## 9. Known caveat

`SYSTEM_Initialize()` is MCC-generated and calls `UART1_Initialize()`
unconditionally, so at `PFC_TRACE_LEVEL = 0` you still pay the UART init (~100 bytes
of flash), RC10 is still driven as a TX output, and RC11 still carries its pull-up.
Hand-editing generated code would be undone by the next MCC run. To reclaim it for a
production image, remove the UART module in MCC — and remember to drop the
`U1CONbits.RXEN = 0U;` line from `PFC_App_Init()` at the same time, since `U1CON` would
no longer be a configured register.

---

## 10. Reproducing this on another project

> For the *same* project on another machine — handing this work to someone who cannot
> pull from this repo — use `docs/serial-trace-migration.md` instead. It covers the
> generated-vs-hand-written split, the exact edits, and the verification steps. The list
> below is for porting the idea to a different project.

1. Read the board's user guide for the CDC pin pair. **Do not assume** — it differs
   per Curiosity Nano. Look for "On-Board Debugger Connections".
2. Add the UART module in MCC at 115200 8N1 polling. Map **both** TX and RX and enable
   the RX pull-up even for a TX-only trace — the pins are dedicated to the CDC bridge
   anyway, and it saves an MCC round trip later. Then clear `RXEN` in application code;
   assume the generator forces it on and that no MCC setting will stop it.
3. Copy `pfc_trace.c` / `pfc_trace.h` and the `PFC_TRACE_*` block from
   `pfc_params.h`. Re-check the `int`-width note in section 7 for the target core.
4. Find the project's slowest periodic task and its idle loop. The trace needs a
   producer context of roughly 1 kHz or slower and a consumer that runs freely.
   Enqueue from the former, drain from the latter.
5. Register the new files in **every** project file list. On MPLAB X that includes
   `nbproject/configurations.xml`, which MCC does **not** maintain.
6. Confirm the real-time path is unaffected by scoping an existing ISR marker with
   the trace at its highest level and comparing against a level 0 build.
7. To check the size matrix without driving the IDE, drive `xc-dsc-gcc` directly. Three
   things are easy to get wrong, and all three fail confusingly:
   - `-mdfp` must point at the **`xc16` subdirectory** of the pack, not the pack root.
     Pointing at the root gives `CPU 33AK512MPS506 not recognized`, which reads like a
     wrong `-mcpu` rather than a wrong path.
   - The link needs `-Wl,--script=p33AK512MPS506.gld,...`. Without it the linker
     silently targets `30Fxxxx` and rejects every object as "incompatible".
   - The **assembly** sources must be in the object list, not just the `.c` files:
     `mcc_generated_files/system/src/dmt_asm.s` is where `_DMT_Calibrate` is defined,
     and `dmt.c` calls it. Omitting it gives an undefined reference that looks like a
     missing library.

   The authoritative flag list is `cmake/<project>/default/.generated/rule.cmake` —
   copy from there rather than reconstructing it.
