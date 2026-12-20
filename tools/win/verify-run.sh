#!/usr/bin/env bash
# Timed CLI verification with full output capture.
export PATH="/c/Users/WDAGUtilityAccount/Desktop/ws/build/core:/ucrt64/bin:/usr/bin"
cd /c/Users/WDAGUtilityAccount/Desktop/ws/build/core
timeout 45 ./omaimage.exe ai verify bundled > /c/Users/WDAGUtilityAccount/Desktop/ws/build/win/verify.out 2>&1
echo "rc=$?"
tail -12 /c/Users/WDAGUtilityAccount/Desktop/ws/build/win/verify.out
