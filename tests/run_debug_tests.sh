#!/usr/bin/env bash
# rpgc -g: breakpoints set on .rpgle lines are hit in the order the program
# runs them (issue #31). Before, the code the compiler adds around the RPG
# statements was credited to whatever RPG line preceded it: a breakpoint on
# the first statement or two stopped in main's set-up before anything ran,
# and an IF, DOU or DCL-PROC was credited to its END line.
#
# Uses lldb, or gdb where there is no lldb; skipped when there is neither.
set -u
cd "$(dirname "$0")/.."
RPGC="${RPGC:-$PWD/rpgc}"
SRC="$PWD/tests/debug/DBGORDER.rpgle"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Breakpoint lines, and the order they must be hit in: the loop body twice,
# the ELSE branch never. (The DCL-PROC line is left out: built by clang it
# stops there on entry, by GCC, which marks no end of prologue, on the
# procedure's first statement. Both are right.)
LINES="8 9 11 13 14 16 18 22 29 19"
EXPECT="8 9 11 11 13 14 29 18 22 19"

printf "%-45s " "debug: breakpoints hit in program order"
if ! "$RPGC" -g "$SRC" -o "$WORK/DBGORDER" >"$WORK/compile.log" 2>&1; then
    echo "FAIL (rpgc -g)"; sed 's/^/    /' "$WORK/compile.log"; exit 1
fi

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        # Not run on Windows yet: rpgc -g there sets up CodeLLDB (lldb), but
        # driving lldb on the Windows runners has not been tried (#31).
        echo "SKIP (Windows)"; exit 0 ;;
esac

run_with_timeout() { perl -e 'alarm(120); exec(@ARGV)' "$@"; }

if command -v lldb >/dev/null 2>&1; then
    {
        for l in $LINES; do echo "breakpoint set -f DBGORDER.rpgle -l $l"; done
        echo "run"
        for _ in $(seq 1 20); do echo "continue"; done
        echo "quit"
    } > "$WORK/cmds"
    run_with_timeout lldb -b -s "$WORK/cmds" "$WORK/DBGORDER" > "$WORK/out" 2>&1
    # "* thread #1, ... stop reason = breakpoint N.1" then "frame #0: ... at DBGORDER.rpgle:L:C"
    GOT=$(awk '/stop reason = breakpoint/ {want=1; next}
               want && /frame #0/ { if (match($0, /DBGORDER\.rpgle:[0-9]+/)) {
                   s = substr($0, RSTART, RLENGTH); sub(/.*:/, "", s); printf "%s ", s }
                   want=0 }' "$WORK/out")
elif command -v gdb >/dev/null 2>&1; then
    args=(-batch -nx)
    for l in $LINES; do args+=(-ex "break DBGORDER.rpgle:$l"); done
    args+=(-ex run)
    for _ in $(seq 1 20); do args+=(-ex continue); done
    run_with_timeout gdb "${args[@]}" "$WORK/DBGORDER" > "$WORK/out" 2>&1
    # "Breakpoint 3, main () at /path/DBGORDER.rpgle:11"
    GOT=$(grep -E '^Breakpoint [0-9]+, ' "$WORK/out" | sed -E 's/.*DBGORDER\.rpgle:([0-9]+).*/\1/' | tr '\n' ' ')
else
    echo "SKIP (no lldb or gdb)"
    exit 0
fi

GOT="${GOT% }"
STATUS=0
if [ "$GOT" = "$EXPECT" ]; then
    echo "PASS"
else
    echo "FAIL"
    echo "    expected: $EXPECT"
    echo "    got:      $GOT"
    sed 's/^/    | /' "$WORK/out" | tail -60
    STATUS=1
fi

# Variables by the names the RPG source gives them (issue #31, problem 2).
# The C++ names are uppercase (AMT), and the mainline's fields are file-scope
# C++ variables, so "print amt" found nothing and the mainline had no locals.
# rpgc -g adds a lowercase reference to each: at file scope, so any function
# can name a global; again in main() and the mainline's subroutines, so they
# list as locals there; and in a procedure, for its locals and parameters.
# Each expression is arithmetic on the variable so lldb and gdb print the
# same plain number for it.
VSRC="$PWD/tests/debug/DBGVARS.rpgle"
printf "%-45s " "debug: variables by their RPG names"
if ! "$RPGC" -g "$VSRC" -o "$WORK/DBGVARS" >"$WORK/compile.log" 2>&1; then
    echo "FAIL (rpgc -g)"; sed 's/^/    /' "$WORK/compile.log"; exit 1
fi
# Stops: the mainline (15), the procedure (29), the subroutine (20).
#   line 15: amt*2 = 2469, cust's first character ('A', 65), rec.QTY+1 = 78, inlr off
#   line 29: parameter x*3 = 168, local loc+1 = 4322, global amt*3 = 3703.5
#   line 20: amt*4 = 4938, result+1 = 169
EXPRS15="amt*2 cust[0]+0 rec.QTY+1 (int)inlr+7"
EXPRS29="x*3 loc+1 amt*3"
EXPRS20="amt*4 result+1"
WANT="2469 65 78 7 168 4322 3703.5 4938 169"
if command -v lldb >/dev/null 2>&1; then
    {
        for l in 15 29 20; do echo "breakpoint set -f DBGVARS.rpgle -l $l"; done
        echo "run"
        for e in $EXPRS15; do echo "expression -- $e"; done
        echo "frame variable"
        echo "continue"
        for e in $EXPRS29; do echo "expression -- $e"; done
        echo "continue"
        for e in $EXPRS20; do echo "expression -- $e"; done
        echo "continue"
        echo "quit"
    } > "$WORK/vcmds"
    run_with_timeout lldb -b -s "$WORK/vcmds" "$WORK/DBGVARS" > "$WORK/vout" 2>&1
    # "(double) $0 = 2469"
    GOTV=$(sed -nE 's/^\([^)]*\) \$[0-9]+ = (.*)$/\1/p' "$WORK/vout" | tr '\n' ' ')
    # frame variable at line 15: the mainline's fields, as locals.
    grep -qE '^\([^)]*\) amt = ' "$WORK/vout" && LOCALS=ok || LOCALS=missing
else
    args=(-batch -nx)
    for l in 15 29 20; do args+=(-ex "break DBGVARS.rpgle:$l"); done
    args+=(-ex run)
    for e in $EXPRS15; do args+=(-ex "print $e"); done
    args+=(-ex "info locals" -ex continue)
    for e in $EXPRS29; do args+=(-ex "print $e"); done
    args+=(-ex continue)
    for e in $EXPRS20; do args+=(-ex "print $e"); done
    args+=(-ex continue)
    run_with_timeout gdb "${args[@]}" "$WORK/DBGVARS" > "$WORK/vout" 2>&1
    # "$1 = 2469", "$2 = 65 'A'"
    GOTV=$(sed -nE 's/^\$[0-9]+ = (.*)$/\1/p' "$WORK/vout" | tr '\n' ' ')
    grep -qE '^amt = ' "$WORK/vout" && LOCALS=ok || LOCALS=missing
fi
GOTV="${GOTV% }"
if [ "$GOTV" = "$WANT" ] && [ "$LOCALS" = ok ]; then
    echo "PASS"
else
    echo "FAIL"
    echo "    expected: $WANT (and amt among the mainline's locals)"
    echo "    got:      $GOTV (locals: $LOCALS)"
    sed 's/^/    | /' "$WORK/vout" | tail -60
    STATUS=1
fi
exit $STATUS
