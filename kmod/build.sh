#!/bin/sh
# Build dts_route.ko with clang (no kernel headers, no linker) and check it offline against the
# C1 03.53.45 captures. Nothing here touches the TV.
#
#   sh build.sh            build + every offline check (needs the captures, see LGDTS)
#   sh build.sh --no-check build only
#
# Output: $OUT (default ../build): dts_route.ko and verify.txt.
# Captures (LG's files, never in this repository): $LGDTS (default ~/.cache/lg-c1-dts) with
# kdump/kallsyms.txt (live /proc/kallsyms), kdump/aud_a60000.bin (kernel text from
# 0xffffffc000a60000) and stockko/btmtk_usb.ko (a stock module of this kernel).
# verify.txt is the check report, including the disassembly of the arming code and the BRK handler.
set -eu
cd "$(dirname "$0")"
LGDTS=${LGDTS:-$HOME/.cache/lg-c1-dts}
OUT=${OUT:-../build}
mkdir -p "$OUT"
KO=$OUT/dts_route.ko
CC=${CC:-clang}

$CC --target=aarch64-linux-gnu -c -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -fno-common \
  -fno-stack-protector -fno-pic -fno-pie -fno-asynchronous-unwind-tables -fno-unwind-tables \
  -mgeneral-regs-only -mcmodel=large -mno-outline-atomics -fno-addrsig -fno-jump-tables \
  -o "$KO" dts_route.c
shasum -a 256 "$KO"
[ "${1:-}" = "--no-check" ] && exit 0

KS=$LGDTS/kdump/kallsyms.txt DUMP=$LGDTS/kdump/aud_a60000.bin STOCK=$LGDTS/stockko/btmtk_usb.ko
for f in "$KS" "$DUMP" "$STOCK"; do [ -f "$f" ] || { echo "missing $f (set LGDTS)"; exit 2; }; done
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0
{
echo "dts_route.ko offline check ($(date -u +%Y-%m-%dT%H:%MZ), $($CC --version | head -1))"
echo "sha256 $(shasum -a 256 "$KO" | cut -d' ' -f1)"

echo; echo "== 1. vermagic (ours vs stock btmtk_usb.ko)"
ours=$(strings -a "$KO" | sed -n 's/^vermagic=//p'); stock=$(strings -a "$STOCK" | sed -n 's/^vermagic=//p')
echo "  ours : $ours"; echo "  stock: $stock"
[ -n "$ours" ] && [ "$ours" = "$stock" ] && echo "  ok" || { echo "  FAIL"; fail=1; }

echo; echo "== 2. sections: no __versions in either (kernel without MODVERSIONS), this_module size"
objdump -h "$STOCK" | grep -q ' __versions ' && { echo "  FAIL: stock has __versions"; fail=1; } || echo "  ok: stock has no __versions"
objdump -h "$KO" | grep -q ' __versions ' && { echo "  FAIL: ours has __versions"; fail=1; } || echo "  ok: ours has no __versions"
for ko in "$STOCK" "$KO"; do
  sz=$(objdump -h "$ko" | awk '$2 == ".gnu.linkonce.this_module" { print $3 }')
  echo "  $(basename "$ko"): .gnu.linkonce.this_module size 0x$sz"
  [ "$sz" = "00000300" ] || { echo "  FAIL"; fail=1; }
done

echo; echo "== 3. relocations (types the 4.4 arm64 loader applies; no ADRP; init at +0x158, no exit)"
objdump -r "$KO" > "$TMP/rel"
awk '/^RELOCATION RECORDS/ { sec = $4 } /R_AARCH64/ { print sec, $2 }' "$TMP/rel" | sort | uniq -c | sed 's/^/  /'
bad=$(awk '/R_AARCH64/ { print $2 }' "$TMP/rel" | sort -u | grep -vE '^R_AARCH64_(ABS64|ABS32|PREL32|CALL26|JUMP26|MOVW_UABS_G0_NC|MOVW_UABS_G1_NC|MOVW_UABS_G2_NC|MOVW_UABS_G3)$' || true)
[ -z "$bad" ] && echo "  ok: all types supported" || { echo "  FAIL: unsupported types: $bad"; fail=1; }
awk '/RELOCATION RECORDS FOR \[\.gnu\.linkonce\.this_module\]/ { on = 1; next } /^RELOCATION RECORDS/ { on = 0 } on && /R_AARCH64/' "$TMP/rel" | sed 's/^/  this_module: /'
awk '/RELOCATION RECORDS FOR \[\.gnu\.linkonce\.this_module\]/ { on = 1; next } /^RELOCATION RECORDS/ { on = 0 } on && /R_AARCH64/ { print $1 }' "$TMP/rel" | tr '\n' ' ' > "$TMP/tm"
[ "$(cat "$TMP/tm")" = "0000000000000158 " ] && echo "  ok: init at 0x158 only (no exit: rmmod refused by design)" || { echo "  FAIL: this_module relocations at $(cat "$TMP/tm")"; fail=1; }

echo; echo "== 4. imports (undefined symbols) and every kernel name the module uses, against kallsyms"
nm -u "$KO" | awk '{ print $NF }' | sort > "$TMP/imports"
sed 's/^/  import: /' "$TMP/imports"
cc -std=c99 -O2 -Wall -Wextra -Werror -o "$TMP/check" check.c
"$TMP/check" "$KS" "$DUMP" ffffffc000a60000 $(sed 's/^/ksymtab:/' "$TMP/imports") | sed 's/^/  /'
"$TMP/check" "$KS" "$DUMP" ffffffc000a60000 $(sed 's/^/ksymtab:/' "$TMP/imports") > /dev/null || fail=1
echo "  kallsyms_lookup_name targets = the DR_FUNCTIONS rows + DR_EXTRA_LOOKUPS above, plus earc_hold_state"
echo "  (earc_hold's symbol; must be absent: its presence refuses the load)"
grep -qE ' earc_hold_state$' "$KS" && { echo "  FAIL: earc_hold_state in the capture"; fail=1; } || echo "  ok: earc_hold_state absent from the capture"

echo; echo "== 5. disassembly: BRK handler, hook dispatch, arming (dr_init and helpers), resume slots"
for fn in dr_break dr_apply dr_translate dr_init dr_verify dr_fill_slots dr_patch_sites dr_patch dr_sites_hold; do
  if objdump -d --no-show-raw-insn --disassemble-symbols=$fn "$KO" > "$TMP/d" 2>/dev/null && grep -q "<$fn>:" "$TMP/d"; then
    sed -n "/<$fn>:/,\$p" "$TMP/d"
  else
    echo "  ($fn inlined)"
  fi
done
objdump -d --disassemble-symbols=dr_slots "$KO" | sed -n '/<dr_slots>:/,$p'
echo; echo "  BRK immediate check: the module text must contain no BRK of ours (only the kernel sites get it)"
objdump -d "$KO" | grep -iE 'brk\s+#0xd75' && { echo "  FAIL"; fail=1; } || echo "  ok"

echo; [ $fail = 0 ] && echo "ALL OFFLINE CHECKS OK" || echo "OFFLINE CHECKS FAILED"
} > "$OUT/verify.txt" 2>&1 || true
tail -1 "$OUT/verify.txt"
grep -q '^ALL OFFLINE CHECKS OK$' "$OUT/verify.txt"
