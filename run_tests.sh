#!/usr/bin/env bash
set -euo pipefail

project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
mode=${1:---all}

if [[ $mode == --build-mutant && $# == 2 ]]; then
    kernel=$(realpath -- "$2")
    args=("KERNEL_DIR=$kernel")
    if [[ -n ${CC:-} ]]; then
        args+=("CC=$CC")
    fi
    make -C "$project/mutant" "${args[@]}"
    printf 'Mutant module: %s/mutant/sbpipe.ko\n' "$project"
    exit 0
fi

if (( $# > 1 )) || [[ $mode != --all && $mode != --negative ]]; then
    echo "Usage: $0 [--all | --negative | --build-mutant KERNEL_BUILD_DIR]" >&2
    exit 2
fi
if (( EUID != 0 )) || [[ ! -c /dev/sbpipe0 || ! -c /dev/sbpipe1 ]]; then
    echo 'Run as root in the test guest with sbpipe loaded and both nodes present.' >&2
    exit 2
fi

args=()
if [[ $mode == --negative ]]; then
    if [[ ! -r /sys/module/sbpipe/version ]] ||
        [[ $(< /sys/module/sbpipe/version) != ver1 ]]; then
        echo 'Load mutant/sbpipe.ko (version ver1) before running --negative.' >&2
        exit 2
    fi
    args=(T08)
elif (( $(getconf _NPROCESSORS_ONLN) < 2 )); then
    echo 'The full suite requires multiple online CPUs.' >&2
    exit 2
fi

logs=$(mktemp -d "${SBPIPE_LOG_ROOT:-$PWD}/sbpipe-results.XXXXXX")
build=$(mktemp -d "${TMPDIR:-/tmp}/sbpipe-run.XXXXXX")
trap 'rm -f -- "$build/sbpipe_test"; rmdir -- "$build"' EXIT
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    "$project/test_case.c" -o "$build/sbpipe_test"

token="sbpipe-suite-${logs##*/}-$$"
printf '<14>%s START\n' "$token" > /dev/kmsg
printf 'Kernel: %s | CPUs: %s | Mode: %s\n' "$(uname -r)" "$(getconf _NPROCESSORS_ONLN)" "$mode" |
    tee "$logs/tests.log"
status=0
timeout --kill-after=5s 360s "$build/sbpipe_test" "${args[@]}" |& tee -a "$logs/tests.log" || status=$?
printf '<14>%s END\n' "$token" > /dev/kmsg
dmesg --raw > "$logs/dmesg.raw.log"

log_ok=0
if awk -v token="$token" '
    index($0, token " START") { started = 1; next }
    started && index($0, token " END") { ended = 1; exit }
    started { print }
    END { if (!started || !ended) exit 1 }
' "$logs/dmesg.raw.log" > "$logs/dmesg.test-window.log"; then
    awk '
        /^<[0-9]+>/ {
            p = substr($0, 2, index($0, ">") - 2) + 0
            if (p < 5) { print; next }
        }
        {
            line = tolower($0)
            if (line ~ /(^|[^[:alnum:]_])(oops|warning|bug)([^[:alnum:]_]|$)|kernel panic|call trace:|kasan:|kcsan:|ubsan:|kfence:|possible circular locking|scheduling while atomic|soft lockup|hard lockup/)
                print
        }
    ' "$logs/dmesg.test-window.log" > "$logs/dmesg.diagnostics.log"
    if [[ ! -s $logs/dmesg.diagnostics.log ]]; then
        log_ok=1
    fi
fi

if (( log_ok )); then
    echo '[dmesg] PASS' | tee -a "$logs/tests.log"
else
    echo '[dmesg] FAIL (kernel diagnostics or incomplete log window)' | tee -a "$logs/tests.log"
fi
echo "Logs: $logs"

if [[ $mode == --negative ]]; then
    if (( status == 1 && log_ok )) && grep -q '^\[T08\] FAIL' "$logs/tests.log" &&
        grep -Eq '^  write\(1 byte\), full ring, O_NONBLOCK => EAGAIN [|] expected: -1 .* [|] actual: 11$' "$logs/tests.log"; then
        echo '[T17 mutant validation] PASS (T08 detected an invalid write return value)' | tee -a "$logs/tests.log"
        exit 0
    fi
    echo '[T17 mutant validation] FAIL (expected T08 to detect an invalid write return value)' | tee -a "$logs/tests.log"
    exit 1
fi
(( status == 0 && log_ok ))
