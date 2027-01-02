#!/usr/bin/env bash
set -euo pipefail

SRC_DIR="${1:?Usage: zero_legacy_audit.sh <repo_root>}"
PATTERN='lite3cpp::|l3kvg::|L3KV|lib/lite3-cpp|MockL3KVGServer'

TARGETS=()
for rel in include src tests telos cmake CMakeLists.txt benchmarks/bench_morphekvg_micro.cpp; do
    if [ -e "${SRC_DIR}/${rel}" ]; then
        TARGETS+=("${SRC_DIR}/${rel}")
    fi
done

if [ "${#TARGETS[@]}" -eq 0 ]; then
    echo "ERROR: no audit targets found under ${SRC_DIR}" >&2
    exit 1
fi

set +e
MATCHES=$(grep -rnE --exclude-dir=.telos_ws "${PATTERN}" "${TARGETS[@]}")
RC=$?
set -e

if [ "${RC}" -eq 0 ]; then
    echo "FAIL: forbidden legacy identifiers found:" >&2
    echo "${MATCHES}" >&2
    exit 1
elif [ "${RC}" -eq 1 ]; then
    echo "PASS: zero legacy identifiers in include/, src/, tests/, telos/, cmake/, CMakeLists.txt, benchmarks/bench_morphekvg_micro.cpp"
    exit 0
else
    echo "ERROR: grep failed with rc=${RC}" >&2
    exit "${RC}"
fi
