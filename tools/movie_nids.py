"""Name the cellPamf / cellDmux / cellVdec / cellAdec imports of EMAIN."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\tools")
from nid import nid

NAMES = """
cellPamfGetHeaderSize cellPamfGetHeaderSize2 cellPamfGetStreamOffsetAndSize cellPamfVerify cellPamfReaderInitialize
cellPamfReaderGetPresentationStartTime cellPamfReaderGetPresentationEndTime cellPamfReaderGetMuxRateBound
cellPamfReaderGetNumberOfStreams cellPamfReaderGetNumberOfSpecificStreams cellPamfReaderSetStreamWithIndex
cellPamfReaderSetStreamWithTypeAndChannel cellPamfReaderSetStreamWithTypeAndIndex cellPamfStreamTypeToEsFilterId
cellPamfReaderGetStreamIndex cellPamfReaderGetStreamTypeAndChannel cellPamfReaderGetEsFilterId
cellPamfReaderGetStreamInfo cellPamfReaderGetNumberOfEp cellPamfReaderGetEpIteratorWithIndex
cellPamfReaderGetEpIteratorWithTimeStamp cellPamfEpIteratorGetEp cellPamfEpIteratorMove
cellDmuxQueryAttr cellDmuxQueryAttr2 cellDmuxOpen cellDmuxOpenEx cellDmuxOpenExt cellDmuxOpen2 cellDmuxClose
cellDmuxSetStream cellDmuxResetStream cellDmuxResetStreamAndWaitDone cellDmuxQueryEsAttr cellDmuxQueryEsAttr2
cellDmuxEnableEs cellDmuxDisableEs cellDmuxResetEs cellDmuxGetAu cellDmuxPeekAu cellDmuxGetAuEx cellDmuxPeekAuEx
cellDmuxReleaseAu cellDmuxFlushEs
cellVdecQueryAttr cellVdecQueryAttrEx cellVdecOpen cellVdecOpenEx cellVdecOpenExt cellVdecClose cellVdecStartSeq
cellVdecEndSeq cellVdecDecodeAu cellVdecDecodeAuExt cellVdecGetPicture cellVdecGetPictureExt cellVdecGetPicItem
cellVdecGetPicItemExt cellVdecSetFrameRate cellVdecSetFrameRateExt cellVdecSetPts
cellAdecQueryAttr cellAdecOpen cellAdecOpenEx cellAdecOpenExt cellAdecClose cellAdecStartSeq cellAdecEndSeq
cellAdecDecodeAu cellAdecGetPcm cellAdecGetPcmItem
cellVpostQueryAttr cellVpostOpen cellVpostOpenEx cellVpostClose cellVpostExec
""".split()
table = {nid(n): n for n in NAMES}
imports = json.load(open(r"C:\GT6 RECOMP\analysis\phase1\imports.json"))
for lib in imports:
    if lib["name"] in ("cellPamf", "cellDmux", "libvdec", "cellAdec", "cellVpost"):
        print(lib["name"])
        for f in lib["funcs"]:
            print("  %s %s %s" % (f["nid"], f["stub"], table.get(int(f["nid"], 16), "?")))

