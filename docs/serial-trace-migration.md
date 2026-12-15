# Adding the serial program-flow trace over the Curiosity Nano CDC port

**Target:** dsPIC33AK512MPS506 PFC controller, MPLAB X / MCC Melody project,
dsPIC33AK512MPS506 Curiosity Nano board.
**Purpose:** reproduce this change on a separate copy of the project that cannot pull
from the original repository.

**You are being sent the whole project**, so this is not a from-scratch recipe. It is
here so you can tell generated code from hand-written code, know what MCC will undo if
you regenerate, and verify the result on your own hardware. Sections 4–7 are the edits
themselves, in case your tree has diverged and you have to reapply them by hand.

The feature reference — message catalogue, terminal setup, bandwidth budget, design
rationale — is `docs/serial-trace.md`. This document does not repeat it.

> **Scope note.** The commit that introduced the trace also carried the
> Vref/soft-start/pre-bias rework, so `pfc_app.c`, `pfc_app.h` and `pfc_params.h`
> contain changes from both. Everything attributed to the trace below is identifiable
> by the `PFC_TRACE_`/`TRACE_` prefix. The rest is `docs/vref-softstart-prebias.md`.

---

## 1. Why

There was no way to see what the firmware was doing without a debugger attached and a
breakpoint in the right place. State transitions, the pre-bias sweep result and the
soft-start ramp are all transient — by the time you halt, they have happened.

The Curiosity Nano's on-board debugger already bridges a UART pair to a USB CDC virtual
COM port, so a serial trace costs two pins that are dedicated to that bridge anyway, and
no extra hardware.

Two constraints shaped the implementation, and they are the reason it is not just a
`printf`:

- **The producer is a 1 kHz ISR.** `PFC_StateMachine_Tick()` runs from the Timer2
  interrupt. Formatting a line there would put a divide-per-digit loop inside an ISR
  that shares the core with a 10 µs Timer1 tick.
- **The MCC UART driver is polling-only and blocks.** `@mchp-mcc/dspic33a-uart` 1.1.3
  generates no interrupt-driven variant; `UART1_Write()` spins on `U1STATbits.TXBF`.
  At 115200 that is up to 87 µs per byte with a full FIFO — eight Timer1 ticks.

So the trace is two-stage. The ISR writes a fixed-size 12-byte record into a lock-free
single-producer/single-consumer queue and returns. All formatting and all UART feeding
happen in the main-loop background task, and only while `UART1_IsTxReady()` is true, so
the blocking path inside `UART1_Write()` is never entered. **Nothing in the trace ever
disables interrupts.**

Everything is compile-time switchable, down to zero bytes.

---

## 2. What is in the drop, and what you still have to do

| | |
|---|---|
| **Already in what you are receiving** | `pfc_trace.c`, `pfc_trace.h`, all `PFC_TRACE_*` defines, every `TRACE_*` call site in `pfc_app.c`, the `nbproject/configurations.xml` entries, the MCC configuration inside `dspic33A-pfc-controller.mc3`, and the generated `mcc_generated_files/uart/` tree |
| **You must do on your machine** | Install the DFP and MCC component versions in section 3 — or accept that regenerating with different ones will produce a different `uart1.c`. Set up a terminal. Run the hardware checks in section 9. |
| **You must *not* do unless you have to** | Open MCC and regenerate. The committed generated output is already correct and verified. If you do regenerate, read section 4 first — one hand edit must be reapplied by reflex, and it is not in a generated file. |

---

## 3. Prerequisites

Versions in use when this was done. Check yours matches **before** comparing generated
output, or you will chase differences that are only version drift:

| Component | Version |
|---|---|
| Device | dsPIC33AK512MPS506 |
| Board | dsPIC33AK512MPS506 Curiosity Nano (DS70005634) |
| DFP | dsPIC33AK-MP_DFP **1.2.135** |
| Compiler | XC-DSC **v4.00** |
| `@mchp-mcc/dspic33a-uart` | **1.1.3** |
| `@mchp-mcc/uart-driver` | **1.10.3** |
| MCC device JSON | 5.15.1 |

> The project pins DFP 1.2.135 while MCC's generated `config_bits.c` emits a
> `#pragma message` saying the content is "most compatible with v1.3.185". That
> mismatch predates this change and is benign — it is a note, not a warning. Do not
> bump the DFP just to silence it without rechecking every generated register value.

**Terminal.** Any of Tera Term, PuTTY, minicom, `screen`, or MPLAB Data Visualizer.
115200 8N1, no flow control.

**The one thing that will waste your afternoon:** the on-board debugger only bridges the
UART once the host terminal **asserts DTR**. If DTR is not asserted the port opens, looks
healthy, and delivers nothing. Tera Term and PuTTY assert it by default; some terminals
and most scripted `pyserial` clients do not. If you see an open port and silence, check
DTR before you check anything in the firmware.

---

## 4. MCC steps — only if you must regenerate

The configuration is already in the `.mc3` you are receiving. These are the steps that
produced it, for the case where you regenerate or have to rebuild the configuration.

1. **Add the UART driver.** From Device Resources, add **UART** (`@mchp-mcc/uart-driver`)
   and bind it to the **UART1** hardware instance.
2. **Set the baud rate to 115200.** This is the *only* non-default setting in the whole
   module. Everything else — 8-bit, 1 stop bit, no parity, no flow control, polling
   driver — is already the default, and the generated `U1CON`/`U1STAT` words confirm it.
   Do not set the baud rate anywhere in application code; `pfc_params.h` deliberately
   does **not** define it, so there is exactly one place it can disagree with itself.
3. **Map the pins — both of them:**
   - `U1TX` → **RC10** (output)
   - `U1RX` → **RC11** (input)
4. **Enable the weak pull-up on RC11** in the Pin Manager.
5. **Generate.**

### Why map and pull up RX for a TX-only trace

Nothing reads RX. It is mapped anyway because the PPS input registers `RPINRx` reset to
**all 1s**, which on this device means the peripheral input is **tied to V_SS** rather
than left floating. An enabled receiver with its input tied low sees a permanent break
condition. The pins are dedicated to the CDC bridge and cannot be used for anything
else, so mapping both costs nothing and leaves a command interface one line away. The
pull-up keeps the line idle-high instead of floating, since the CDC lines float at
power-up until the host enumerates.

### The trap: MCC will not let you disable RXEN

With RX mapped, MCC's own RX-enable setting resolves correctly to `0` in the `U1CON`
register word. The generator then overrides it: the last three lines of
`UART1_Initialize()` are unconditional.

```c
U1CONbits.ON = 1;   // enabling UART ON bit
U1CONbits.TXEN = 1;
U1CONbits.RXEN = 1;
```

This is not a setting you have missed. In the installed template
(`~/.mcc/libraries/@mchp-mcc/dspic33a-uart/1.1.3/output/uart-a-core-ftl/uart_polling.c.ftl`)
line 108 is a bare `${rxEnableBit} = 1;` with **no `<#if>` guard around it**. There is no
checkbox to look for, and every regeneration brings it back.

The receiver is therefore switched off in application code instead — see section 6c. If
you regenerate, that line is already in `pfc_app.c` and keeps working; nothing needs
reapplying. The hazard is the reverse one: someone deleting it as redundant. It carries a
comment saying so.

Left on, the 8-deep RX FIFO fills from whatever is typed in the terminal, nothing drains
it, and `RXFOIF` latches — so `UART1_ErrorGet()` reports permanent overruns forever.
That is dead state that lies about the health of the link. Transmission is unaffected
either way, since `UART1_IsTxReady()` reads only `TXBF` and `TXEN`.

---

## 5. Generated deltas to expect

Diff your `mcc_generated_files/` after generating. You should see exactly this and
nothing else of substance:

| File | Change |
|---|---|
| `uart/uart1.h`, `uart/src/uart1.c` | **New.** The UART1 driver |
| `uart/uart_interface.h`, `uart/uart_types.h` | **New.** Driver-interface boilerplate |
| `system/pins.h` | `PINS_PPSLock()` / `PINS_PPSUnlock()` macros added — these did not exist before, because nothing in the project used PPS |
| `system/src/pins.c` | `LATC` `0x0000` → `0x0400`; `TRISC` `0x0EFF` → `0x0AFF`; `CNPUC` `0x0008` → `0x0808`; new PPS block inside `PINS_PPSUnlock()`/`PINS_PPSLock()` |
| `system/src/system.c` | `#include "../../uart/uart1.h"` and `UART1_Initialize();` added to `SYSTEM_Initialize()` |

**`system/src/interrupt.c` must be unchanged.** The driver is polling-only, so no UART
interrupt priority is assigned and no existing priority moves. If you see a diff there,
you have added the interrupt-driven driver variant instead, and the whole two-stage
design in `pfc_trace.c` is pointless — stop and recheck step 1.

### Verify these by hand rather than trusting the generator

**Pins.** `pins.c`:

```c
LATC  = 0x0400UL;   // bit 10 high: RC10 idles high, the UART TX idle state
TRISC = 0x0AFFUL;   // bit 10 clear -> RC10 output; bit 11 still set -> RC11 input
CNPUC = 0x0808UL;   // bit 11 -> RC11 pull-up. Bit 3 is pre-existing (RC3/SW0)
...
  PINS_PPSUnlock();
    RPINR13bits.U1RXR = 0x002CUL; //RC11->UART1:U1RX;
    RPOR10bits.RP43R  = 0x0013UL; //RC10->UART1:U1TX;
  PINS_PPSLock();
```

`LATC` bit 10 matters: the generated header comment says "make sure to set LAT bit
corresponding to TxPin as high before UART initialization", and `PINS_Initialize()` runs
before `UART1_Initialize()`. Without it the line starts low and the first character is
framed against a false start bit.

**Baud.** `uart1.c`:

```c
// BaudRate 115207.37; Frequency 100000000 Hz; BRG 868;
U1BRG = 0x364UL;
```

`0x364` = 868, and 100 MHz / 868 = 115207.37 — **+0.0064 % error** against 115200, which
is nothing. Note the divisor is the **100 MHz peripheral clock**, not the 200 MHz `FCY`.
If your `U1BRG` differs, your peripheral clock differs and the link will not run.

**Pin assignment is board-specific.** RC10/RC11 are from §4.2.4.1 Table 4-4 of the
Curiosity Nano user guide (`docs-not-tracked/`), and the direction is the part that
catches people:

| Board pin | Debugger side | dsPIC side |
|---|---|---|
| RC10 | CDC **RX** | UART **TX** |
| RC11 | CDC **TX** | UART **RX** |

**Do not assume these from another Curiosity Nano** — the pair differs per board. Look
for "On-Board Debugger Connections" in your board's guide.

Also from the guide, the CDC bridge's limits: 1200 bps to 500 kbps (out-of-range rates
are silently clamped, not rejected), 8-bit characters only, 1 or 2 stop bits, and **no
hardware flow control** — which is what makes the bandwidth budget in
`serial-trace.md` §5 a real constraint rather than a formality.

---

## 6. Hand-written source edits

### 6a. `pfc_params.h` — the knobs

A `PFC_TRACE_*` block after the existing `PFC_DEBUG_MODE`. The two that matter:

```c
#ifndef PFC_TRACE_LEVEL
#define PFC_TRACE_LEVEL             1U
#endif
...
#ifndef PFC_TRACE_STATUS_LINE
#define PFC_TRACE_STATUS_LINE       1U
#endif
```

| | |
|---|---|
| `PFC_TRACE_LEVEL` | `0` = compiled out entirely, `1` = banner/state/faults, `2` = adds telemetry, pre-bias sweep detail, soft-start ramp |
| `PFC_TRACE_STATUS_LINE` | `1` = the telemetry line rewrites itself in place with a bare CR so the boot banner stays on screen; `0` = one scrolling line per sample |
| `PFC_TRACE_TXBUF_SIZE` | 512 — character ring, must be a power of two |
| `PFC_TRACE_EVTQ_SIZE` | 16 — event records, must be a power of two |
| `PFC_TRACE_EVT_PER_SERVICE` | 4 — caps formatting work per main-loop pass |
| `PFC_TRACE_LINE_RESERVE` | 192 — a line is only formatted when this much ring space is free, so a half-line never reaches the terminal |
| `PFC_TRACE_TELEM_TICKS` | `MS_TO_T2_TICKS(200)` — 5 Hz telemetry |
| `PFC_TRACE_SS_TICKS` | `MS_TO_T2_TICKS(20)` — soft-start ramp sampling |

Both switches are wrapped in `#ifndef` deliberately, so a build can override them with
`-DPFC_TRACE_LEVEL=n` / `-DPFC_TRACE_STATUS_LINE=n` without editing the file. That is
how the size matrix in section 9 is checked, and it is easy to get wrong: an earlier
attempt here passed `-D` for a macro name nothing referenced and silently measured the
same build six times.

**Naming.** This is `PFC_TRACE_*`, deliberately not `PFC_DEBUG_*`. `PFC_DEBUG_MODE`
already exists in this project and means "bypass the state machine and force test
values" — a far more consequential switch. Two knobs with `DEBUG` in the name would be
an expensive mix-up.

### 6b. `pfc_app.h` — enum terminators

```c
    PFC_STATE_DEBUG,
    PFC_STATE_COUNT             // appended, so nothing above is renumbered
} pfc_state_t;
...
    PFC_FAULT_BROWNOUT,
    PFC_FAULT_COUNT             // appended; see PFC_STATE_COUNT above
} pfc_fault_code_t;
```

`pfc_trace.c` carries `state_name[]` and `fault_name[]` tables and binds them to these
counts with `_Static_assert`. Add a state without adding its name string and the **build
fails** instead of the terminal printing garbage for it.

Both are **appended**, so no existing enumerator is renumbered and saved debugger watch
expressions comparing `g_pfc_state` against a literal still mean what they did. (The
same is not true of `PFC_STATE_PREBIAS`, which the Vref change *inserted* — see that
document.)

### 6c. `pfc_app.c` — call sites

One `#include "pfc_trace.h"`, then:

| Where | What | Level |
|---|---|---|
| Top of `PFC_App_Init()` | `U1CONbits.RXEN = 0U;` — **not redundant**, see section 4 | all |
| Immediately after it | `TRACE_Banner();` — blocking, and first, so it is the earliest thing that can prove the CDC link works. Nothing is switching yet | 1 |
| `freq_index < 0` path | `TRACE_InitFault((uint16_t)PFC_FAULT_FREQ_SELECT);` | 1 |
| Before the PWM-start block | `TRACE_InitSummary(freq_index, period_int, dt_pwm1, dt_pwm5, VREF_DAC_FINAL);` — blocking, and the last thing before either branch starts the PWM, so the resistor-divider reads are on the terminal before anything switches | 1 |
| Both `#if PFC_DEBUG_MODE` branches | explicit `TRACE_EVT(TRACE_ID_STATE, PFC_STATE_INIT, ...)` | 1 |
| Entry of `PFC_StateMachine_Tick()` | `const pfc_state_t entry_state = g_pfc_state;` under `#if PFC_TRACE_LEVEL > 0` | 1 |
| Exit of `PFC_StateMachine_Tick()` | the diff hook, then `TRACE_TELEM_TICK();` | 1 |
| `PFC_STATE_PREBIAS` | `TRACE_ID_PREBIAS_CROSS` and `TRACE_ID_PREBIAS_STEP` verbose; `TRACE_ID_PREBIAS_TOP` at level 1 | 1 / 2 |
| `PFC_STATE_SOFT_START` | `TRACE_ID_SS` (decimated) and `TRACE_ID_SS_DONE` | 2 |
| `PFC_App_Background()` | body is `TRACE_Service();` | all |

Four of these are worth understanding rather than just copying.

**One diff hook, not twelve call sites.** State transitions are traced by snapshotting
on entry and comparing on exit:

```c
#if PFC_TRACE_LEVEL > 0
    if (g_pfc_state != entry_state)
    {
        // PFC_EnterFault() sets g_fault_code before the state, so the fault
        // detail is already valid here and rides along on the same record.
        TRACE_EVT((uint8_t)TRACE_ID_STATE, (uint16_t)entry_state,
                  (uint16_t)g_pfc_state, (uint16_t)g_fault_code, 0U, 0U);
    }
#endif
```

A new transition — or a whole new state — cannot be added without being traced, and
there is no row of near-identical trace calls to keep in step. The cost is that it only
sees transitions made *inside* the tick, which is why the two handoffs out of
`PFC_STATE_INIT` in `PFC_App_Init()` are logged explicitly.

**`AD1CH0DATA` is read once.** In the pre-bias state the sweep comparison and the trace
must agree about what the ADC said, so the register is captured into
`uint16_t prebias_ad1` and both use that. Reading it twice would let the trace print a
value that is not the one the state machine acted on — the worst possible failure mode
for a debugging aid.

**`by_timeout` is captured before the setpoint snaps.** At the end of soft-start:

```c
uint16_t by_timeout = (g_vref_dac < VREF_DAC_FINAL) ? 1U : 0U;
```

This has to be evaluated *before* the timeout backstop forces `g_vref_dac` to
`VREF_DAC_FINAL`, or it always reads 0 and the one thing the flag exists to tell you —
that the ramp did not finish on its own — is lost.

**`TRACE_ID_PREBIAS_TOP` is level 1, not level 2**, unlike the rest of the pre-bias
output. It means the sweep reached the final setpoint without OPA1 ever leaving its low
rail, which is either "the bus was already at or above target" or "the
DAC1 → UREF → OPA1 chain is dead". ADC1 alone cannot tell those apart, so it is
bring-up-critical and must not need a rebuild to see.

### 6d. `pfc_trace.c` / `pfc_trace.h` — new files

Do not retype these; they are in the drop. What you need to know to work on them:

`pfc_trace.h` is the entire conditional-compilation layer. At level 0 every entry point
becomes `((void)0)`; at level 1 the verbose macros do. Because the macros are variadic,
the *arguments* — including the format strings' worth of constants — are discarded by
the preprocessor, which is what makes level 0 cost literally zero bytes rather than
"almost nothing".

`pfc_trace.c` has its whole body inside `#if PFC_TRACE_LEVEL > 0`, with a single

```c
typedef int pfc_trace_translation_unit_not_empty_t;
```

outside the guard, because an empty translation unit is not valid C.

It contains three things: the SPSC event queue, a minimal `printf` subset
(`%u %d %x %X %s %c %%` plus `%0N`/`%N` widths, `\n` expanded to `\r\n`), and
`TRACE_Service()`, which owns exactly one format string per event id.

The formatter is hand-written rather than XC-DSC's `stdio`, which would have pulled in
several kilobytes and a heap.

---

## 7. Build-file edits

| File | Who updates it |
|---|---|
| `.vscode/<project>.mplab.json` | **MCC, automatically** |
| `cmake/<project>/default/.generated/file.cmake` | **MCC, automatically** — regenerated, and gitignored |
| `nbproject/configurations.xml` | **You, by hand** — MCC does *not* touch it |

`nbproject/configurations.xml` is tracked but not maintained by MCC, so an MPLAB X IDE
build would link without the UART driver *and* without `pfc_trace.c`. Five entries:

```xml
<!-- header tree, alongside the other peripheral folders -->
<logicalFolder name="uart" displayName="uart" projectFiles="true">
  <itemPath>mcc_generated_files/uart/uart1.h</itemPath>
  <itemPath>mcc_generated_files/uart/uart_interface.h</itemPath>
  <itemPath>mcc_generated_files/uart/uart_types.h</itemPath>
</logicalFolder>

<!-- header tree, with pfc_app.h / pfc_params.h -->
<itemPath>pfc_trace.h</itemPath>

<!-- source tree, alongside the other peripheral folders -->
<logicalFolder name="uart" displayName="uart" projectFiles="true">
  <logicalFolder name="src" displayName="src" projectFiles="true">
    <itemPath>mcc_generated_files/uart/src/uart1.c</itemPath>
  </logicalFolder>
</logicalFolder>

<!-- source tree, with main.c / pfc_app.c / pfc_isr.c -->
<itemPath>pfc_trace.c</itemPath>
```

The same pass also added `mcc_generated_files/cmp/cmp1.h` and `cmp/src/cmp1.c`, which an
**earlier** MCC change had generated and left unregistered. That is unrelated to the
trace, but it is in the same diff and it is the second time this file has drifted — so
after any MCC run, check that every file on disk under `mcc_generated_files/` has an
`itemPath`. Skip all of this only if MPLAB X IDE is never used to build.

---

## 8. Two invariants to preserve

### The event queue is lock-free only because of how it is used

```c
static trace_evt_t      evtq[PFC_TRACE_EVTQ_SIZE];
static volatile uint8_t evt_head;           // producer (ISR) only
static volatile uint8_t evt_tail;           // consumer (main loop) only
```

Three properties make this safe with no critical section:

1. **Exactly one producer and one consumer.** The producer is the Timer2 ISR; the
   consumer is `TRACE_Service()` from the main loop. Each index is written by one side
   only and merely read by the other.
2. **The payload is published last.** `TRACE_Event()` fills `evtq[head]` completely and
   *then* advances `evt_head`. The consumer cannot see a record before it is whole.
3. **Power-of-two size**, so the wrap is a mask and the index update is a single store.

If you add a second producer — a trace call from `pfc_isr.c`, or from another ISR — **all
three properties break at once** and you need a critical section, which reintroduces the
jitter the whole design exists to avoid. Enqueue from the 1 kHz tick or slower, and from
one place.

### `int` is 32 bits on this core — do not copy the formatter to a 16-bit part

Verified empirically, not assumed: on dsPIC33A with XC-DSC, `sizeof(int) == 4`,
`sizeof(long) == 4`, `sizeof(short) == 2`. This inverts the usual varargs hazard. A
`uint16_t` and a `uint32_t` both promote to a 32-bit `int`, so `va_arg(ap, unsigned int)`
handles both and **the formatter implements no `%l` modifier at all**.

Move `pfc_trace.c` to a 16-bit PIC24/dsPIC33E/F and every 32-bit value printed will be
silently truncated to its low half, with no warning. There is a comment saying so at the
formatter; leave it there.

Related, and the reason `PFC_TRACE_LINE_RESERVE` is 192 rather than 128: the worst-case
single event is `TRACE_ID_PREBIAS_TOP`'s two lines (~101 bytes) preceded by a status-line
erase (~57). Those two cannot currently coincide — leaving `RUNNING` always emits a state
line first, which clears the status — but a buffer bound that rests on a state-machine
argument is the kind of thing that breaks later. 64 bytes of a 512-byte ring buys not
needing the argument.

---

## 9. Verification

### Compile-time

Six configurations — three levels × two status settings — must compile with
`-Wall -Wextra` and link. Use `-c`, **not** `-fsyntax-only`: the point is to measure
what the linker produces, and `-fsyntax-only` will not catch a missing symbol.

```bash
CC="/c/Program Files/Microchip/xc-dsc/v4.00/bin/xc-dsc-gcc"
DFP="$HOME/.mchp_packs/Microchip/dsPIC33AK-MP_DFP/1.2.135/xc16"
LD="-Wl,--script=p33AK512MPS506.gld,--local-stack,--data-init,--pack-data,\
--handles,--isr,--no-gc-sections,--fill-upper=0,--stackguard=16,--smart-io,--report-mem"

"$CC" -mcpu=33AK512MPS506 -mdfp="$DFP" -c -O1 -Wall -Wextra \
      -DPFC_TRACE_LEVEL=2 -DPFC_TRACE_STATUS_LINE=1 -I. -o pfc_trace.o pfc_trace.c
```

Three things about this are easy to get wrong, and all three fail misleadingly:

- **`-mdfp` must end in `/xc16`**, not the pack root. The compiler looks for
  `<mdfp>/bin/c30_device.info`, which lives under `xc16/bin/`. Point it at the root and
  you get `CPU 33AK512MPS506 not recognized` — which reads like a bad `-mcpu`.
- **The link needs `--script=p33AK512MPS506.gld`.** Without it the linker silently
  targets `30Fxxxx` and rejects every object as "incompatible architecture".
- **The assembly sources must be in the object list**, not just the `.c` files.
  `mcc_generated_files/system/src/dmt_asm.s` is where `_DMT_Calibrate` is defined and
  `dmt.c` calls it — omit it and you get an undefined reference that looks like a
  missing library. `where_was_i.s` provides `_trapSrcAddr` for `traps.c`; the link
  currently succeeds without it, since `traps.c` only references it in commented-out
  code, but include it anyway so your object list matches the IDE's.

Take the authoritative flag list from
`cmake/dspic33A-pfc-controller/default/.generated/rule.cmake` rather than reconstructing
it.

**Expected results.** Whole-image totals from the linker's own memory report, 26 C
sources + 2 assembly sources at `-O1`:

| cfg | program | data |
|---|---|---|
| level 0, status 0 | 20428 | 168 |
| level 0, status 1 | 20428 | 168 |
| level 1, status 0 | 23956 | 882 |
| level 1, status 1 | 24104 | 886 |
| level 2, status 0 | 24188 | 886 |
| level 2, status 1 | 24336 | 890 |

The three numbers to actually check, because they are the design claims:

- **Level 0 is identical at both status settings**, and `pfc_trace.o` is 0 bytes of code
  and 0 bytes of RAM. This is what "compiled out entirely" means — not "small".
- **`PFC_TRACE_STATUS_LINE` costs +148 program / +4 data** at levels 1 and 2, and nothing
  at level 0.
- **RAM is 714 B at level 1**: 512 (character ring) + 192 (16 records × 12 B) + 10
  (indices). Level 2 is 718 B — the extra 4 is the soft-start decimator in `pfc_app.o`.

The only diagnostics you should see are two pre-existing ones, neither caused by this
change: `PFC_FreqSelect_Read` defined but not used (it is only called under
`#if !PFC_DEBUG_MODE`), and the `config_bits.c` `#pragma message` about the DFP version.
Anything else is yours.

### On hardware

1. **Open the port before anything else.** 115200 8N1. Reset the board. You should get
   the banner — build timestamp, trace level, frequency index, dead times, `VREF_DAC_FINAL`
   — within a few milliseconds of reset. **Silence here means check DTR first**, not the
   firmware.
2. **`PFC_DEBUG_MODE = 1`** (the current setting) is the easiest useful test, because it
   generates no events of its own: the banner and the single `STATE INIT -> DEBUG` line
   must stay on screen **indefinitely** while the `RUN vavg=... verr=... ` line below
   them updates five times a second without scrolling. If it scrolls, check
   `PFC_TRACE_STATUS_LINE` and that your terminal is at least **56 columns** wide — a
   narrower window wraps the line, after which the CR no longer returns to its start.
3. **Check the erase path.** With `PFC_DEBUG_MODE = 0`, force a fault in `RUNNING`. The
   `STATE RUNNING -> FAULT (...)` line must land cleanly with no leftover telemetry
   characters around it, and a fresh status line must resume below it.
4. **Check it degrades sanely.** Temporarily set `PFC_TRACE_TELEM_TICKS` to `1` so the
   queue overflows. You should get `!! trace dropped N events` — erasing the status line
   properly, not appended to it — and the firmware should keep running. Drops are
   counted and reported, never blocked on.
5. **Confirm the real-time path is untouched.** RC8 is driven high in
   `TMR1_TimeoutCallback` and low at the end of the ADC2 ISR. Scope it at
   `PFC_TRACE_LEVEL = 2` and at `0` and compare: rising edge every 10 µs, pulse width
   unchanged between the two builds. **This has not been measured yet** — it is the
   argument for the design, not a result. It is the one check that would actually falsify
   the claim that the trace costs the control loop nothing, so please run it.
6. **Registers**, in the debugger after `SYSTEM_Initialize()` and `PFC_App_Init()`:
   `U1BRG` = 868, `U1CONbits.ON` = 1, `U1CONbits.TXEN` = 1, and
   `U1CONbits.RXEN` = **0** — that last one is the check that section 6c's line survived
   whatever regeneration you did.

---

## 10. Known issues carried forward, not fixed here

**`UART1_Initialize()` runs even at `PFC_TRACE_LEVEL = 0`.** `SYSTEM_Initialize()` is
generated and calls it unconditionally, so a level-0 build still pays ~100 bytes of
flash, still drives RC10 as a TX output, and still carries RC11's pull-up. Hand-editing
generated code would be undone by the next MCC run. To reclaim it for a production image,
remove the UART module in MCC — and drop the `U1CONbits.RXEN = 0U;` line from
`PFC_App_Init()` at the same time, since `U1CON` would no longer be a configured
register.

**No timestamps.** Deliberate: a timestamp would need either a free-running counter read
from the ISR or a tick count threaded through every record, and the Timer2 tick count is
already visible in the soft-start records where it matters. If you need wall-clock
timing, timestamp on the host side.

**The 56-column requirement is not enforced in code.** Nothing detects a narrow
terminal; the line simply wraps and the status line turns back into a scrolling one.
Guarding it would mean querying the terminal, which the CDC bridge cannot do.

**Carried in from elsewhere, and relevant if you are bringing this up on real hardware:**
the OV-detect polarity question and the `PREBIAS_RAIL_EXIT_COUNTS` /
`PREBIAS_SETTLE_TICKS` bench measurements are both still open. See
`docs/vref-softstart-prebias.md` §7. The trace is in fact the tool for settling them —
`TRACE_ID_PREBIAS_STEP` at level 2 prints the ADC reading at every sweep step, which is
exactly the measurement `PREBIAS_RAIL_EXIT_COUNTS` needs.

---

## 11. Summary of files touched

| File | Change |
|---|---|
| `pfc_trace.h` | **New.** API plus the whole conditional-compilation layer |
| `pfc_trace.c` | **New.** SPSC event queue, minimal formatter, `TRACE_Service()` |
| `pfc_params.h` | `PFC_TRACE_*` block added |
| `pfc_app.h` | `PFC_STATE_COUNT`, `PFC_FAULT_COUNT` appended |
| `pfc_app.c` | `#include "pfc_trace.h"`, `U1CONbits.RXEN = 0U`, boot banner/summary/fault calls, the entry/exit state diff hook, pre-bias and soft-start events, `PFC_App_Background()` body |
| `nbproject/configurations.xml` | `uart` logical folders, `pfc_trace.c`/`.h`, plus the two stale `cmp1` entries |
| `mcc_generated_files/uart/**` | **New.** MCC output, not hand-edited |
| `mcc_generated_files/system/{pins.h,src/pins.c,src/system.c}` | MCC output, not hand-edited |
| `dspic33A-pfc-controller.mc3`, `.vscode/*.mplab.json`, `cmake/**`, `mcc-manifest-*.yml` | MCC output, not hand-edited |

Nothing in `pfc_isr.c`, `main.c` or `mcc_generated_files/system/src/interrupt.c` changed.
