BG3 Memory Fix v1.0.3 (00_BG3MemFix.dll) - Standalone (includes BG3 LoaderFix)
===============================================================================
GitHub: https://github.com/Alyciazsa/BG3-Memory-Fix
Loader: https://github.com/Alyciazsa/BG3-LoaderFix (bin\version.dll, MIT)
Nexus:  https://www.nexusmods.com/baldursgate3/mods/26927
License: MIT

What This Fixes
---------------
Baldur's Gate 3 has a hardcoded 5.375 GiB (5,504 MiB, 16 chunks max) ceiling
inside its engine allocator (`ls::GlobalAllocator`). Heavy modlists (300-600+
mods) or long sessions hit this wall during save loading (stuck/crashing around
75%-100%) or Act 3 / heavy combat - even when your PC still has plenty of free RAM.

`00_BG3MemFix.dll` applies two runtime allocator fixes (and nothing else):
  - Layer 1: Pre-initializes `ls::GlobalAllocator` chunk[0] with a 16 GiB virtual
             address reservation committed on demand in 4 MiB increments (zero
             extra physical RAM consumed until the game actually allocates it).
  - Layer 2: Adds a `Pool_Alloc` -> `Large_Alloc` spill safety net if all 16
             chunks ever approach exhaustion.

No other loader needed
----------------------
Layer 1 only works when the DLL loads while the game is still starting. This
package brings its own small loader, BG3 LoaderFix (`bin\version.dll`), which
loads everything in `bin\LoaderFix\` at process start. It does not replace any
game file and can stay installed next to Native Mod Loader, Script Extender and
YANML.

Files
-----
  bin\version.dll                    BG3 LoaderFix v1.0.0 (loads bin\LoaderFix\*.dll)
  bin\LoaderFix\00_BG3MemFix.dll     the memory fix
  bin\LoaderFix\BG3MemFix.ini        settings (log detail)
  SHA256.txt                         checksums of the three files above

Installation
------------
  1. Close Baldur's Gate 3 completely.
  2. If you used an older version: delete `00_BG3MemFix.dll` from
     `bin\NativeMods\` and from YANML's `Plugins` folder (keep only one copy).
  3. Extract this zip into `<BG3 Install Folder>` (the folder that contains `bin`).
  4. Launch Baldur's Gate 3 normally (Vulkan or DX11).

Keep Windows "Automatically manage paging file size for all drives" (System
Managed on SSD). Do NOT disable the pagefile; no manual 30+ GB pagefile needed.

Verify It Is Working
--------------------
Open `<BG3 Install Folder>\bin\LoaderFix\Logs\BG3MemFix.log` after launching:
  Attach type: EARLY (game allocator not built yet ...) PreAttachGA=0x0
  Layer1=ACTIVE ... ReservedMiB=16384 ...
  Layer2=ACTIVE
The loader's own log is `bin\LoaderFix\Logs\LoaderFix.log` ("Done: N of N loaded.").

Settings (bin\LoaderFix\BG3MemFix.ini)
--------------------------------------
  LogVerbose = 0   normal log (default): attach result, Layer status, warnings,
                   errors and crash records
  LogVerbose = 1   verbose log for debugging: also module list, allocator dumps
                   and a 30 s heartbeat

Bug reports: please upload the whole `BG3MemFix.log` (Nexus Bugs tab).

Note: If BG3 updates in the future and breaks a signature, the DLL refuses to
patch anything, logs the exact reason to `BG3MemFix.log`, and exits cleanly.

Uninstall
---------
Delete `bin\LoaderFix\00_BG3MemFix.dll` and `bin\LoaderFix\BG3MemFix.ini`.
If nothing else is in `bin\LoaderFix\`, also delete `bin\version.dll` and the
`bin\LoaderFix\` folder.
