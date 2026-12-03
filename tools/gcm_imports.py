"""Name the cellGcmSys functions EMAIN imports (matches NIDs against candidate names)."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\tools")
from nid import nid

NAMES = """
_cellGcmInitBody _cellGcmFunc1 _cellGcmFunc2 _cellGcmFunc3 _cellGcmFunc4 _cellGcmFunc13 _cellGcmFunc15 _cellGcmFunc38
_cellGcmSetFlipCommand _cellGcmSetFlipCommandWithWaitLabel cellGcmSetFlipCommand cellGcmSetFlipCommandWithWaitLabel
cellGcmSetPrepareFlip cellGcmSetFlip cellGcmSetWaitFlip cellGcmSetFlipImmediate cellGcmSetSecondVFrequency
cellGcmAddressToOffset cellGcmBindTile cellGcmBindZcull cellGcmCallback cellGcmDumpGraphicsError cellGcmFlush
cellGcmGetConfiguration cellGcmGetControlRegister cellGcmGetCurrentDisplayBufferId cellGcmGetCurrentField
cellGcmGetDefaultCommandWordSize cellGcmGetDefaultSegmentWordSize cellGcmGetDisplayBufferByFlipIndex
cellGcmGetDisplayInfo cellGcmGetFlipStatus cellGcmGetLabelAddress cellGcmGetLastFlipTime cellGcmGetLastSecondVTime
cellGcmGetMaxIoMapSize cellGcmGetNotifyDataAddress cellGcmGetOffsetTable cellGcmGetReport cellGcmGetReportDataAddress
cellGcmGetReportDataAddressLocation cellGcmGetReportDataLocation cellGcmGetTileInfo cellGcmGetTiledPitchSize
cellGcmGetTimeStamp cellGcmGetTimeStampLocation cellGcmGetVBlankCount cellGcmGetZcullInfo cellGcmInitCursor
cellGcmInitDefaultFifoMode cellGcmInitSystemMode cellGcmIoOffsetToAddress cellGcmMapEaIoAddress
cellGcmMapEaIoAddressWithFlags cellGcmMapLocalMemory cellGcmMapMainMemory cellGcmReserveIoMapSize
cellGcmResetFlipStatus cellGcmSetCursorDisable cellGcmSetCursorEnable cellGcmSetCursorImageOffset
cellGcmSetCursorPosition cellGcmSetDebugOutputLevel cellGcmSetDefaultCommandBuffer
cellGcmSetDefaultCommandBufferAndSegmentWordSize cellGcmSetDefaultFifoSize cellGcmSetDisplayBuffer
cellGcmSetFlipHandler cellGcmSetFlipMode cellGcmSetFlipStatus cellGcmSetGraphicsHandler cellGcmSetInvalidateTile
cellGcmSetQueueHandler cellGcmSetSecondVHandler cellGcmSetTile cellGcmSetTileInfo cellGcmSetUserHandler
cellGcmSetVBlankFrequency cellGcmSetVBlankHandler cellGcmSetZcull cellGcmSortRemapEaIoAddress cellGcmUnbindTile
cellGcmUnbindZcull cellGcmUnmapEaIoAddress cellGcmUnmapIoAddress cellGcmUpdateCursor cellGcmSetFlipHandler2
cellGcmSetVBlankHandler2 cellGcmSetFlipMode2 cellGcmGetFlipStatus2 cellGcmResetFlipStatus2 cellGcmSetGraphicsHandler
cellGcmGetLastFlipTime2 cellGcmGetVBlankCount2 cellGcmGetCurrentBuffer cellGcmSetPrepareFlipWithHead
cellGcmGetDisplayBufferByFlipIndex cellGcmSetUserCommand cellGcmQueueFlip cellGcmSetFlipWithWaitLabel
cellGcmTerminate cellGcmFreeTiledMemory cellGcmAllocTiledMemory cellGcmGetTileInfo
""".split()

table = {nid(n): n for n in NAMES}
imports = json.load(open(r"C:\GT6 RECOMP\analysis\phase1\imports.json"))
for lib in imports:
    if lib["name"] != "cellGcmSys":
        continue
    for f in lib["funcs"]:
        n = int(f["nid"], 16)
        print("%s %s %s" % (f["nid"], f["stub"], table.get(n, "?")))
