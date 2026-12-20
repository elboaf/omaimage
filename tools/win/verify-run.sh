#!/usr/bin/env bash
export PATH="/c/Users/WDAGUtilityAccount/Desktop/ws/build/core:/ucrt64/bin:/usr/bin"
cd /c/Users/WDAGUtilityAccount/Desktop/ws/build/core
timeout 60 ./omaimage.exe ai verify bundled > /c/Users/WDAGUtilityAccount/Desktop/ws/build/win/verify.out 2>&1
echo "exit=$?"
grep -E 'stage|vr\]|Verified|verified|skipped' /c/Users/WDAGUtilityAccount/Desktop/ws/build/win/verify.out | head -14
echo "--- tail:"
tail -3 /c/Users/WDAGUtilityAccount/Desktop/ws/build/win/verify.out
