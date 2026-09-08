#!/bin/bash
set -e
for f in tests/integration/v0.8_*.py; do
    if [[ "$f" != *"lifecycle_test"* ]]; then
        echo "Running $f"
        python3 "$f"
    fi
done
