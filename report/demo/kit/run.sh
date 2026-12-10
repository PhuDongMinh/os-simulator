#!/bin/sh
# sh run.sh mlq|vm|prot|async|bus
#   mlq, async      : chay ./os truc tiep
#   vm, prot, bus   : chay CUNG binary ./os duoi gdb voi dau do chi-doc (probe.gdb)
cd "$(dirname "$0")"
# Bo dong dia chi host cua bang trang va dong so sanh bang phang cho gon man hinh
trim() { grep -v -e 'PDG=' -e '^Dprintf' -e 'libthread_db' -e 'flat 1-level' -e '^libread:' -e '^\[Inferior' -e '^$'; }
probe() { gdb -q -batch -x probe.gdb --args ./os "$1" 2>&1 | trim; }
case "${1:-}" in
mlq)   ./os demo_mlq | trim | grep -v '^\[STAT\]' ;;
vm)    probe demo_vm ;;
prot)  probe demo_prot ;;
async) ./os demo_dma | trim | grep -v '^\[STAT\]' ;;
bus)   probe demo_dma | grep -e '\[MMU\]' -e '\[BUS\]' -e '\[DMA\]' -e 'DMA completed' -e 'IRQ' -e 'ALLOC' -e 'kmalloc' ;;
*)     echo "Dung: sh run.sh mlq|vm|prot|async|bus"; exit 1 ;;
esac
