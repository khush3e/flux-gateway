#!/bin/bash
set -e

# Make sure we're in the right directory
cd "$(dirname "$0")/.."

CONCURRENCY=200
PORT=8080
TEST_FILE="tests/test_payload.bin"
OUT_DIR="tests/output"

echo "Generating 100KB random payload..."
dd if=/dev/urandom of=$TEST_FILE bs=1024 count=100 2>/dev/null

mkdir -p $OUT_DIR
rm -f $OUT_DIR/*

echo "Compiling client..."
gcc -O2 tests/stress_client.c -o tests/stress_client

echo "Spawning $CONCURRENCY concurrent connections to localhost:$PORT..."
pids=""

for i in $(seq 1 $CONCURRENCY); do
    (
        ./tests/stress_client $PORT $TEST_FILE $OUT_DIR/out_$i.bin
    ) &
    pids="$pids $!"
done

echo "Waiting for all connections to finish..."
wait $pids || true

echo "Verifying data integrity..."
ERRORS=0
for i in $(seq 1 $CONCURRENCY); do
    if ! cmp -s $TEST_FILE $OUT_DIR/out_$i.bin; then
        echo "ERROR: Data mismatch for connection $i"
        ERRORS=$((ERRORS + 1))
    fi
done

if [ $ERRORS -eq 0 ]; then
    echo "SUCCESS: All $CONCURRENCY connections verified successfully!"
    exit 0
else
    echo "FAILED: $ERRORS connections had data corruption or dropped."
    exit 1
fi
