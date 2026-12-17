#!/usr/bin/env bash
# Post-MCC-regeneration check for docs/mcc-buckboost-phase1.md section 7.
# Usage:  bash /tmp/mccbase/check-mcc-regen.sh
# Run from anywhere; paths are absolute.

# Resolve the repo from this script's location (docs/), so it works from anywhere.
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
GEN="$REPO/dspic33A-pfc-controller.X/mcc_generated_files"
BASE="$HERE/mcc-baseline"
fail=0
ok()   { echo "  [ OK ] $1"; }
bad()  { echo "  [FAIL] $1"; fail=1; }
warn() { echo "  [WARN] $1"; }

echo "=== 1. pwm.c: only PG5F1PCI2 should change ==="
if diff -q "$BASE/pwm.c.baseline" "$GEN/pwm_hs/src/pwm.c" >/dev/null 2>&1; then
  warn "pwm.c identical to baseline - MCC change not applied yet?"
else
  # Show only functional (non-comment) differences
  d=$(diff "$BASE/pwm.c.baseline" "$GEN/pwm_hs/src/pwm.c" \
        | grep -E '^[<>]' | grep -vE '^[<>][[:space:]]*//' | grep -vE '^[<>][[:space:]]*$')
  echo "$d" | sed 's/^/    /'
  n=$(echo "$d" | grep -cE '^[<>]')
  if echo "$d" | grep -q 'PG5F1PCI2 = 0x40000000UL'; then
    ok "PG5F1PCI2 set to 0x40000000 (CMP3 -> PG5 Fault1)"
  else
    bad "PG5F1PCI2 = 0x40000000UL not found"
  fi
  # 2 lines = the old and new PG5F1PCI2 only
  if [ "$n" -le 2 ]; then ok "no collateral functional changes ($n line(s))"
  else warn "$n functional diff lines - review the list above"; fi
fi

echo "=== 2. ADC4 TRG1SRC must still be 1 on all four channels (sec 0.2) ==="
for ch in 0:0x2230001 1:0x4230001 2:0x230001 3:0x1230001; do
  n="${ch%%:*}"; want="${ch##*:}"
  if grep -q "AD4CH${n}CON1 = ${want}UL;" "$GEN/adc/src/adc4.c"; then
    ok "AD4CH${n}CON1 = ${want} (TRG1SRC=1)"
  else
    got=$(grep -oE "AD4CH${n}CON1 = 0x[0-9A-Fa-f]+UL;" "$GEN/adc/src/adc4.c" | head -1)
    bad "AD4CH${n}CON1 expected ${want}, got: ${got:-<not found>}  <-- STUCK-IN-STANDBY RISK"
  fi
done

echo "=== 3. No collateral edits to cmp1/opa1/uart1 ==="
for f in cmp/src/cmp1.c opa/src/opa1.c uart/src/uart1.c; do
  if git -C "$REPO" diff --quiet -- "dspic33A-pfc-controller.X/mcc_generated_files/$f" 2>/dev/null; then
    ok "$f unchanged"
  else
    warn "$f modified - check whether intentional"
  fi
done

echo "=== 4. file.cmake still lists the hand-written sources (sec 0.3) ==="
FC="$REPO/dspic33A-pfc-controller.X/cmake/dspic33A-pfc-controller/default/.generated/file.cmake"
for s in pfc_app.c pfc_isr.c pfc_trace.c; do
  grep -q "$s" "$FC" && ok "$s in file.cmake" || bad "$s MISSING from file.cmake"
done

echo "=== 5. nbproject still lists them (MCC never maintains this) ==="
NB="$REPO/dspic33A-pfc-controller.X/nbproject/configurations.xml"
for s in pfc_app.c pfc_isr.c pfc_trace.c; do
  grep -q "$s" "$NB" && ok "$s in configurations.xml" || bad "$s MISSING from configurations.xml"
done
echo "  (any NEW MCC .c file must be added here by hand)"

echo "=== 6. App-code MCC fixups still present (sec 0.1) ==="
APP="$REPO/dspic33A-pfc-controller.X/pfc_app.c"
grep -q 'U1CONbits.RXEN = 0U;'    "$APP" && ok "U1CONbits.RXEN = 0"      || bad "RXEN fixup gone"
grep -q 'CMP3_Calibrate();'       "$APP" && ok "CMP3_Calibrate()"        || bad "CMP3_Calibrate gone"
grep -q 'PFC_Vref_Set(0U);'       "$APP" && ok "DAC1DAT zeroed early"    || bad "Vref_Set(0) gone"

echo "=== 7. Interrupt priorities (sec 2) ==="
INT="$GEN/system/src/interrupt.c"
# MCC must own these after the change. Effective priority = MCC value unless
# pfc_app.c still overrides it (code runs after INTERRUPT_Initialize).
chk_int() { # name  register-expr(escaped)  want
  local n="$1" r="$2" w="$3"
  local got
  # Value after '=' only; first match = INTERRUPT_Initialize (Deinitialize sets 4).
  got=$(sed -n "s/.*${r} *= *\([0-9]\+\)U\?;.*/\1/p" "$INT" | head -1)
  if [ "$got" = "$w" ]; then ok "MCC $n = $w"
  else bad "MCC $n expected $w, got ${got:-<not found>}"; fi
}
chk_int "AD2CH0IP" 'IPC22bits\.AD2CH0IP' 6
chk_int "AD3CH0IP" 'IPC25bits\.AD3CH0IP' 5
chk_int "T1IP"     'IPC6bits\.T1IP'      3
chk_int "T2IP"     'IPC6bits\.T2IP'      1

# The three overrides should be GONE once MCC owns the values (work order step 6).
ovr=0
for s in IPC22bits.AD2CH0IP IPC25bits.AD3CH0IP IPC6bits.T1IP; do
  grep -q "$s" "$APP" && { warn "override still in pfc_app.c: $s"; ovr=1; }
done
if [ "$ovr" -eq 0 ]; then
  ok "code overrides removed - MCC is the single source of truth"
else
  echo "       ^ expected until work-order step 6; harmless (code runs after MCC),"
  echo "         but MCC and code must not disagree. Verify T1>T2 still holds."
fi

echo "=== 8. T1 > T2 relationship (load-bearing, sec 2) ==="
# NB: extract the value AFTER '=', not the first digit on the line - "IPC6bits"
# contains a 6. And interrupt.c has two matches per field (Initialize sets the
# configured value, Deinitialize restores the POR default of 4) - take the first.
val_after_eq() { sed -n "s/.*${1} *= *\([0-9]\+\)U\?;.*/\1/p" "$2" | head -1; }
t1=$(val_after_eq 'IPC6bits\.T1IP' "$INT")
t2=$(val_after_eq 'IPC6bits\.T2IP' "$INT")
# Code override wins if still present (it runs after INTERRUPT_Initialize).
grep -q 'IPC6bits.T1IP' "$APP" && t1=$(val_after_eq 'IPC6bits\.T1IP' "$APP")
grep -q 'IPC6bits.T2IP' "$APP" && t2=$(val_after_eq 'IPC6bits\.T2IP' "$APP")
if [ -n "$t1" ] && [ -n "$t2" ] && [ "$t1" -gt "$t2" ]; then
  ok "effective T1=$t1 > T2=$t2 (fast tick can preempt slow tick)"
else
  bad "effective T1=${t1:-?} vs T2=${t2:-?} - 10us tick CANNOT preempt the 1ms tick"
fi
[ "${t2:-0}" -ge 1 ] && ok "T2 >= 1 (priority 0 would disable the interrupt)" \
                     || bad "T2 = ${t2:-?} - priority 0 disables the interrupt"

echo
[ "$fail" -eq 0 ] && echo "RESULT: all hard checks passed." \
                  || echo "RESULT: FAILURES above - do not proceed to Phase 1b."
exit "$fail"
