#!/bin/bash
export PATH="/opt/cross/bin:$PATH"
echo "Making release..."
make clean
make release > release.log 2>&1
echo "Make release finished with exit code $?"
ls -la *.iso *.img
