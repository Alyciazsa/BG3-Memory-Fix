# Changelog

All notable changes to **BG3 Memory Fix (`00_BG3MemFix.dll`)** are documented in this file.

## [1.0.3] - 2026-12-05

### Added
- **Standalone package, no other loader needed.** The release zip now ships **[BG3 LoaderFix v1.0.0](https://github.com/Alyciazsa/BG3-LoaderFix)** (`bin\version.dll`), an early loader that loads `bin\LoaderFix\*.dll` at process start, plus `bin\LoaderFix\00_BG3MemFix.dll`. `bg3.exe` / `bg3_dx11.exe` import `VERSION.dll` at start-up and it is not a KnownDLL, so the DLL attaches **EARLY** (`Layer1=ACTIVE`) exactly like with Native Mod Loader, without replacing any game file. Works next to Native Mod Loader, Script Extender and YANML.
- **`BG3MemFix.ini`** next to the DLL: `LogVerbose = 0` (default, normal log) or `1` (verbose). The key is matched ignoring case/spaces (`Log verbose = 1` works); `1/true/yes/on` enable verbose.
- **One active copy per process:** if `00_BG3MemFix.dll` is installed in two places (e.g. `LoaderFix\` and `NativeMods\`), the second copy logs `Another BG3MemFix copy is already active in this process` and does nothing.

### Changed
- **Normal log by default.** Normal keeps the session header, attach result, `Attach type`, `Layer1`/`Layer2` status, late-attach reason, warnings/errors, rare allocator events (new stock chunk, commit failure, late switch, first Layer 2 spill), crash records and the detach summary. **Verbose** (`LogVerbose = 1`) adds the module list, `GA[...]` allocator dumps, 512 MiB commit milestones, Layer 2 spill counts and the 30 s heartbeat (`MODULE+` lines). The module table is still refreshed silently in normal mode so crash records keep module names.
- **Logs under LoaderFix go to `bin\LoaderFix\Logs\`.** Under Native Mod Loader / YANML the log stays next to the DLL.
- Late-attach hint now names LoaderFix or Native Mod Loader as the early loaders.

### Tested
- Steam Patch 8, Vulkan, with Native Mod Loader + Script Extender also installed (pre-release build without the `.ini` option): loaded from `bin\LoaderFix\` → `Attach type: EARLY ... PreAttachGA=0x0`, `Layer1=ACTIVE ReservedMiB=16384`, `Layer2=ACTIVE`; 1,580 MiB committed in `chunk[0]` at the main menu, `commitFail=0`.
- Release build (with `BG3MemFix.ini`, `LogVerbose = 0`), LoaderFix v1.0.0 + Native Mod Loader + Script Extender installed, 10 LoaderFix plugins loaded: 3 game sessions on Steam Patch 8, one on Vulkan (`bg3.exe`) and two on DX11 (`bg3_dx11.exe`), including loading a save, normal play and starting a new game. Every session logged `Log level: normal`, `Layer1=ACTIVE ReservedMiB=16384` and `Layer2=ACTIVE`, with no warnings, errors or crash records.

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
