"""List EMAIN imports of the given libraries, named from the runtime's known-name list.

usage: lib_imports.py <library> [...]
"""
import json
import re
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\tools")
from nid import nid

names = set()
for path in (r"C:\GT6 RECOMP\runtime\hle\known_names.cpp",):
    names.update(re.findall(r'"([A-Za-z_][A-Za-z0-9_]*)"', open(path).read()))
extra = """cellSaveDataAutoLoad cellSaveDataAutoLoad2 cellSaveDataAutoSave cellSaveDataAutoSave2 cellSaveDataListLoad2
cellSaveDataListSave2 cellSaveDataFixedLoad2 cellSaveDataFixedSave2 cellSaveDataDelete2 cellSaveDataListAutoLoad
cellSaveDataListAutoSave cellSaveDataUserAutoLoad cellSaveDataUserAutoSave cellSaveDataUserListLoad
cellSaveDataUserListSave cellSaveDataUserFixedLoad cellSaveDataUserFixedSave cellSaveDataGetListItem
cellSaveDataEnableOverlay cellSaveDataListDelete cellSaveDataListImport cellSaveDataListExport
cellSaveDataFixedImport cellSaveDataFixedExport cellSaveDataFixedDelete cellSaveDataUserListDelete
cellSaveDataUserFixedDelete cellSaveDataUserListImport cellSaveDataUserListExport cellSaveDataUserFixedImport
cellSaveDataUserFixedExport cellSaveDataUserGetListItem cellSaveDataListLoad3 cellSaveDataListSave3
cellSaveDataFixedLoad3 cellSaveDataFixedSave3 cellSaveDataAutoLoad3 cellSaveDataAutoSave3""".split()
names.update(extra)
table = {nid(n): n for n in names}

imports = json.load(open(r"C:\GT6 RECOMP\analysis\phase1\imports.json"))
for lib in imports:
    if lib["name"] in sys.argv[1:]:
        print("%s:" % lib["name"])
        for f in lib["funcs"]:
            print("  %s %s" % (f["stub"], table.get(int(f["nid"], 16), f["nid"])))
