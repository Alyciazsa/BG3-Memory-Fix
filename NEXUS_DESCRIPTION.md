[size=5][b]BG3 Memory Fix — Universal `ls::GlobalAllocator` Patch (`00_BG3MemFix.dll`)[/b][/size]

[b]Fixes Baldur's Gate 3 crashing at 75%–100% save load or in Act 3 / heavy combat on large modlists (300–700+ mods) — even when your PC still has plenty of free RAM.[/b]

[list]
[*][b]v1.0.3 = Standalone, no other loader needed:[/b] ships with its own tiny early loader, [url=https://github.com/Alyciazsa/BG3-LoaderFix]BG3 LoaderFix[/url] (`bin\version.dll`). Full fix out of the box, and it works next to Native Mod Loader, Script Extender and YANML.
[*][b]Universal Support:[/b] Works on [b]Steam & GOG[/b], both [b]Vulkan (`bg3.exe`)[/b] and [b]DirectX 11 (`bg3_dx11.exe`)[/b], via executable-section AOB pattern scanning + structural cross-checks.
[*][b]All Game Modes:[/b] Explorer, Balanced, Tactician, [b]Honour Mode[/b], Custom, Single-player, and [b]Multiplayer[/b] (does not modify saves or `.pak` checksums).
[*][b]Zero Extra Physical RAM Wasted:[/b] Reserves a `16 GiB` virtual arena lazily committed on demand in `4 MiB` increments. Uses the [b]default Windows System Managed pagefile on an SSD[/b] (no 30 GB manual pagefile needed!).
[*][b]100% Open Source (MIT) & Verifiable:[/b] Full C++20 source code, automated tests, and pre-built releases on [url=https://github.com/Alyciazsa/BG3-Memory-Fix]GitHub (`Alyciazsa/BG3-Memory-Fix`)[/url] and [url=https://github.com/Alyciazsa/BG3-LoaderFix]GitHub (`Alyciazsa/BG3-LoaderFix`)[/url]. Both DLLs depend strictly on Windows `KERNEL32.DLL` — zero network calls, zero telemetry, no VC++ Redistributable needed.
[/list]

[line]

[size=4][b]Requirements (Prerequisites)[/b][/size]

[list=1]
[*][b]Nothing else to install.[/b] The v1.0.3 zip contains the loader ([url=https://github.com/Alyciazsa/BG3-LoaderFix]BG3 LoaderFix[/url]). [url=https://www.nexusmods.com/baldursgate3/mods/944]Native Mod Loader (Nexus #944)[/url] is [b]optional[/b] now — keep it if your other native mods need it.
[*][b]Windows Pagefile Enabled (Default System Managed on SSD)[/b] — Do [b]not[/b] disable the Windows pagefile (`No paging file`). Leave Windows on [i]Automatically manage paging file size for all drives[/i].
[/list]

[line]

[size=4][b]Proof That This Crash Is Hardcoded Inside `bg3.exe`[/b][/size]

Community guides often blame 100% load crashes on corrupt saves or "too many mods", assuming PC BG3 has no allocator limit. In reality, Larian's `ls::GlobalAllocator` inside `bg3.exe` / `bg3_dx11.exe` (verified on Patch 8 `v4.76.31.656`) enforces a [b]hardcoded `5.375 GiB` (`5,504 MiB` / `16`-chunk) ceiling[/b]:

[code]
GA_Get (.rdata constant):       chunk[0]   = 0x0000000068000000 (1,664 MiB)
GA_AllocSuperpage (+0x5B):      83 BE C8 00 00 00 10   -> cmp dword ptr [rsi+0xC8], 16
                                0F 8D 8C 00 00 00      -> jge fatal_oom  (CRASH!)
GA_AllocSuperpage (+0x9C):      41 B8 00 00 00 10      -> chunk[1..15] = 256 MiB each

Maximum allocator capacity = 1,664 MiB + (15 * 256 MiB) = 5,504 MiB = 5.375 GiB
[/code]

Once a heavy modlist pushes `ls::GlobalAllocator` past `5.375 GiB`, `chunkCount` hits `16` and the engine aborts unconditionally—even on a 32 GB or 64 GB PC.
With `00_BG3MemFix.dll`, live `bg3.exe` cleanly commits past the `5,504 MiB` wall (verified crossing `5,976 MiB` / `5.84 GiB` with `0` commit failures on a 621-mod setup).

[line]

[size=4][b]How It Works[/b][/size]

[list]
[*][b]Layer 1 (`16 GiB` Virtual `chunk[0]` + Lazy `4 MiB` Commit):[/b] At attach time (`PreAttachGA=0x0`), reserves `16 GiB` of `128 KiB`-aligned virtual memory (`MEM_RESERVE`, zero physical RAM consumed until touched) and hooks `GA_AllocSuperpage` to commit `4 MiB` steps on demand.
[*][b]Layer 2 (`Pool_Alloc` Overflow Net):[/b] Hooks `Pool_Alloc` to safely spill small pool requests (`size <= 0x800`, `align <= 0x40`) to `Large_Alloc` if all 16 chunks ever near exhaustion.
[*][b]Fail-Closed Safety Guard:[/b] Scans executable PE sections dynamically for 6 unique signatures and verifies PE bounds, `+0xE8` `PoolManager` struct offset, `cmp [rsi+0xC8], 16`, and internal `E8` call edges. If a future breaking update doesn't match, it logs why in `BG3MemFix.log` and touches zero bytes.
[/list]

[line]

[size=4][b]Built-in Loader: BG3 LoaderFix (v1.0.3)[/b][/size]

Layer 1 only works when the DLL loads [b]while the game is still starting[/b], before the game builds its allocator. v1.0.3 brings its own loader for that:

[list]
[*]`bg3.exe` / `bg3_dx11.exe` load `VERSION.dll` at start-up, just like `bink2w64.dll` (Native Mod Loader) and `DWrite.dll` (Script Extender). Windows takes `bin\version.dll` from the game folder first.
[*]LoaderFix (`bin\version.dll`) loads everything in `bin\LoaderFix\` at that moment, then passes the normal Windows `version.dll` functions through. It is an [b]added[/b] file — no game file is replaced.
[*]No other BG3 loader uses this file name, so Native Mod Loader, Script Extender and YANML can all stay installed.
[/list]

[b]Tested (author's PC, Steam Patch 8, Vulkan, Native Mod Loader + Script Extender also installed):[/b] `Attach type: EARLY ... PreAttachGA=0x0`, `Layer1=ACTIVE` (16 GiB), `Layer2=ACTIVE`, 1,580 MiB committed at the main menu with zero commit failures. Not yet tested on GOG or with YANML installed at the same time — reports welcome.

[line]

[size=4][b]Loaders compared[/b][/size]

[code]
                      LoaderFix (v1.0.3 zip)    Native Mod Loader         YANML
DLL loads             while the game starts     while the game starts     after the game has started
Game allocator        not built yet (EARLY)     not built yet (EARLY)     already built (LATE)
Layer 1 (16 GiB)      ACTIVE                    ACTIVE                    usually SKIPPED(LateAttach)
Layer 2 (spill net)   ACTIVE                    ACTIVE                    ACTIVE
Allocator ceiling     lifted                    lifted                    stock 5,504 MiB when Layer 1 is skipped
[/code]

[b]Why YANML only gives a partial fix:[/b]
[list=1]
[*][b]The allocator already exists.[/b] YANML injects plugins after the game has started; the game has already built its allocator with the stock 1,664 MiB chunk 0 and is using it, so it can't be replaced.
[*][b]Extra chunks can't be bigger than 256 MiB.[/b] The game's "is this pool memory?" check hard-codes 256 MiB for chunks 1–15 and is copied into ~18,000 places in `bg3.exe`, so it can't be hooked. v1.0.1 put a 16 GiB arena into an extra chunk — that corrupted the heap (save loads died at ~83%). [b]Removed since v1.0.2.[/b]
[*][b]The only safe way is to grow chunk 0 in place[/b] into the free memory right after it. That memory was already in use in [b]all 11[/b] YANML test sessions. The DLL then leaves the game's allocator untouched (no corruption) and logs the reason.
[/list]

[b]YANML users:[/b] install the v1.0.3 zip (LoaderFix) and [b]remove[/b] `00_BG3MemFix.dll` from `%LOCALAPPDATA%\Larian Studios\Baldur's Gate 3\Plugins\`. LoaderFix loads the fix early no matter which loader you use for your other mods.

[b]Known YANML issue (not caused by this DLL):[/b] on the author's PC (Patch 8, Vulkan, Script Extender v33, large modlist) the game crashed at ~95% of the main-menu load under YANML (exit code `-36863`, in Larian's Khonsu script engine) — also with `00_BG3MemFix.dll` removed. The same setup reached the main menu under Native Mod Loader.

[line]

[size=4][b]Installation[/b][/size]

[list=1]
[*]Close Baldur's Gate 3 completely.
[*]If you used an older version: delete `00_BG3MemFix.dll` from `bin\NativeMods\` and from YANML's `Plugins` folder ([b]keep only one copy[/b]).
[*]Extract the zip into your [b]`<BG3 Install Folder>`[/b] (the folder that contains `bin`). You get:
[code]<BG3 Install Folder>\bin\version.dll                  (BG3 LoaderFix)
<BG3 Install Folder>\bin\LoaderFix\00_BG3MemFix.dll   (the memory fix)
<BG3 Install Folder>\bin\LoaderFix\BG3MemFix.ini      (settings)[/code]
[*]Launch Baldur's Gate 3 (Vulkan or DirectX 11).
[*]Check `bin\LoaderFix\Logs\BG3MemFix.log` — you should see `Attach type: EARLY ... PreAttachGA=0x0`, `Layer1=ACTIVE` and `Layer2=ACTIVE`.
[/list]

[b]Prefer Native Mod Loader?[/b] You can still put `00_BG3MemFix.dll` (and `BG3MemFix.ini`) into `bin\NativeMods\` instead — also a full fix. Keep the `00_` prefix and don't install it in both places.

[b]Uninstall:[/b] delete `bin\LoaderFix\00_BG3MemFix.dll` and `bin\LoaderFix\BG3MemFix.ini`. If nothing else is left in `bin\LoaderFix\`, also delete `bin\version.dll` and the `bin\LoaderFix\` folder.

[line]

[size=4][b]Settings: BG3MemFix.ini[/b][/size]

[code][BG3MemFix]
; 0 = normal (default): attach result, Layer status, warnings, errors, crash records
; 1 = verbose (debugging): also module list, allocator dumps, 30 s heartbeat
LogVerbose = 0[/code]

For a bug report: set `LogVerbose = 1`, reproduce the problem, then upload the whole `BG3MemFix.log` in the [b]Bugs[/b] tab.

[line]

[size=4][b]FAQ & Troubleshooting[/b][/size]

[b]Q: Do I still need Native Mod Loader?[/b]
A: No. v1.0.3 includes its own loader (LoaderFix). Native Mod Loader can stay installed for your other native mods; just keep `00_BG3MemFix.dll` in one place only.

[b]Q: Does this work in Honour Mode or Multiplayer?[/b]
A: Yes — [b]all game modes[/b] (Explorer, Balanced, Tactician, Honour Mode, Custom) and both Single-player and Multiplayer.

[b]Q: Do I need to set a huge 30+ GB manual Pagefile?[/b]
A: No. Keep Windows on default [b]System Managed Size[/b] on an SSD with normal free space (`15–30 GB+`). Just never set your pagefile to [i]No paging file[/i].

[b]Q: Will this help on 16 GB RAM PCs?[/b]
A: Yes. It does not consume 16 GB of physical RAM — memory commits in `4 MiB` chunks strictly as BG3 needs it, and Windows pages inactive background allocations to your SSD pagefile cleanly instead of crashing at `5.375 GiB`. Close heavy browser tabs/apps on 16 GB systems for smoothest performance.

[b]Q: My `BG3MemFix.log` says `Attach type: LATE` and `Layer1=SKIPPED(LateAttach)`![/b]
A: The DLL was loaded after the game had built its allocator — usually by YANML. Install the v1.0.3 zip (LoaderFix) and remove the copy from YANML's `Plugins` folder. With Native Mod Loader: keep the `00_` prefix and delete any older `00_BG3MemoryFix.dll`. (`Layer2` stays active as a fallback in all cases.)

[b]Q: The log says `Another BG3MemFix copy is already active in this process`.[/b]
A: The fix is installed twice (for example in `bin\LoaderFix\` and `bin\NativeMods\`). Only the first copy works; delete the other one.

[b]Q: Where is the log?[/b]
A: LoaderFix: `bin\LoaderFix\Logs\BG3MemFix.log`. Native Mod Loader: `bin\NativeMods\BG3MemFix.log`. YANML: `%LOCALAPPDATA%\Larian Studios\Baldur's Gate 3\Plugins\BG3MemFix.log`.

[b]Q: What does this NOT fix?[/b]
A: It only lifts BG3's `5.375 GiB` engine allocator limit. It cannot fix broken/outdated `.pak` mods, missing mod dependencies, or BG3's pre-main-menu `6x` recursive `using` stat override crash.

[line]

[b]Source Code & Checksums:[/b] [url=https://github.com/Alyciazsa/BG3-Memory-Fix]https://github.com/Alyciazsa/BG3-Memory-Fix[/url]
[b]Loader Source (BG3 LoaderFix):[/b] [url=https://github.com/Alyciazsa/BG3-LoaderFix]https://github.com/Alyciazsa/BG3-LoaderFix[/url]
[b]Related Tool (Modpack Sync for Co-op):[/b] [url=https://www.nexusmods.com/baldursgate3/mods/25251]BG3 Mod Sync Utility (#25251)[/url]
[b]AI Development Tool:[/b] Built with [url=https://claude.ai]Claude[/url] by Anthropic (AI-assisted; architecture, in-game testing and verification by the author). All code is open source on [url=https://github.com/Alyciazsa]GitHub[/url].
