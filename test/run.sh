#!/bin/sh
# make check: the real core and shim, with fake_child.c in place of PICO-8 and host.c as the frontend.
B=$(cd "${B:-build}" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
bad=0
unset CORE P8N_BIN P8N_EXE P8N_START P8N_SHIM P8N_HOME P8N_ROOT P8N_PATH P8N_LIBS LD_PRELOAD LD_LIBRARY_PATH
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
host() {   # FAKE CONTENT COMMAND...; what it prints lands in $T/out. CORE: the real one where its time limit matters
	how=$1; shift
	FAKE=$how timeout 60 "$B/host" "$B/${CORE:-patient_libretro.so}" "$@" >"$T/out" 2>"$T/err"
}
# num LINE FIELD: from the LINE-th "runs" line; frames 4, samples 6, worst 8, fake frames 15, loops 16,
# sound calls 17, keys 18, text 19, mouse 20, key downs 21, pieces of memory 22
num() { awk -v l="$1" -v f="$2" '/^runs/ && ++n == l { print $f }' "$T/out"; }
is() { awk "BEGIN { exit !($1) }"; }
gone() { ! kill -0 "$1" 2>/dev/null; }

setarch -R true 2>/dev/null && fixed=1 || fixed=0   # containers may forbid it: podman run --security-opt seccomp=unconfined

suite() {
	echo "$1"
	rm -rf "$SYSTEM_DIR"/* "$SAVE_DIR"
	cp "$B/$2" "$SYSTEM_DIR/pico8_64"
	head -c 1700000 /dev/urandom >"$SYSTEM_DIR/pico8.dat"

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
		"-home $HOME8 -root_path $T/my carts -desktop $HOME8/desktop -joystick 0 -pixel_perfect 1 -kiosk -run $CART " ]

	host 30 "$CART" run 60 run 600
	ok "30 fps: a picture in every second run"    is "$(num 2 4) == 300"
	host menu "$CART" run 60 run 300
	ok "redrawing without limit: one per run"     is "$(num 2 4) == 300 && $(num 2 15) - $(num 1 15) == 300"

	cpu='awk "{ print \"cpu\", \$14 + \$15 }" /proc/$CHILD/stat'
	host 60 "$CART" run 60 sh "$cpu" sleep 2000 sh "$cpu" run 1 run 60
	ok "pause: no work"                           [ "$(grep -c "$(grep -m1 cpu "$T/out")" "$T/out")" = 2 ]
	ok "pause: stands still, no burst after"      is "$(num 2 16) - $(num 1 16) < 40 && $(num 2 17) - $(num 1 17) <= 1 && $(num 3 4) <= 60"

	CORE=pico8_native_libretro.so host hang "$CART" run 140 run 9 run 9 run 9 run 9 run 9 run 9 run 9
	# the best of them: a busy machine only makes them longer
	ok "hung child: no run as long as a frame"    is "$(awk '/^runs 9 / { print $8 }' "$T/out" | sort -n | head -1) < 16"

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
	boxes() { grep '^box' "$T/out" | tr -dc 0-9; }
	esc=$(printf '\033')
	host box "" run 10 box pad 16 run 2 box pad 0 run 2 type 'ab
' run 1 box run 9 box pad 16 run 2 box pad 0 type "$esc" run 3 box
	ok "search box: opened, searched, Escape"     [ "$(boxes)" = 122121 ]
	ok "  Escape typed"                           is "$((0x$(num 7 21) & 255)) == 41"
	strip -o "$T/stripped" "$SYSTEM_DIR/pico8_64"
	P8N_BIN="$T/stripped" host box "" run 10 box pad 16 run 2 box pad 0 type 'a
' run 9 box
	ok "  unknown build: it says so"              is "$(boxes) == 0 && $(num 3 19) == 97"
	# started as something else than what runs
	printf '#!/bin/bash\nexport LD_PRELOAD="%s"\nexec -a "%s" "$@"\n' "$REAL_SHIM" "$T/another" >"$T/start"
	chmod +x "$T/start"
	cp "$SYSTEM_DIR/pico8_64" "$T/another"
	P8N_START="$T/start" host box "" run 10 box
	ok "  started by another name"                [ "$(boxes)" = 1 ]
	at=$(($(objdump -d "$T/another" | awk '/<splore_entering_text>:/ { getline; print "0x" $1 }' | tr -d :)))   # address and offset: the same page
	at=$((at - $(readelf -lW "$T/another" | awk '/LOAD.* E / { print $3 " - " $2 }' | sed 's/^/(/; s/$/)/')))
	printf '\252' | dd of="$T/another" bs=1 seek=$at conv=notrunc 2>/dev/null
	P8N_START="$T/start" host box "" run 10 box pad 16 run 2 box
	ok "  another program's file: unknown"        is "$(boxes) == 0 && $(num 2 4) > 0"
	host 60 "$CART" run 30 reset run 30
	ok "reset starts it again"                    is "$(num 2 15) < 60 && $(num 2 4) >= 28"

	host 60 "$CART" run 10 has unload has
	ok "has states: as the size says"             [ "$(grep '^has' "$T/out" | tr -dc 01)" = 1100 ]
	host 60 "" run 10 has
	ok "  none in Splore"                         [ "$(grep '^has' "$T/out" | tr -dc 01)" = 00 ]

	# States. frames: run 1 after a load is the picture after the one that was saved
	mem='grep VmData /proc/$CHILD/status; grep -c . /proc/$CHILD/maps'
	host 60 "$CART" run 60 save "$T/st" run 100 load "$T/st" run 1 run 600 sh "$mem" rounds 200 sh "$mem" run 600
	ok "state: goes on where it was saved"        is "$(num 1 15) + 1 == $(num 3 15)"
	ok "  60 fps and sound after it"              is "$(num 4 4) == 600 && ($(num 4 6) - 220500)^2 <= 736^2"
	ok "  200 rounds, nothing grows"              is "$(grep -c '^rounds ok' "$T/out") == 1 && $(grep -c "$(grep -m1 VmData "$T/out")" "$T/out") == 2"
	ok "  60 fps after them"                      is "$(num 5 4) == 600"
	host 60 "$CART" run 60 save "$T/st" pad 32 run 1 pad 0 run 1 save "$T/big" load "$T/st" run 1 pad 32 run 1 pad 0 run 1 pad 32 run 1 pad 0 run 1 \
		load "$T/big" run 60 load "$T/st" run 60
	ok "  memory grown before and after it"       is "$(num 3 22) == 300 && $(num 4 22) == 0 && $(num 8 22) == 600 && $(num 9 22) == 300 && $(num 10 22) == 0"
	ok "    and still 60 fps"                     is "$(num 9 4) == 60 && $(num 10 4) == 60 && $(num 10 15) == $(num 1 15) + 60"
	if [ $fixed = 1 ]; then
		host 60 "$CART" run 7 load "$T/big" run 1 sh "$cpu" run 600 sh "$cpu" load "$T/st" run 1
		ok "  in a new process"               is "$(num 2 15) > 60 && $(num 2 22) == 300 && $(num 3 4) == 600 && $(num 4 22) == 0"
		ok "    within 10 ms of work a run"   is "$(awk '/^cpu/ { n++; a = b; b = $2 } END { print n == 2 ? b - a : 9999 }' "$T/out") < 600"   # 1/100 s
		host 60 "$CART" load "$T/st" run 1
		ok "  before the first run"           is "$(num 1 15) == 62 || $(num 1 15) == 61"
		LONG=$(head -c 20000 /dev/zero | tr '\0' x) host 60 "$CART" run 7 load "$T/big" run 1 run 60
		ok "  with a larger environment"      is "$(num 2 22) == 300 && $(num 3 4) == 60"
		# glibc's getauxval() knows nothing there if PICO-8 was started by a loader; the environment moves what the loader's read-only memory points to
		printf '#!/bin/sh\nLD_PRELOAD="%s" exec "$@"\n' "$REAL_SHIM:$T/noaux.so" >"$T/start"
		chmod +x "$T/start"
		echo 'unsigned long getauxval(unsigned long t) { (void)t; return 0; }' | $3 -shared -fPIC -o "$T/noaux.so" -x c -
		P8N_START="$T/start" host 60 "$CART" run 60 save "$T/aux" run 1
		LONG=$(head -c 20000 /dev/zero | tr '\0' x) P8N_START="$T/start" host 60 "$CART" run 7 load "$T/aux" run 1 run 60
		ok "  without getauxval"              is "$(grep -c '^load ok load_ms' "$T/out") == 1 && $(num 3 4) == 60"
		# a load that PICO-8 does not survive: dies in the shim's last question before it
		printf '#!/bin/sh\nLD_PRELOAD="%s" exec "$@"\n' "$T/dies.so:$REAL_SHIM" >"$T/start"
		echo '#include <unistd.h>
		unsigned cdata_before_load(const void *c) { (void)c; _exit(9); }' | $3 -shared -fPIC -o "$T/dies.so" -x c -
		P8N_START="$T/start" host 60 "$CART" run 100 save "$T/aux" unload
		P8N_START="$T/start" host 60 "$CART" load "$T/aux" load "$T/aux" run 60 save "$T/aux2" run 60
		ok "  resume kills PICO-8: refused, starts afresh"  is "$(grep -c '^load failed' "$T/out") == 2 && $(grep -c 'starting it again' "$T/err") == 2 && $(num 1 15) < 64 && $(num 2 4) == 60 && $(grep -c '^save ok' "$T/out") == 1"
		P8N_START="$T/start" host 60 "$CART" run 10 load "$T/aux" run 5
		ok "    in play: PICO-8 has ended"    is "$(grep -c '^load failed' "$T/out") == 1 && $(grep -c 'starting it again' "$T/err") == 0 && $(grep -c 'PICO-8 has ended' "$T/err") == 1"
	else
		host 60 "$CART" run 7 load "$T/big" run 1
		ok "  new process refused (random addresses here)"  is "$(num 2 15) == $(num 1 15) + 1 && $(grep -c 'from another' "$T/err") == 1"
	fi
	# one byte of what has to be the same; and a piece missing
	{ head -c 17 "$T/st"; printf '\252'; tail -c +19 "$T/st"; } >"$T/other"
	# damaged: the end is zeros, as after a power cut; one byte differs
	n=$(wc -c <"$T/st"); used=$(od -An -tu4 -j4 -N4 "$T/st" | tr -d ' ')   # the rest is padding
	{ head -c $((used / 2)) "$T/st"; head -c $((n - used / 2)) /dev/zero; } >"$T/cut"
	{ head -c $((used - 5000)) "$T/st"; printf '\252\125\252'; tail -c +$((used - 4996)) "$T/st"; } >"$T/byte"
	head -c 100000 "$T/st" >"$T/short"
	host 60 "$CART" run 60 load "$T/other" run 1 load "$T/short" run 1 load "$CART" run 1
	ok "  another's state is refused"             is "$(grep -c '^load failed' "$T/out") == 3 && $(grep -c 'from another' "$T/err") == 1"
	ok "    and the game goes on"                 is "$(num 4 15) == $(num 1 15) + 3"
	host 60 "$CART" run 60 load "$T/cut" run 1 load "$T/byte" run 1
	ok "  a damaged one too"                      is "$(grep -c 'is damaged' "$T/err") == 2 && $(num 3 15) == $(num 1 15) + 2"
	# pico8.dat: 1.6 MB of it in memory, and not in the state
	{ head -c 70000 "$SYSTEM_DIR/pico8.dat"; printf x; tail -c +70002 "$SYSTEM_DIR/pico8.dat"; } >"$T/dat2"
	cp "$SYSTEM_DIR/pico8.dat" "$T/dat1"
	n=$(gzip -c "$T/st" | wc -c)
	host 60 "$CART" run 60 save "$T/st" run 1 sh "cp $T/dat2 $SYSTEM_DIR/pico8.dat" load "$T/st" run 1 save "$T/own" sh "rm $SYSTEM_DIR/pico8.dat" \
		load "$T/st" run 1 save "$T/whole" run 9 load "$T/whole" run 1 sh "cp $T/dat1 $SYSTEM_DIR/pico8.dat" load "$T/st" run 1
	ok "  pico8.dat is not in it"                 is "$n < 1000000 && $(gzip -c "$T/whole" | wc -c) > 1400000"
	ok "    another one, or none: refused"        is "$(grep -c 'pico8.dat is another' "$T/err") == 2 && $(num 4 15) == $(num 2 15) + 2"
	ok "    saved without it"                     is "$(num 6 15) == $(num 4 15) + 1 && $(num 6 22) == 0"
	ok "    there again"                          is "$(num 7 15) == $(num 2 15) && $(num 7 22) == 0"
	# Cartdata. The date must not matter, unless PICO-8 itself has set it: touch makes it a later or an earlier one
	cd="$HOME8/cdata/a.p8d.txt"
	host 60 "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 1 sh "echo 664 >'$cd'; touch -d '+1 min' '$cd'" load "$T/st" \
		pad 0 run 1 pad 16 run 1 pad 0 sh "touch -d '+1 min' '$cd'" load "$T/st" run 1
	ok "  newer cartdata is kept, once"           [ "$(cat "$cd.kept")" = 664 ]
	host 60 "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 1 sh "echo 665 >'$cd'; touch -d '+1 min' '$cd'" load "$T/st" \
		run 1 reset run 90 save "$T/st" sh "echo 666 >'$cd'; touch -d '+1 min' '$cd'" load "$T/st" run 1
	ok "    also after a reset"                   is "$(cat "$cd.kept") == 665 && $(grep -c '^load ok load_ms' "$T/out") == 2"
	host 60 "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 1 sh "echo 667 >'$cd'; touch -d '+1 min' '$cd'; mkdir '$cd.new'" load "$T/st" \
		run 1 sh "rmdir '$cd.new'" load "$T/st" run 1
	ok "    cannot be kept: refused"              is "$(grep -c 'could not be kept' "$T/err") == 1 && $(grep -c '^load ok load_ms' "$T/out") == 1 && $(num 4 15) == $(num 3 15) + 1 && $(cat "$cd.kept") == 667"
	if [ $fixed = 1 ]; then
		# a resume, tried twice as Diatom does; then the same state picked by the player
		host 60 "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 1
		echo 700 >"$cd"; touch -d '+1 min' "$cd"; echo old >"$cd.kept"
		host 60 "$CART" load "$T/st" load "$T/st" sh "cat '$cd' '$cd.kept' >'$T/after'" run 60 load "$T/st" run 1
		ok "  resume: newer cartdata, refused"    is "$(grep -c 'cartdata on the card is newer' "$T/err") == 2 && $(num 1 15) < 64 && $(tr '\n' ' ' <"$T/after" | grep -c '^700 old $') == 1"
		ok "    picked later: loaded, and kept"   is "$(grep -c '^load ok load_ms' "$T/out") == 1 && $(cat "$cd.kept") == 700"
		touch -d '-3 days' "$cd"
		host 60 "$CART" load "$T/st" run 1
		ok "    newer by a clock set back"        is "$(grep -c 'cartdata on the card is newer' "$T/err") == 1"
		rm "$cd"
		host 60 "$CART" load "$T/st" run 1
		ok "    none on the card: loaded"         is "$(grep -c '^load ok load_ms' "$T/out") == 1"
		host 60 "$CART" run 60 pad 16 run 1 pad 0 run 1 save "$T/st" run 1
		touch -d '+400 days' "$cd"
		host 60 "$CART" load "$T/st" run 1
		ok "    the same, whatever its time"      is "$(grep -c '^load ok load_ms' "$T/out") == 1"
		# saved, and quit at once: PICO-8 writes the last change after the state, when it ends
		n=0
		for i in 1 2 3 4 5 6 7 8 9 10; do
			echo 1 >"$cd"
			host late "$CART" run $((60 + i)) pad 16 run 1 pad 0 save "$T/st" unload
			[ "$(cat "$cd")" -gt 50 ] && host late "$CART" load "$T/st" unload && grep -q '^load ok load_ms' "$T/out" && n=$((n + 1))
		done
		ok "    written when it ends: loaded"     is "$n == 10"
		date=$(stat -c %Y "$cd")                  # that one was loaded and quit at once: written again
		host late "$CART" load "$T/st" run 1
		ok "      and again after quitting it"    is "$(grep -c '^load ok load_ms' "$T/out") == 1 && $date % 2 == 0 && $date < 1420900000"
		# a newer file put over that one, which keeps its date
		echo 1 >"$cd"
		host late "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" unload
		cp -p "$cd" "$T/late"
		echo 999 >"$cd.sync"; touch -r "$cd" "$cd.sync"; mv "$cd.sync" "$cd"
		host late "$CART" load "$T/st" run 1
		n=$(grep -c 'cartdata on the card is newer' "$T/err")
		cp -p "$T/late" "$cd"
		host late "$CART" load "$T/st" run 1
		ok "    replaced, with the same date"     is "$n == 1 && $(grep -c '^load ok load_ms' "$T/out") == 1"
		# two states of one moment, a slot and the frontend's own
		echo 1 >"$cd"; echo old >"$cd.kept"
		host late "$CART" run 60 pad 16 run 1 pad 0 save "$T/slot" save "$T/st" unload
		cp -p "$cd" "$T/late"
		host late "$CART" load "$T/st" run 1
		n=$(grep -c '^load ok load_ms' "$T/out")
		cp -p "$T/late" "$cd"
		host late "$CART" run 1 load "$T/slot" run 1
		ok "    a slot, then quit: both loaded"   is "$n == 1 && $(grep -c '^load ok load_ms' "$T/out") == 1 && $(grep -c old "$cd.kept") == 1"
		# two states within a second, the game goes on between them
		echo 1 >"$cd"
		host late "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 5 pad 16 run 1 pad 0 save "$T/st2" unload
		cp -p "$cd" "$T/late"
		host late "$CART" load "$T/st" unload
		n=$(grep -c 'cartdata on the card is newer' "$T/err")
		cp -p "$T/late" "$cd"
		host late "$CART" load "$T/st2" run 1
		ok "    progress between two states"      is "$n == 1 && $(grep -c '^load ok load_ms' "$T/out") == 1"
		# resumed, a save a moment after that, and then all of it is killed
		echo 1 >"$cd"
		host 60 "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" unload
		host 60 "$CART" load "$T/st" run 5 pad 16 run 1 pad 0 save "$T/st" run 3 pad 16 run 1 pad 0 sh 'kill -9 $CHILD'
		now=$(cat "$cd")
		host 60 "$CART" load "$T/st" run 1
		ok "    a save just after the state"      is "$(grep -c 'cartdata on the card is newer' "$T/err") == 1 && $(cat "$cd") == $now"
		host late "$CART" run 60 pad 16 run 1 pad 0 save "$T/st" run 1 unload
		host late "$CART" load "$T/st" run 1
		ok "    or quit a frame after it"         is "$(grep -c 'cartdata on the card is newer' "$T/err") == 1"
	fi
	rm -f "$cd" "$cd.kept"
	# the core gives up while PICO-8 is stopped, and PICO-8 must not load it later
	host 60 "$CART" run 60 save "$T/st" run 60 sh 'kill -STOP $CHILD' load "$T/st" sh 'kill -CONT $CHILD' run 60
	ok "  a request given up is not done later"   is "$(grep -c 'is busy' "$T/err") == 1 && $(num 3 15) >= $(num 2 15) + 58"
	host bye "$CART" run 120
	ok "PICO-8 ends by itself"                    is "$(grep -c 'PICO-8 has ended' "$T/err") == 1 && $(cat "$HOME8/left") > 1" && ok "  nor what it had started"              gone "$(cat "$HOME8/left")"
	# no memory for what the state has more
	host 60 "$CART" run 60 save "$T/st" pad 32 run 1 pad 0 run 1 save "$T/big" load "$T/st" run 1 \
		sh 'prlimit --pid $CHILD --as=$(($(awk "/VmSize/ { print \$2 }" /proc/$CHILD/status) * 1024 + 1000000))' load "$T/big" run 60
	ok "  no memory for it: refused"              is "$(grep -c 'does not fit' "$T/err") == 1 && $(num 5 15) == $(num 4 15) + 60 && $(num 5 22) == 0"
	if [ $fixed = 1 ]; then   # as after an app update
		host 60 "$CART" run 60 save "$T/st" run 1
		mkdir "$T/moved"; mv "$SYSTEM_DIR/"* "$T/moved/"
		SYSTEM_DIR="$T/moved" host 60 "$CART" run 7 load "$T/st" run 1 load "$T/st" run 1 save "$T/st2" run 1
		mv "$T/moved/"* "$SYSTEM_DIR/"; rmdir "$T/moved"
		ok "  pico8.dat moved, two loads"     is "$(grep -c '^load ok load_ms' "$T/out") == 2 && $(gzip -c "$T/st2" | wc -c) < 1000000"
		# a frontend started another way has another LD_LIBRARY_PATH
		n=0
		P8N_LIBS="$T/lib" host 60 "$CART" run 60 save "$T/st" run 1
		for l in "$T/other" "$T/other:$T/a/third/one" "$T/other:$T/a/third/one:$T/and/one/more/that/is/rather/long:/usr/lib"; do
			P8N_LIBS="$T/lib" LD_LIBRARY_PATH="$l" host 60 "$CART" run 7 load "$T/st" run 1
			n=$((n + $(grep -c '^load ok load_ms' "$T/out")))
		done
		ok "  other libraries for the frontend"   is "$n == 3"
	fi
	CORE=pico8_native_libretro.so host hang "$CART" run 200 save "$T/none" run 1
	ok "  hung child: refused"                    is "$(grep -c '^save failed' "$T/out") == 1 && $(num 2 1 | grep -c runs) == 1"
	host 60 "" run 10 save "$T/none"
	ok "  none for Splore"                        is "$(grep -c 'states 0$' "$T/out") == 1 && $(grep -c '^save failed' "$T/out") == 1"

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
suite "64-bit PICO-8" fake64 "${CC:-cc}"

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
	suite "32-bit PICO-8" fake32 "${CC32:-cc -m32}"
else
	echo "32-bit PICO-8: SKIPPED, no 32-bit libc or SDL2 here (test/Dockerfile has them)"
fi
[ $bad = 0 ] && echo "all passed" || echo "FAILED"
exit $bad
