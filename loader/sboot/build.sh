#!/bin/bash
# Build the loader of a phone that S-Boot starts: build/sboot/BOARD/Image (an arm64 Linux Image that
# tools/sboot/mkboot.py gzips into the BOOT image). MMU off means device memory: no SIMD, strict
# alignment, no builtins; linked at 0 with no absolute relocation, since S-Boot puts it anywhere.
#
#   HAKIOS_BOARD=NAME   the board (default: xcover5)
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BOARD=${HAKIOS_BOARD:-xcover5}
OUT=$ROOT/build/sboot/$BOARD
mkdir -p "$OUT"

get() { python3 "$ROOT/tools/boards.py" get "$BOARD" "$1"; }
{
	echo "/* Made by loader/sboot/build.sh from devices/$BOARD/board.toml: not kept, not edited. */"
	echo "#define SBOOT_BOARD_NAME     \"$BOARD\""
	for key in xnu_base xnu_size log_loader log_kernel log_size initrd_low initrd_high; do
		echo "#define SBOOT_$(echo $key | tr a-z A-Z)  $(get sboot.$key)ULL"
	done
	dbg=$(cd "$ROOT" && python3 -c "import sys; sys.path.insert(0, 'tools'); import boards; s, b = boards.load(); print(hex(s[b['$BOARD']['soc']].get('blocks', {}).get('cpu_debug', 0)))")
	[ "$dbg" = 0x0 ] || echo "#define SBOOT_CPU_DEBUG  ${dbg}ULL"
	# the touch controller's firmware step, on a board that lists touch-nt36525: the SoC's blocks it needs
	(cd "$ROOT" && python3 -c "
import sys; sys.path.insert(0, 'tools'); import boards
s, b = boards.load(); board = b['$BOARD']; blocks = s[board['soc']].get('blocks', {})
if 'touch-nt36525' in board.get('features', []):
    print('#define SBOOT_TOUCH_NT36525  1')
    for k in ('cmu_top', 'cmu_cmgp', 'sysreg_cmgp', 'usi_cmgp0', 'pinctrl_cmgp', 'spi_cmgp0'):
        print('#define SBOOT_%s  %#xULL' % (k.upper(), blocks[k]))
")
	v=$(get sboot.panic_log 2>/dev/null) && echo "#define SBOOT_PANIC_LOG  ${v}ULL"
	v=$(get sboot.gic_dist 2>/dev/null) && echo "#define SBOOT_GIC_DIST  ${v}ULL"
	for key in watcher_mpidr watched_cores cpu_debug_stride key_voldown key_voldown_bit key_volup key_volup_bit; do
		v=$(get sboot.$key 2>/dev/null) && echo "#define SBOOT_$(echo $key | tr a-z A-Z)  ${v}u"
	done
	echo "#define SBOOT_FB_BASE        $(get display.fb_base)ULL"
	echo "#define SBOOT_FB_PITCH       $(get display.fb_pitch)u"
	echo "#define SBOOT_FB_WIDTH       $(get display.width)u"
	echo "#define SBOOT_FB_HEIGHT      $(get display.height)u"
} > "$OUT/sboot_board.h"

# the font: loader/build.sh's (swift on macOS), or a blank one
FONT=$ROOT/build/loader/font8x16.h
if [ ! -f "$FONT" ]; then
	mkdir -p "$ROOT/build/loader"
	if [ "$(uname -s)" = Darwin ] && swift "$ROOT/tools/mkfont8x16.swift" > "$FONT.new" 2>/dev/null; then
		mv "$FONT.new" "$FONT"
	else
		rm -f "$FONT.new"
		echo "build.sh: no font could be made on this machine: the loader's text on the panel is blank (its log zone is whole)"
		echo 'static const unsigned char font8x16[95][16] = { { 0 } };' > "$FONT"
	fi
fi

if [ -x "$ROOT/build/zig/zig" ]; then LLD=("$ROOT/build/zig/zig" ld.lld)
elif command -v ld.lld >/dev/null; then LLD=(ld.lld)
else echo "build.sh: no ld.lld: run tools/get-zig.sh" >&2; exit 1; fi

CFLAGS=(--target=aarch64-linux-gnu -ffreestanding -nostdlib -fno-builtin -fno-pic -fno-stack-protector
	-mgeneral-regs-only -mstrict-align -Os -Wall -Wextra -Werror -I"$OUT" -I"$ROOT/build/loader")
clang "${CFLAGS[@]}" -c "$HERE/start.S" -o "$OUT/start.o"
clang "${CFLAGS[@]}" -c "$HERE/sboot.c" -o "$OUT/sboot.o"
"${LLD[@]}" -T "$HERE/link.ld" --no-pie -o "$OUT/sboot.elf" "$OUT/start.o" "$OUT/sboot.o"
"${LLD[@]}" -T "$HERE/link.ld" --no-pie --oformat binary -o "$OUT/Image" "$OUT/start.o" "$OUT/sboot.o"
# Nothing may need the load address: the image runs where S-Boot puts it.
if command -v llvm-readelf >/dev/null; then READELF=llvm-readelf; elif command -v readelf >/dev/null; then READELF=readelf; fi
if [ -n "$READELF" ]; then
	abs=$($READELF -r "$OUT/sboot.o" | grep -c "ABS64" || true)
	[ "$abs" = 0 ] || { echo "build.sh: $abs absolute relocations in sboot.o: it would not run where S-Boot puts it" >&2; exit 1; }
fi
# The file as long as the image says it is (header image_size = _end: bss and stack included), as the
# older XCover5 loader had it: what S-Boot reserves for a kernel then covers all of it.
end=$(nm "$OUT/sboot.elf" | awk '$3 == "_end" { print $1 }')
python3 -c "import sys; p, n = sys.argv[1], int(sys.argv[2], 16); d = open(p, 'rb').read(); open(p, 'wb').write(d + bytes(max(0, n - len(d))))" "$OUT/Image" "$end"
echo "build.sh: $BOARD: $(wc -c < "$OUT/Image" | tr -d ' ') bytes in build/sboot/$BOARD/Image"
