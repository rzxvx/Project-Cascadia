Kernelcache reverse-engineering helpers (A6X / iOS 8.4.1 12H321 kernelcache decompressed to kernel.bin).

- A kext inside the prelinked kernelcache starts at a Mach-O header (ce fa ed fe 0c 00 00 00). File offset F maps to
  vm 0x80465000 + (F - 0x41d000) for the PRELINK_TEXT part.
- annot2.py NAME VMBASE START END: capstone Thumb disassembly of NAME.bin with resync over data, and string
  annotations for "ldr rX,[pc,#n]; add rX,pc" literal loads. Run with `uv run --with capstone python annot2.py ...`.
- Extracted so far: perf (AppleS5L8950XIO + PerformanceController, header 0xd59000, vm 0x80da1000),
  dwi (AppleS5L8940XDWI, 0xebe000, vm 0x80f06000), arm (AppleARMPlatform incl. AppleARMPerformanceController,
  0x466000, vm 0x804ae000), temp (PMGR temp sensor, 0x770000, vm 0x807b8000).
