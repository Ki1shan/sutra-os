#!/usr/bin/env bash
# scripts/clean.sh
set -euo pipefail
cd "$(dirname "$0")/.."
make clean
