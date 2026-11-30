#!/bin/bash
# One image for Odin from a kernel: the device tree (tools/sboot/mkadt.py), the payload
# (loader/mkpayload.py: kernel, adt, cmdline), the loader (loader/sboot/build.sh, unless LOADER= names one
# already built) and the BOOT image made from your phone's own (tools/sboot/mkboot.py).
#
#   tools/sboot/mkimage.sh KERNEL STOCK_BOOT.img OUT.img [boot-arg ...]
#
# Writes OUT.img and OUT.tar (Odin's AP slot). Without boot-args: the first boot's, the kernel's text on
# the panel, one core. The device tree offers as many cores as cpus= says.
#   HAKIOS_BOARD=NAME   (default xcover5)    LOADER=Image   a loader built elsewhere (the kernel CI's)
#   TOUCH_FW=FILE       appended for the loader's touch step
#   RAMDISK=FILE        the small root image (userland/root.apfs): /dev/md1, as with the root on the flash
#   MEM=BYTES           the kernel's RAM, less than the board's [sboot] xnu_size (the loader reads it from the tree)
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BOARD=${HAKIOS_BOARD:-xcover5}
[ $# -ge 3 ] || { sed -n 2,12p "$0" >&2; exit 2; }
KERNEL=$1 STOCK=$2 OUT=$3
shift 3
ARGS="$*"
[ -n "$ARGS" ] || ARGS="-v keepsyms=1 cpus=1 phys_timer=1 mtk_uart=0 wdt=-1"
CPUS=$(printf '%s\n' $ARGS | sed -n 's/^cpus=//p' | tail -1)
WORK=$ROOT/build/sboot/$BOARD
mkdir -p "$WORK"

python3 "$ROOT/tools/sboot/mkadt.py" "$BOARD" "$WORK/device-tree.adt" ${CPUS:+--cpus "$CPUS"} ${RAMDISK:+--ramdisk1} ${MEM:+--mem "$MEM"}
python3 "$ROOT/loader/mkpayload.py" -o "$WORK/payload.bin" kernel="$KERNEL" adt="$WORK/device-tree.adt" 	${RAMDISK:+ramdisk="$RAMDISK"} --cmdline "$ARGS"
if [ -z "$LOADER" ]; then
	HAKIOS_BOARD=$BOARD "$ROOT/loader/sboot/build.sh"
	LOADER=$WORK/Image
fi
python3 "$ROOT/tools/sboot/mkboot.py" "$STOCK" "$LOADER" "$WORK/payload.bin" "$OUT" --tar "${OUT%.img}.tar" \
	${TOUCH_FW:+--touch-fw "$TOUCH_FW"}
echo "mkimage.sh: boot-args: $ARGS"
sha256sum "${OUT%.img}.tar" 2>/dev/null || shasum -a 256 "${OUT%.img}.tar"
