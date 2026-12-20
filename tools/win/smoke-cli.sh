#!/usr/bin/env bash
# Rebuild the app and smoke-test the CLI paths of the Windows build.
export PATH="/ucrt64/bin:/usr/bin"
cd /c/Users/WDAGUtilityAccount/Desktop/ws
make -C build/core -f Makefile.Release release/omaimage.exe > /tmp/make.log 2>&1
echo "rebuild rc=$?"
tail -4 /tmp/make.log
cp /c/Users/WDAGUtilityAccount/Desktop/ws/build/core/release/omaimage.exe /c/Users/WDAGUtilityAccount/Desktop/ws/build/core/omaimage.exe
export PATH="/c/Users/WDAGUtilityAccount/Desktop/ws/build/core:$PATH"
cd build/core
./omaimage.exe ai list --json > C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.json 2>C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.err
echo "list rc=$? size=$(stat -c%s C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.json 2>/dev/null)"
head -2 C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.err
python3 - <<'PY'
import json
try:
    d = json.load(open('C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.json'))
    for m in d['models']:
        print(m['id'], m['state'], m['source'])
    print('msg:', d.get('message','')[:200])
except Exception as e:
    print('parse fail:', e)
    print(open('C:/Users/WDAGUtilityAccount/Desktop/ws/build/win/list.json').read()[:400])
PY
./omaimage.exe ai verify bundled 2>&1 | tail -2
echo "verify rc=$?"
