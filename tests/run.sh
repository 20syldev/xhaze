#!/usr/bin/env bash
set -u
cd "$(dirname "$0")/.."

BIN=${XHAZE_TEST_BIN:-./xhaze-test}
PROBE=tests/probe
WORK=$(mktemp -d)
PASS=0
FAIL=0
XVFB=
LPID=

# A missing tool must stop the run: some checks would silently pass without it.
for tool in Xvfb xdotool xinput xwininfo setxkbmap xmodmap xrandr; do
    command -v "$tool" >/dev/null || { echo "missing tool: $tool"; exit 1; }
done

export ASAN_OPTIONS=detect_leaks=0:abort_on_error=1
export XHAZE_TEST_PAM_DIR=$WORK/pam

cleanup() {
    [ -n "$LPID" ] && kill -KILL "$LPID" 2>/dev/null
    if [ -n "$XVFB" ]; then
        kill "$XVFB" 2>/dev/null
        wait "$XVFB" 2>/dev/null
    fi
    pkill -f "$WORK/checkpw" 2>/dev/null
    rm -f "$WORK/pam/xhaze-test" "$WORK/checkpw" "$WORK/err" "$WORK/xvfb.log" "$WORK/display" \
        "$WORK/sleep" "$WORK/sleepstate" "$WORK/resize" "$WORK/resized"
    rmdir "$WORK/pam" "$WORK" 2>/dev/null
}
trap cleanup EXIT

# Test PAM service: "hunter2" passes, "hang" never answers, anything else fails after 1 s.
mkdir -p "$WORK/pam"
cat >"$WORK/checkpw" <<'EOF'
#!/bin/bash
IFS= read -r -d '' pw
case "$pw" in
    hunter2) exit 0 ;;
    hang) sleep 60 ;;
esac
sleep 1
exit 1
EOF
chmod 700 "$WORK/checkpw"
echo "auth required pam_exec.so expose_authtok quiet $WORK/checkpw" >"$WORK/pam/xhaze-test"

ok() { PASS=$((PASS + 1)); printf '  \033[32mok\033[0m   %s\n' "$1"; }
ko() { FAIL=$((FAIL + 1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; [ -s "$WORK/err" ] && sed 's/^/       | /' "$WORK/err"; }

locked() { "$PROBE" >/dev/null 2>&1; }
alive() { [ -n "$LPID" ] && kill -0 "$LPID" 2>/dev/null; }

# wait_for CMD...: retry for up to 5 s
wait_for() {
    for _ in $(seq 50); do "$@" && return 0; sleep 0.1; done
    return 1
}

start_lock() {
    : >"$WORK/err"
    "$BIN" "$@" 2>"$WORK/err" &
    LPID=$!
    wait_for locked
}

# Wait for xhaze to exit; sets RC to its exit status.
wait_exit() {
    if ! wait_for bash -c "! kill -0 $LPID 2>/dev/null"; then
        kill -KILL "$LPID" 2>/dev/null
    fi
    wait "$LPID"
    RC=$?
    LPID=
}

keys() { xdotool key --delay 20 "$@"; }

# A failed check takes 1 to 2 s and ignores keys: wait for its process, do not sleep.
checking() { pgrep -P "$LPID" >/dev/null; }
checked() { ! checking; }
# Sets CHILD in the same look that finds the checker.
find_checker() { CHILD=$(pgrep -P "$LPID" | head -1); [ -n "$CHILD" ]; }

# -displayfd picks a free display; -noreset avoids refusing a client during a server reset.
Xvfb -displayfd 3 -screen 0 1280x720x24 -nolisten tcp -noreset 3>"$WORK/display" >"$WORK/xvfb.log" 2>&1 &
XVFB=$!
if ! wait_for grep -q . "$WORK/display"; then
    echo "Xvfb did not start"
    exit 1
fi
export DISPLAY=":$(head -1 "$WORK/display")"

echo "xhaze tests on $DISPLAY"

# 1. Locks, then a wrong password keeps it locked.
if start_lock; then ok "locks on start"; else ko "locks on start"; fi
keys w r o n g Return
wait_for checking
wait_for checked
if alive && locked; then ok "wrong password keeps the lock"; else ko "wrong password keeps the lock"; fi

# 2. Crash the PAM checker in the middle of a check.
keys x y z Return
if wait_for find_checker; then
    kill -SEGV "$CHILD"
    # The sanitizer takes a while to write its report before the child dies.
    wait_for checked
    if alive && locked; then ok "crashed PAM checker keeps the lock"; else ko "crashed PAM checker keeps the lock"; fi
else
    ko "crashed PAM checker keeps the lock (no checker process found)"
fi

# 3. Signals from a closing terminal are ignored.
kill -HUP "$LPID"
kill -INT "$LPID"
sleep 0.3
if alive && locked; then ok "SIGHUP and SIGINT keep the lock"; else ko "SIGHUP and SIGINT keep the lock"; fi

# 4. A new master device appears while locked.
xinput create-master xhaze-test-dev
sleep 0.5
if alive && locked && ! grep -q "could not be grabbed" "$WORK/err"; then
    ok "new input device is grabbed"
else
    ko "new input device is grabbed"
fi
MASTER=$(xinput list --id-only "xhaze-test-dev pointer" 2>/dev/null)
[ -n "$MASTER" ] && xinput remove-master "$MASTER"
sleep 0.3

# 5. BackSpace and Escape edit the buffer; the right password unlocks.
keys a b c Escape h u n t e r 2 2 BackSpace Return
wait_exit
if [ "$RC" -eq 0 ] && ! locked; then ok "editing keys, then the right password unlocks"; else ko "editing keys, then the right password unlocks (exit $RC)"; fi

# 6. Transparent mode locks input too.
if start_lock -t; then
    keys h u n t e r 2 Return
    wait_exit
    if [ "$RC" -eq 0 ]; then ok "transparent mode locks and unlocks"; else ko "transparent mode locks and unlocks (exit $RC)"; fi
else
    ko "transparent mode: did not lock"
fi

# 7. A forged resize must not shrink the cover, and a silent PAM module is killed (5 s here).
if start_lock; then
    "$PROBE" forge 10 10
    sleep 0.3
    if xwininfo -root -tree | grep '"xhaze"' | grep -qv "1280x720+0+0"; then
        ko "forged resize event does not shrink the cover"
    else
        ok "forged resize event does not shrink the cover"
    fi

    keys h a n g Return
    sleep 4
    if wait_for grep -q "timed out" "$WORK/err" && alive && locked; then
        ok "hanging PAM module is killed, the lock stays"
    else
        ko "hanging PAM module is killed, the lock stays"
    fi
    keys h u n t e r 2 Return
    wait_exit
    if [ "$RC" -eq 0 ]; then ok "unlocks after a PAM timeout"; else ko "unlocks after a PAM timeout (exit $RC)"; fi
else
    ko "forged resize and PAM timeout: did not lock"
fi

# 8. The xss-lock sleep fd is closed once locked, neither before nor only at exit.
mkfifo "$WORK/sleep"
(
    cat "$WORK/sleep" >/dev/null
    if "$PROBE" >/dev/null 2>&1; then echo locked; else echo free; fi
) >"$WORK/sleepstate" &
: >"$WORK/err"
(
    exec 5>"$WORK/sleep"
    XSS_SLEEP_LOCK_FD=5 exec "$BIN" 2>"$WORK/err"
) &
LPID=$!
if wait_for grep -q . "$WORK/sleepstate" && grep -q locked "$WORK/sleepstate" && alive; then
    ok "xss-lock sleep fd is released once locked"
else
    ko "xss-lock sleep fd is released once locked ($(cat "$WORK/sleepstate"))"
fi
wait_for locked
keys h u n t e r 2 Return
wait_exit

# 9. Refuses to lock when someone else holds the keyboard.
"$PROBE" hold 6 &
HOLDER=$!
sleep 0.3
: >"$WORK/err"
timeout 5 "$BIN" 2>"$WORK/err"
RC=$?
kill "$HOLDER" 2>/dev/null
wait "$HOLDER" 2>/dev/null
if [ "$RC" -eq 1 ] && grep -q "Not locking" "$WORK/err"; then
    ok "refuses to lock when input cannot be grabbed"
else
    ko "refuses to lock when input cannot be grabbed (exit $RC)"
fi

# 10. Refuses to start without its PAM service file.
: >"$WORK/err"
XHAZE_TEST_PAM_DIR=$WORK/nowhere "$BIN" 2>"$WORK/err"
RC=$?
if [ "$RC" -eq 1 ] && grep -q "PAM service" "$WORK/err"; then
    ok "refuses to start without a PAM service file"
else
    ko "refuses to start without a PAM service file (exit $RC)"
fi

# 11. Help and version answer without locking; the timeout turns a lock into a failure.
: >"$WORK/err"
HELP=$(timeout 5 "$BIN" --help 2>"$WORK/err")
RC=$?
VER=$(timeout 5 "$BIN" --version 2>>"$WORK/err")
RC=$((RC + $?))
if [ "$RC" -eq 0 ] && [[ $HELP == usage:* ]] && [[ $VER =~ ^xhaze\ [0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    ok "--help and --version answer without locking"
else
    ko "--help and --version answer without locking"
fi
: >"$WORK/err"
timeout 5 "$BIN" --nope 2>"$WORK/err"
RC=$?
if [ "$RC" -eq 2 ] && ! locked; then ok "unknown option is refused"; else ko "unknown option is refused (exit $RC)"; fi

# 12. Bash completion offers the options.
: >"$WORK/err"
REGISTERED=$(bash -c '. completions/xhaze; complete -p xhaze' 2>"$WORK/err")
complete_words() {
    bash -c '. completions/xhaze; COMP_WORDS=(xhaze "$1"); COMP_CWORD=1; _xhaze; echo "${COMPREPLY[*]}"' _ "$1"
}
if [ "$REGISTERED" = "complete -F _xhaze xhaze" ] && [ "$(complete_words '')" = "-b -t -h -v --help --version" ] && [ "$(complete_words --h)" = "--help" ]; then
    ok "bash completion offers the options"
else
    ko "bash completion offers the options"
fi

# 13. A layout change while locked is followed: in "fr" the digit 2 needs Shift.
if start_lock; then
    setxkbmap fr
    sleep 0.5
    keys h u n t e r 2 Return
    wait_exit
    if [ "$RC" -eq 0 ]; then ok "new layout is used while locked"; else ko "new layout is used while locked (exit $RC)"; fi
    setxkbmap us
else
    ko "new layout is used while locked: did not lock"
fi

# 14. Same for a single remapped key: h and j swap places.
if start_lock; then
    xmodmap -e "keycode 43 = j J" -e "keycode 44 = h H"
    sleep 0.5
    keys h u n t e r 2 Return
    wait_exit
    if [ "$RC" -eq 0 ]; then ok "remapped keys are used while locked"; else ko "remapped keys are used while locked (exit $RC)"; fi
    setxkbmap us
else
    ko "remapped keys are used while locked: did not lock"
fi

# 15. A restored keyboard types each key once (keycodes of "hunter2" and Return).
KBD=$(xinput list --id-only "Xvfb keyboard")
for how in floated disabled; do
    if ! start_lock; then
        ko "$how keyboard: did not lock"
        continue
    fi
    if [ "$how" = floated ]; then
        xinput float "$KBD"
        sleep 0.5
        xinput reattach "$KBD" "Virtual core keyboard"
    else
        xinput disable "$KBD"
        sleep 0.5
        xinput enable "$KBD"
    fi
    sleep 0.5
    "$PROBE" type "$KBD" 43 30 57 28 26 27 11 36
    wait_exit
    if [ "$RC" -eq 0 ]; then
        ok "$how then restored keyboard types each key once"
    else
        ko "$how then restored keyboard types each key once (exit $RC)"
    fi
done

# 16. Striped screen: blurred to grey by default, black with -b, left as it is with -t.
"$PROBE" paint
# shows LOW_MAX HIGH_MIN HIGH_MAX: darkest and lightest levels now on screen.
shows() {
    read -r low high < <("$PROBE" look) || return 1
    [ "$low" -le "$1" ] && [ "$high" -ge "$2" ] && [ "$high" -le "$3" ]
}
blurred() { read -r low high < <("$PROBE" look) && [ "$low" -ge 100 ] && [ "$high" -le 155 ]; }
black() { shows 0 0 0; }
untouched() { shows 0 255 255; }

for case in "blurred:" "black:-b" "untouched:-t"; do
    want=${case%:*}
    opt=${case#*:}
    if ! start_lock $opt; then
        ko "xhaze $opt: did not lock"
        continue
    fi
    if wait_for "$want" && sleep 0.3 && "$want" && ! grep -q "cannot blur" "$WORK/err"; then
        ok "xhaze ${opt:-without option} shows the screen $want"
    else
        ko "xhaze ${opt:-without option} shows the screen $want (levels $("$PROBE" look))"
    fi
    keys h u n t e r 2 Return
    wait_exit
done

# 17. A renderer that dies, hangs or fails leaves a black screen, and the lock works as usual.
for fault in crash hang fail; do
    export XHAZE_TEST_RENDER=$fault
    if start_lock; then
        if wait_for black && grep -q "cannot blur" "$WORK/err" && alive && locked && checked; then
            ok "renderer $fault: black screen, still locked"
        else
            ko "renderer $fault: black screen, still locked (levels $("$PROBE" look))"
        fi
        keys h u n t e r 2 Return
        wait_exit
        if [ "$RC" -eq 0 ]; then ok "renderer $fault: unlocks"; else ko "renderer $fault: unlocks (exit $RC)"; fi
    else
        ko "renderer $fault: did not lock"
    fi
    unset XHAZE_TEST_RENDER
done

# 18. Input is already held while the picture is being made: no waiting for the lock here.
export XHAZE_TEST_RENDER=hang
: >"$WORK/err"
"$BIN" 2>"$WORK/err" &
LPID=$!
if wait_for find_checker && locked; then
    ok "input is grabbed before the picture is taken"
else
    ko "input is grabbed before the picture is taken"
fi

# 19. A resize during the render is applied before the xss-lock sleep fd is released.
wait_for black
keys h u n t e r 2 Return
wait_exit
mkfifo "$WORK/resize"
(
    cat "$WORK/resize" >/dev/null
    xwininfo -root -tree | grep '"xhaze"'
) >"$WORK/resized" &
READER=$!
: >"$WORK/err"
(
    exec 5>"$WORK/resize"
    XSS_SLEEP_LOCK_FD=5 exec "$BIN" 2>"$WORK/err"
) &
LPID=$!
wait_for find_checker
# Xvfb cannot grow past its first size, so shrink; xrandr complains about the output but does it.
xrandr --fb 1024x600 >/dev/null 2>&1
wait "$READER"
if grep -q . "$WORK/resized" && ! grep -qv "1024x600+0+0" "$WORK/resized"; then
    ok "resize during the render is covered before suspend is allowed"
else
    ko "resize during the render is covered before suspend is allowed"
    cat "$WORK/resized"
fi
keys h u n t e r 2 Return
wait_exit
unset XHAZE_TEST_RENDER

echo "$PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
