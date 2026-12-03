"""Name the import stubs at the given addresses (EMAIN)."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\tools")
from nid_find import table  # noqa: E402  (builds NID -> name from known names)

funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
by = {f["start"]: f for f in funcs}
for a in sys.argv[1:]:
    f = by.get(int(a, 16))
    if f and "stub" in f:
        s = f["stub"]
        print(a, s["lib"], s["nid"], table.get(int(s["nid"], 16), "?"))
    else:
        print(a, "not a stub")
