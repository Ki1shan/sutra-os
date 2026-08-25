#!/usr/bin/env bash
# scripts/build.sh — thin wrapper so "build" is a documented single command.
set -euo pipefail
cd "$(dirname "$0")/.."
make iso
