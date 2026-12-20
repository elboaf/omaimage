#!/usr/bin/env bash
# Link the application through the Release makefile directly.
export PATH=/ucrt64/bin:/usr/bin
cd /c/Users/WDAGUtilityAccount/Desktop/ws/build/core
grep -E '^LFLAGS[[:space:]]*=' Makefile.Release | head -2
make -f Makefile.Release -j8 2>&1 | tail -30
echo "make-release rc=$?"
ls -la release/omaimage.exe 2>/dev/null
