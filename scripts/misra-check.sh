#!/bin/bash
# MISRA C:2012 check (Mandatory + Required rules) with the cppcheck MISRA addon.
#
# usage: scripts/misra-check.sh [file.c ...]
#   Without arguments every production C file under qnx-target/ and host/ is checked
#   (tests/ and third_party/ are out of scope). Exits non-zero on any finding.
#
# Advisory rules are not enforced, and the project-wide deviations of docs/misra.md are
# suppressed here; local deviations are marked in the code with
# "cppcheck-suppress misra-c2012-X.Y ; Deviation Dn: ...". See docs/misra.md.
#
# The addon is run directly on cppcheck dump files: some cppcheck/Python combinations
# silently drop the output of "cppcheck --addon=misra".
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)

# Advisory rules of MISRA C:2012 (incl. amendments): outside the enforced scope.
ADVISORY="1.2,2.3,2.4,2.5,2.6,2.7,2.8,4.2,5.9,8.7,8.9,8.11,8.13,8.16,8.17,10.5,11.4,11.5,12.1,12.3,12.4,\
13.3,13.4,15.1,15.4,15.5,17.5,17.8,17.11,17.12,18.4,18.5,19.2,20.1,20.5,20.10,21.12"
# Project-wide deviations (docs/misra.md D1-D5), plus 17.3 which the addon cannot judge
# without the system headers and which the compiler enforces instead
# (-Werror=implicit-function-declaration in CMakeLists.txt).
DEVIATIONS="21.6,21.3,17.1,21.10,21.5,17.3"

if ! command -v cppcheck >/dev/null 2>&1; then
    echo "misra-check: cppcheck not found (e.g. apt install cppcheck)" >&2
    exit 2
fi
MISRA_PY=${MISRA_PY:-}
if [ -z "$MISRA_PY" ]; then
    for d in /usr/share/cppcheck/addons /usr/lib/*/cppcheck/addons /usr/lib/cppcheck/addons \
             /usr/local/share/cppcheck/addons "$(dirname "$(command -v cppcheck)")/../share/cppcheck/addons"; do
        if [ -f "$d/misra.py" ]; then
            MISRA_PY="$d/misra.py"
            break
        fi
    done
fi
if [ -z "$MISRA_PY" ] || [ ! -f "$MISRA_PY" ]; then
    echo "misra-check: misra.py addon not found, set MISRA_PY=/path/to/misra.py" >&2
    exit 2
fi

if [ $# -gt 0 ]; then
    FILES=("$@")
else
    mapfile -t FILES < <(cd "$ROOT" && find qnx-target host -name '*.c' | sort)
fi

INC=(-I"$ROOT/qnx-target/include" -I"$ROOT/qnx-target/common" -I"$ROOT/qnx-target/sovd-gateway"
     -I"$ROOT/qnx-target/ota-core" -I"$ROOT/host/sim" -I"$ROOT/third_party/monocypher")
OUT=$(mktemp)
DUMPS=()
cleanup() {
    rm -f "$OUT" "${DUMPS[@]}"
}
trap cleanup EXIT

for f in "${FILES[@]}"; do
    case "$f" in
        /*) src="$f" ;;
        *) src="$ROOT/$f" ;;
    esac
    DUMPS+=("$src.dump" "$src.ctu-info")
    # The dump is written next to the source file.
    cppcheck --dump --quiet --std=c11 --inline-suppr --library=posix --max-configs=32 -U__cplusplus \
        "${INC[@]}" "$src" >/dev/null 2>&1
    if [ ! -f "$src.dump" ]; then
        echo "misra-check: cppcheck failed on $f" >&2
        echo "$f:0: cppcheck-failed" >>"$OUT"
        continue
    fi
    python3 "$MISRA_PY" -q --no-summary --suppress-rules "$ADVISORY,$DEVIATIONS" "$src.dump" 2>&1 |
        sed -n 's|^\[\([^]:]*\):\([0-9]*\)\].*\[\(misra-c2012-[0-9.]*\)\]$|\1:\2: \3|p' |
        grep -v -e '/third_party/' -e '^/usr/' >>"$OUT"
    rm -f "$src.dump" "$src.ctu-info"
done

sort -u "$OUT" | sed "s|^$ROOT/||" | sort -t: -k1,1 -k2,2n
n=$(sort -u "$OUT" | wc -l)
if [ "$n" -ne 0 ]; then
    echo "misra-check: $n finding(s)" >&2
    exit 1
fi
echo "misra-check: ${#FILES[@]} file(s), no Mandatory/Required findings"
