# Changelog

All notable changes to **BG3 Memory Fix (`00_BG3MemFix.dll`)** are documented in this file.

## [1.0.2] - 2026-12-05

### Fixed
- **Late attach (YAML loader / delayed injectors) corrupted the heap and crashed save loads (~83%).** v1.0.1 put its 16 GiB arena into `chunks[1..15]`, but the game hard-codes 256 MiB for those slots in its pointer-range check (`GA_IsPoolPointer`, also inlined ~18,000 times), so pool blocks above the first 256 MiB were freed through dlmalloc. Late attach now **grows chunk 0 in place** (the only chunk whose size, `GA+0xD0`, the game reads at run time) into the free address range directly after it, and only switches the bump cursor there when the current stock chunk runs out. If that range is not free, Layer 1 is skipped (stock behaviour, no corruption) and the log says so.
- Hook installation publishes the 5-byte jump atomically (threads are already running on late attach).

### Changed
- **One log file.** `BG3MemFix.log` is appended per session (no more `BG3MemFix-prev.log`; the old file is deleted) and is reset only when it exceeds 4 MiB at startup, so the session that crashed is still there after the next launch.
- **Verbose diagnostics:** session header (version/build, PID, exe/DLL paths, command line, OS build, CPUs, physical/commit memory), every module loaded before us and every module loaded later (`MODULE+`), full GlobalAllocator dump (chunk table + raw header) at attach/detach, late-attach decision details, events for new stock chunks, every 512 MiB of arena commit, Layer 2 latch, commit failures (with GetLastError), a 30 s heartbeat (allocator + system/process memory), and a **first-chance crash record** (code, module+offset, AV target, registers, allocator state, memory, unwound stack) for up to 8 fatal-class exceptions per session. The crash logger never handles exceptions, so the game's own crash handling is unchanged.
- DLL is pinned once hooks/crash logger are installed.

### Loader compatibility (measured with this build)
- **Native Mod Loader:** early attach, `Layer1=ACTIVE` (16 GiB `chunk[0]`) + `Layer2=ACTIVE` — full fix. Tested to the main menu with 2,612 MiB committed in `chunk[0]`, zero commit failures.
- **YANML:** late attach. Layer 1 was skipped in all 11 test sessions (10× range after `chunk[0]` in use, 1× only 266 MiB free), so only Layer 2 and diagnostics were active and the stock 5,504 MiB ceiling stayed. See README "Loader Compatibility".
- Docs: README FAQ no longer claims YANML gets `Layer1=ACTIVE(LateAttach)` via an extra chunk (that was the `v1.0.1` method that corrupted the heap).

## [1.0.0] - 2026-11-24

### Added
- **Universal PE Executable-Section AOB Scanner (`FindExecutableSections`, `ResolveMemTargets`):**
  - Replaced hardcoded RVA tables and strict `TimeDateStamp` / `SizeOfImage` gates with 6 unique AOB signatures supporting both **Vulkan (`bg3.exe`)** and **DirectX 11 (`bg3_dx11.exe`)** across **Steam and GOG** installations and surviving minor game updates.
  - Enforces uniqueness (`ScanStatus::Found` with ambiguity rejection), PE image bounds checks, `+0xE8` `PoolManager` struct offset validation, `cmp dword ptr [rsi+0xC8], 16` check, and internal call-graph edge verification (`GA_Get -> PoolManager_Ctor`, `GA_Get -> Pool_BindBackend`, `Pool_BindBackend -> GA_AllocSuperpage`) before applying any patch.
- **Layer 1 (`16 GiB` Lazy Virtual `chunk[0]` + On-Demand Commit):**
  - Reserves a `16 GiB` `MEM_RESERVE` virtual arena aligned to `128 KiB` superpages and commits pages on-demand in `4 MiB` increments (`SRWLOCK` + acquire/release high-water mark), lifting the stock engine `5.375 GiB` (`5,504 MiB`) allocator ceiling without consuming physical RAM ahead of use.
- **Layer 2 (`Pool_Alloc` Overflow Net):**
  - Latches small pool allocations (`size <= 0x800`, `align <= 0x40`) to `Large_Alloc` if all 16 chunks ever near exhaustion (`remSuperpages < 256` and `altRemSuperpages == 0`).
- **Diagnostic Telemetry (`BG3MemFix.log` / `BG3MemFix-prev.log`):**
  - Logs executable name, `ScanMs`, resolved RVAs, `Layer1`/`Layer2` status, initial committed MiB, and clean unload metrics with automatic log rotation.
- **Standalone Offline Test Suite (`tests/test_memfix.cpp`):**
  - Multi-threaded 16-thread superpage commit race, boundary tail-clamping, `VirtualAlloc2` + fallback arena allocation, Layer 2 latch state machine, near-relay patching, synthetic PE AOB positive + 4 negative mutation guards, live `LoadLibraryW` safe rejection, and read-only real BG3 PE section verification.
