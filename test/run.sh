#!/bin/sh
# make check: the real core and shim, with fake_child.c in place of PICO-8 and host.c as the frontend.
B=$(cd "${B:-build}" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
bad=0
unset P8N_BIN P8N_EXE P8N_START P8N_SHIM P8N_HOME P8N_ROOT P8N_PATH P8N_LIBS LD_PRELOAD LD_LIBRARY_PATH
export SYSTEM_DIR="$T/sys" SAVE_DIR="$T/save"
mkdir -p "$SYSTEM_DIR" "$T/bin" "$T/my carts"
CART="$T/my carts/a.p8"
HOME8="$SAVE_DIR/pico8-native"
: >"$CART"
printf '#!/bin/sh\nenv\n' >"$T/bin/wget"
chmod +x "$T/bin/wget"

ok() {   # NAME, then a test command
	n=$1; shift
	if "$@"; then echo "  ok    $n"; else echo "  FAIL  $n"; bad=1; fi
}
host() {   # FAKE CONTENT COMMAND...; what it prints lands in $T/out
	how=$1; shift
	FAKE=$how timeout 60 "$B/host" "$B/pico8_native_libretro.so" "$@" >"$T/out" 2>"$T/err"
}
# num LINE FIELD: from the LINE-th "runs" line; frames 4, samples 6, worst 8, fake frames 15, loops 16,
# sound calls 17, keys 18, text 19, mouse 20, key downs 21
num() { awk -v l="$1" -v f="$2" '/^runs/ && ++n == l { print $f }' "$T/out"; }
is() { awk "BEGIN { exit !($1) }"; }
gone() { ! kill -0 "$1" 2>/dev/null; }

suite() {
	echo "$1"
	rm -rf "$SYSTEM_DIR"/* "$SAVE_DIR"
	cp "$B/$2" "$SYSTEM_DIR/pico8_64"

	host 60 "$CART" run 60 run 600 pad 1 run 1 pad 82 run 1 pad 0 run 1 touch 100 20 run 1 touch - run 1 type 'aé
' run 5 unload
	ok "60 fps: a picture in every run"           is "$(num 2 4) == 600"
	ok "sound: 367.5 samples a run"               is "($(num 2 6) - 220500)^2 <= 736^2"
	ok "a press shows in the same run"            [ "$(num 3 18)" = 1 ]
	ok "several buttons"                          [ "$(num 4 18)" = 82 ]
	ok "and let go"                               [ "$(num 5 18)" = 0 ]
	ok "touch"                                    [ "$(num 6 20)" = 641401 ]
	ok "finger lifted"                            [ "$(num 7 20)" = 641400 ]
	ok "Return typed"                             is "$((0x$(num 8 21) & 255)) == 40"
	ok "quit saves"                               [ -f "$HOME8/saved" ]
	ok "quit is quick"                            is "$(awk '/^unload/ { print $2 }' "$T/out") < 500"
	ok "arguments"                                [ "$(sed 1d "$HOME8/args" | tr '\n' ' ')" = \
		"-home $HOME8 -root_path $T/my carts -desktop $HOME8/desktop -joystick 0 -pixel_perfect 1 -run $CART " ]

	host 30 "$CART" run 60 run 600
	ok "30 fps: a picture in every second run"    is "$(num 2 4) == 300"
	host menu "$CART" run 60 run 300
	ok "redrawing without limit: one per run"     is "$(num 2 4) == 300 && $(num 2 15) - $(num 1 15) == 300"

	cpu='awk "{ print \"cpu\", \$14 + \$15 }" /proc/$CHILD/stat'
	host 60 "$CART" run 60 sh "$cpu" sleep 2000 sh "$cpu" run 1 run 60
	ok "pause: no work"                           [ "$(grep -c "$(grep -m1 cpu "$T/out")" "$T/out")" = 2 ]
	ok "pause: stands still, no burst after"      is "$(num 2 16) - $(num 1 16) < 40 && $(num 2 17) - $(num 1 17) <= 1 && $(num 3 4) <= 60"

	host hang "$CART" run 60 run 200
	ok "hung child: no run over 12 ms"            is "$(num 2 8) < 12"

	host stubborn "$CART" run 10 sh 'echo $CHILD' unload
	ok "ignores quit: dead in under 2 s"          is "$(awk '/^unload/ { print $2 }' "$T/out") < 2000"
	ok "  and gone"                               gone "$(sed -n 3p "$T/out")"

	FAKE=60 "$B/host" "$B/pico8_native_libretro.so" "$CART" run 10 sh "echo \$CHILD >$T/pid" run 6000 >/dev/null 2>&1 &
	h=$!
	sleep 2; kill -9 $h; wait $h 2>/dev/null; sleep 0.3
	ok "kill -9 of the frontend leaves no child"  gone "$(cat "$T/pid")"
	# while paused, too
	FAKE=60 "$B/host" "$B/pico8_native_libretro.so" "$CART" run 10 sh "echo \$CHILD >$T/pid" sleep 60000 >/dev/null 2>&1 &
	h=$!
	sleep 1; kill -9 $h; wait $h 2>/dev/null; sleep 0.3
	ok "  nor when paused"                        gone "$(cat "$T/pid")"

	LEAK="$CART" host 60 "$CART" run 10 sh 'ls -l /proc/$CHILD/fd; grep Threads /proc/$CHILD/status'
	ok "none of the frontend's files"             is "$(grep -c 'a\.p8' "$T/out") == 0 && $(grep -c -- '->' "$T/out") > 3"
	ok "one thread"                               [ "$(awk '/^Threads/ { print $2 }' "$T/out")" = 1 ]

	P8N_PATH="$T/bin" P8N_LIBS="$T/lib" LD_LIBRARY_PATH="$T/other" host sh "$CART" run 60
	ok "system(): our wget"                       [ -s "$HOME8/wget" ]
	ok "  without the shim or P8N_LIBS"           [ "$(grep -hE '^LD_' "$HOME8/env" "$HOME8/wget" | sort -u)" = "LD_LIBRARY_PATH=$T/other" ]
	ok "  nor the shared memory"                  is "$(grep -c memfd "$HOME8/fds") == 0 && $(grep -c -- '->' "$HOME8/fds") > 2"

	host 60 "" run 10
	ok "no content: Splore"                       is "$(grep -c -- '^-splore' "$HOME8/args") == 1 && $(grep -c -- '^-run' "$HOME8/args") == 0"
	host 60 "$T/nowhere/SPLORE.p8" run 10
	ok "a name like Splore.p8, no file"           [ "$(tail -1 "$HOME8/args")" = -splore ]
	host 60 "$CART" run 30 reset run 30
	ok "reset starts it again"                    is "$(num 2 15) < 60 && $(num 2 4) >= 28"

	# P8N_START: the words load the shim, the core neither looks for one nor sets LD_PRELOAD
	cat >"$T/start" <<-S
		#!/bin/sh
		echo "\$1 \${LD_PRELOAD-unset}" >"$T/started"
		shift
		LD_PRELOAD="$REAL_SHIM" exec "\$@"
	S
	chmod +x "$T/start"
	P8N_SHIM=/nowhere.so P8N_START="$T/start	two words" host 60 "$CART" run 60
	ok "P8N_START loads the shim itself"          is "$(num 1 4) >= 58"
	ok "  no LD_PRELOAD from the core"            [ "$(cat "$T/started")" = "two words unset" ]
}

fails() {   # NAME, words the log must have
	ok "$1" is "$(grep -c '^load failed' "$T/out") == 1 && $(grep -c "$2" "$T/err") >= 1"
}

REAL_SHIM="$B/pico8_native_shim64.so"
suite "64-bit PICO-8" fake64

echo "failures"
host 60 "$T/nowhere/b.p8";               fails "missing cart" "cannot read the cart"
host exit "$CART";                       fails "ends at once" "ended before its first picture"
P8N_SHIM=/nowhere.so host 60 "$CART";    fails "missing shim" "shim is missing"
P8N_START=/nowhere host 60 "$CART";      fails "P8N_START that is not there" "could not run /nowhere"
echo 'const char *SDL_GetVideoDriver(int i) { return i ? "x11" : "kmsdrm"; }' | ${CC:-cc} -shared -fPIC -o "$T/nodummy.so" -x c -
P8N_START="/usr/bin/env	LD_PRELOAD=$REAL_SHIM:$T/nodummy.so" host 60 "$CART"
                                         fails "SDL2 without the dummy driver" "This SDL2 cannot run without a screen"
rm "$SYSTEM_DIR/pico8_64"
host 60 "$CART";                         fails "missing program" "PICO-8 not found"

if $MAKE -s shim32 "$B/fake32" CC32="$CC32" B="$B" >"$T/make32" 2>&1; then
	REAL_SHIM="$B/pico8_native_shim32.so"
	suite "32-bit PICO-8" fake32
else
	echo "32-bit PICO-8: SKIPPED, no 32-bit libc or SDL2 here (test/Dockerfile has them)"
fi
[ $bad = 0 ] && echo "all passed" || echo "FAILED"
exit $bad
