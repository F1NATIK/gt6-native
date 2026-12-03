"""Name cellFiber NIDs: EMAIN's imports and libfiber's exports (with addresses)."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\tools")
from nid import nid

NAMES = """
_cellFiberPpuInitialize _cellFiberPpuSchedulerAttributeInitialize cellFiberPpuInitializeScheduler
cellFiberPpuFinalizeScheduler cellFiberPpuRunFibers cellFiberPpuCheckFlags cellFiberPpuHasRunnableFiber
_cellFiberPpuAttributeInitialize cellFiberPpuCreateFiber cellFiberPpuExit cellFiberPpuYield cellFiberPpuJoinFiber
cellFiberPpuSelf cellFiberPpuSendSignal cellFiberPpuWaitSignal cellFiberPpuWaitFlag cellFiberPpuGetScheduler
cellFiberPpuSetPriority cellFiberPpuCheckStackLimit _cellFiberPpuContextAttributeInitialize
cellFiberPpuContextInitialize cellFiberPpuContextFinalize cellFiberPpuContextRun cellFiberPpuContextSwitch
cellFiberPpuContextSelf cellFiberPpuContextReturnToThread cellFiberPpuContextCheckStackLimit
cellFiberPpuContextRunScheduler cellFiberPpuContextEnterScheduler cellFiberPpuSchedulerTraceInitialize
cellFiberPpuSchedulerTraceFinalize cellFiberPpuSchedulerTraceStart cellFiberPpuSchedulerTraceStop
_cellFiberPpuUtilWorkerControlAttributeInitialize cellFiberPpuUtilWorkerControlRunFibers
cellFiberPpuUtilWorkerControlInitialize cellFiberPpuUtilWorkerControlSetPollingMode
cellFiberPpuUtilWorkerControlJoinFiber cellFiberPpuUtilWorkerControlDisconnectEventQueue
cellFiberPpuUtilWorkerControlSendSignal cellFiberPpuUtilWorkerControlConnectEventQueueToSpurs
cellFiberPpuUtilWorkerControlFinalize cellFiberPpuUtilWorkerControlWakeup cellFiberPpuUtilWorkerControlCreateFiber
cellFiberPpuUtilWorkerControlShutdown cellFiberPpuUtilWorkerControlCheckFlags
cellFiberPpuUtilWorkerControlInitializeWithAttribute
""".split()
table = {nid(n): n for n in NAMES}

imports = json.load(open(r"C:\GT6 RECOMP\analysis\phase1\imports.json"))
for lib in imports:
    if lib["name"] == "cellFiber":
        print("EMAIN imports:")
        for f in lib["funcs"]:
            print("  %s %s" % (f["stub"], table.get(int(f["nid"], 16), f["nid"])))

mod = json.load(open(r"C:\GT6 RECOMP\work\firmware\libfiber.json"))
print("libfiber exports:")
for e in mod["exports"]:
    if e.get("lib") != "cellFiber":
        continue
    n = e.get("nid")
    n = int(n, 16) if isinstance(n, str) else n
    a = e["addr"]
    a = int(a, 16) if isinstance(a, str) else a
    print("  opd %08x %s" % (a, table.get(n, hex(n))))
