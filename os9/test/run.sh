#!/bin/sh
# Runs the Mac OS 9 receiver's core (os9/rx_core.c) on Linux against the fake
# Macs in test/sim: keyboard/mouse signing and sound, the picture stream, and
# pairing. Usage: sh os9/test/run.sh   (needs gcc; ~40 s)
set -e
cd "$(dirname "$0")"
R=../..
C=$R/host/Sources/CCodec
SIM=$R/test/sim
OUT=${TMPDIR:-/tmp}/os9sim.$$
mkdir -p "$OUT"
cp -R $SIM/fixture/home "$OUT/home"
cp $SIM/fixture/hostsim.key "$OUT/"
CODEC="$C/g4codec.c $C/g4auth.c $C/g4nacl.c $C/g4yuv_altivec.c"
gcc -O1 -g -Wall -Wno-unused-parameter -DRX_TEST -I$C/include -I.. -o "$OUT/rx" rx_test_plat.c ../rx_core.c $CODEC -lm
gcc -O1 -w -I$C/include -o "$OUT/fake_mac_input" $SIM/fake_mac_input.c $CODEC -lm
gcc -O1 -w -I$C/include -o "$OUT/fake_mac_stream" $SIM/fake_mac_stream.c $CODEC -lm
cd "$OUT"
fail=0

echo "== keyboard, mouse and sound =="
HOME=$PWD/home timeout 9 ./rx > rx1.log 2>&1 &
sleep 0.3
if timeout 8 ./fake_mac_input > mac1.log; then echo "ok"; else echo "FAILED"; fail=1; fi
wait || true
grep "signed" mac1.log
grep "FAKE: played" rx1.log || { echo "no sound played"; fail=1; }

echo "== picture stream (32-bit) =="
NOKEYS=1 DEPTH=32 HOME=$PWD/home timeout 22 ./rx > rx2.log 2>&1 &
sleep 0.3
if STREAM=1 timeout 20 ./fake_mac_stream known > mac2.log; then echo "ok"; else echo "FAILED"; fail=1; fi
wait || true
grep "PONG" mac2.log || true
grep "FAKE: .* draws" rx2.log || { echo "no drawing happened"; fail=1; }
grep -q "screen rows not matching: 0$" rx2.log || { echo "SCREEN DOESN'T MATCH"; fail=1; }

echo "== picture stream (16-bit, like a Twentieth Anniversary Mac) =="
NOKEYS=1 DEPTH=16 W=800 H=600 HOME=$PWD/home timeout 22 ./rx > rx3.log 2>&1 &
sleep 0.3
if STREAM=1 timeout 20 ./fake_mac_stream known > mac3.log; then echo "ok"; else echo "FAILED"; fail=1; fi
wait || true
grep "FAKE: .* draws" rx3.log || { echo "no drawing happened"; fail=1; }
grep -q "screen rows not matching: 0$" rx3.log || { echo "SCREEN DOESN'T MATCH"; fail=1; }

echo "== small changes, like typing (16-bit, 800x600): only the changed columns are copied =="
NOKEYS=1 DEPTH=16 W=800 H=600 HOME=$PWD/home timeout 22 ./rx > rx4.log 2>&1 &
sleep 0.3
if SMALL=1 STREAM=1 timeout 20 ./fake_mac_stream known > mac4.log; then echo "ok"; else echo "FAILED"; fail=1; fi
wait || true
grep "FAKE: copied" rx4.log
grep -q "screen rows not matching: 0$" rx4.log || { echo "SCREEN DOESN'T MATCH"; fail=1; }

echo "== video at thousands of colours (16-bit, half resolution) =="
NOKEYS=1 DEPTH=16 W=800 H=600 SCREENIMG=$PWD/screen5.raw HOME=$PWD/home timeout 22 ./rx > rx5.log 2>&1 &
sleep 0.3
if MODELIMG=$PWD/model5.raw VIDEO=1 STREAM=1 timeout 20 ./fake_mac_stream known > mac5.log; then echo "ok"; else echo "FAILED"; fail=1; fi
wait || true
if cmp -s screen5.raw model5.raw; then echo "screen = what the Mac sent, byte for byte"; else echo "SCREEN DIFFERS FROM THE MAC'S MODEL"; fail=1; fi
grep "video rects" mac5.log
grep -q "sent [1-9][0-9]* video rects" mac5.log || { echo "no video was sent"; fail=1; }
grep -i "error\|bad frame" rx5.log && fail=1
grep -q "screen rows not matching: 0$" rx5.log || { echo "SCREEN DOESN'T MATCH"; fail=1; }
grep "FAKE: .* draws" rx5.log

[ $fail = 0 ] && echo "ALL OS 9 CORE SIMULATIONS PASSED" || echo "Logs: $OUT"
exit $fail
