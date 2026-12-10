#!/bin/sh
# Chuan bi ban demo trong ~/ossim-demo (KHONG sua repo goc).
# Dung: sh report/demo/kit/setup.sh        (chay trong WSL/Ubuntu, tu thu muc goc repo)
set -eu
kit=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$kit/../../.." && pwd)
dst=${DEMO_DIR:-$HOME/ossim-demo}

for t in gcc g++ make gdb stdbuf; do
    command -v "$t" >/dev/null 2>&1 || { echo "THIEU: $t  (sudo apt install build-essential gdb verilator)"; exit 1; }
done
[ -f "${VERILATOR_ROOT:-/usr/share/verilator}/include/verilated.cpp" ] || {
    echo "THIEU: verilator (sudo apt install verilator)"; exit 1; }

# Chi ghi de thu muc do chinh script nay tao ra
if [ -e "$dst" ] && [ ! -f "$dst/.ossim-demo-kit" ]; then
    echo "$dst da ton tai va khong phai do script nay tao. Dat DEMO_DIR=<thu muc khac>."; exit 1
fi
mkdir -p "$dst"; : > "$dst/.ossim-demo-kit"
rm -rf "$dst/src" "$dst/include" "$dst/input" "$dst/tests" "$dst/obj" "$dst/os"
cp -r "$repo/src" "$repo/include" "$repo/input" "$repo/tests" "$repo/Makefile" "$dst/"
cp -r "$kit/input/." "$dst/input/"
cp "$kit/run.sh" "$dst/run.sh"

# So dong cua dau do duoc tim theo noi dung, khong ghi cung
ln_of() { grep -n "mstat.$1++" "$dst/src/libmem.c" | head -1 | cut -d: -f1; }
sed -e "s/@UR@/$(ln_of user_reads)/"  -e "s/@UW@/$(ln_of user_writes)/" \
    -e "s/@KR@/$(ln_of kern_reads)/"  -e "s/@KW@/$(ln_of kern_writes)/" \
    "$kit/probe.gdb.in" > "$dst/probe.gdb"

cd "$dst"
echo "== make all"
make all > build.log 2>&1 || { tail -20 build.log; echo "BUILD THAT BAI"; exit 1; }
make dma >> build.log 2>&1 || { tail -20 build.log; echo "BUILD DMA THAT BAI"; exit 1; }
mkdir -p golden
for s in mlq vm prot async bus; do
    sh run.sh "$s" > "golden/$s.log" 2>&1 && echo "golden/$s.log: $(wc -l < "golden/$s.log") dong"
done
./dma_testbench > golden/testbench.log 2>&1 && echo "golden/testbench.log: $(grep -c PASS golden/testbench.log) PASS"
echo "XONG. cd $dst roi: sh run.sh mlq | vm | prot | async | bus"
