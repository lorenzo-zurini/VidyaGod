#!/bin/bash
# Every coding DESCRIPTION in a library (inline in its nodes' CODED layers) and in any folders of description files
# still reads on the engine just built: run after any change to the description language (a new ISA, a new name).
#   tools/check_descriptions.sh BUILD_DIR LIBRARY [DESCRIPTION_FOLDER...]
set -euo pipefail
B=$1; L=$2; shift 2
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 -I - "$T" "$L" "$@" <<'PY'
import json, os, sys, hashlib
out, lib, extra = sys.argv[1], sys.argv[2], sys.argv[3:]
seen = 0
def put(d):
    global seen
    b = json.dumps(d, sort_keys=True).encode()
    open(os.path.join(out, hashlib.sha1(b).hexdigest()[:16] + ".json"), "wb").write(b); seen += 1
def walk(o):
    if isinstance(o, dict):
        if isinstance(o.get("DESCRIPTION"), dict): put(o["DESCRIPTION"])
        for v in o.values(): walk(v)
    elif isinstance(o, list):
        for v in o: walk(v)
for root, dirs, files in os.walk(lib):
    for f in files:
        if f.endswith(".json"):
            try: walk(json.load(open(os.path.join(root, f))))
            except Exception: pass
for d in extra:
    for root, dirs, files in os.walk(d):
        for f in files:
            if f.endswith(".json"):
                try: j = json.load(open(os.path.join(root, f)))
                except Exception: continue
                if isinstance(j, dict) and "CODE" in j: put(j)
print(seen, "descriptions found", file=sys.stderr)
PY
VGFS_DESC_DIR="$T" VGFS_TEST_FILTER=every_description_given_still_reads "$B/VidyaGodFS/vgfs_tests"
