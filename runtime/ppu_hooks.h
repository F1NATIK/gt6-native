// Guest function addresses with an entry hook (included into k_ppu_hooks in ppu_rt.h; one per line).
// Handlers live in core/hooks.cpp. Changing this list recompiles all translated code.
0x00a216f4,  // Adhoc: raise script exception (class, file, line, message)
0x00a217ec,  // Adhoc: null object assertion (file, line, class)
0x00a2186c,  // Adhoc: assertion (file, line, ..., class)
0x00c45878,  // GCM work-queue wait (object, timeout): the GPU deadline
