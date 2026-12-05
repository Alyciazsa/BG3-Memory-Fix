#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "CommonHelpers.h"
#include "MemFixHelpers.h"
#include "DiagLog.h"

namespace {

constexpr char kVersion[] = "v1.0.3";
constexpr uint64_t kChunk0Size = 16ULL * 1024ULL * 1024ULL * 1024ULL; // 16 GiB virtual arena
constexpr size_t kRelaySize = 0x1000;                                 // 1 page: trampolines + detours (RX)
constexpr size_t kMaxExecSections = 16;
constexpr unsigned kCommitMilestoneShift = 29;                         // log every 512 MiB committed

using PfnGAAllocSuperpage = void*(__fastcall*)(void* ga);
using PfnPoolManagerCtor = void(__fastcall*)(void* poolMgr);
using PfnPoolBindBackend = void(__fastcall*)(void* poolMgr, void* ga);
using PfnPoolAlloc = void*(__fastcall*)(void* poolMgr, size_t size, size_t align, size_t* outWaste);
using PfnLargeAlloc = void*(__fastcall*)(size_t size, size_t align);

// Shared state touched inside allocator hooks (zero heap alloc).
bg3fix::CommitState gCommitState{};
uint8_t* gGA = nullptr;
uint8_t* gRelay = nullptr;
PfnGAAllocSuperpage gOrigGAAllocSuperpage = nullptr;
PfnPoolAlloc gOrigPoolAlloc = nullptr;
PfnLargeAlloc gLargeAlloc = nullptr;
std::atomic<bool> gSpillToLarge{false};
std::atomic<uint64_t> gSpillCount{0};
std::atomic<bool> gLateAttachPending{false};

bool gLayer1Active = false;
bool gLayer1LateAttach = false;
bool gLayer2Active = false;
wchar_t gLogPath[MAX_PATH]{};
bg3fix::Chunk0Extension gLateExt{};          // late attach: reserved range directly after chunk 0
const char* gLateSkipReason = nullptr;       // late attach: why Layer 1 was not enabled
std::atomic<bool> gLateSwitched{false};      // late attach: bump cursor moved into the extension
std::atomic<bool> gCommitFailureLogged{false};
std::atomic<int32_t> gLastChunkCount{-1};
std::atomic<uint64_t> gCommitMilestone{0};
std::atomic<uint64_t> gSuperpageCalls{0};
HANDLE gHeartbeatThread = nullptr;
HANDLE gInstanceMutex = nullptr;             // per-process "one active copy" claim

// ------------------------------------------------------------------------------------------------
// GlobalAllocator readers (used by attach/detach/heartbeat/crash lines)
// ------------------------------------------------------------------------------------------------
uint64_t GaU64(size_t off) noexcept {
    return gGA ? *reinterpret_cast<const volatile uint64_t*>(gGA + off) : 0ULL;
}
int32_t GaCount() noexcept {
    return gGA ? *reinterpret_cast<const volatile int32_t*>(gGA + bg3fix::kOffsetChunkCount) : 0;
}
uint64_t CommittedBytes() noexcept {
    const uint64_t b = gCommitState.base;
    const uint64_t h = gCommitState.hwm.load(std::memory_order_relaxed);
    return (b != 0 && h > b) ? (h - b) : 0ULL;
}

// Compact one-line allocator + layer state. Lock-free reads only (also used by the crash handler).
void AppendState(bg3fix::LogBuffer& b) noexcept {
    const int32_t count = GaCount();
    b.PutStr(" GA=");
    b.PutHex(reinterpret_cast<uint64_t>(gGA));
    b.PutStr(" chunks=");
    b.PutDec(count >= 0 ? static_cast<uint64_t>(count) : 0ULL);
    b.PutStr(" chunk0Size=");
    b.PutHex(GaU64(bg3fix::kOffsetChunk0Size));
    b.PutStr(" cur=");
    b.PutHex(GaU64(bg3fix::kOffsetCurSuperpage));
    b.PutStr(" rem=");
    b.PutDec(GaU64(bg3fix::kOffsetRemSuperpages));
    b.PutStr(" alt=");
    b.PutHex(GaU64(bg3fix::kOffsetAltSuperpage));
    b.PutStr(" altRem=");
    b.PutDec(GaU64(bg3fix::kOffsetAltRemSuperpages));
    b.PutStr(" | L1=");
    b.PutStr(gLayer1Active ? (gLayer1LateAttach ? "late" : "early") : "off");
    b.PutStr(" committed=");
    bg3diag::PutMiB(b, CommittedBytes());
    b.PutStr(" commitFail=");
    b.PutDec(gCommitState.failures.load(std::memory_order_relaxed));
    b.PutStr(" superpages=");
    b.PutDec(gSuperpageCalls.load(std::memory_order_relaxed));
    b.PutStr(" lateExtInUse=");
    b.PutDec(gLateSwitched.load(std::memory_order_relaxed) ? 1ULL : 0ULL);
    b.PutStr(" | L2=");
    b.PutStr(gLayer2Active ? (gSpillToLarge.load(std::memory_order_relaxed) ? "LATCHED" : "armed") : "off");
    b.PutStr(" spills=");
    b.PutDec(gSpillCount.load(std::memory_order_relaxed));
}

void LogGaDump(const char* tag) noexcept {
    if (!gGA || !bg3diag::gVerbose) {
        return;
    }
    bg3fix::LogBuffer b;
    bg3diag::Begin(b);
    b.PutStr("GA[");
    b.PutStr(tag);
    b.PutStr("]");
    AppendState(b);
    bg3diag::End(b);

    bg3diag::Begin(b);
    b.PutStr("GA[");
    b.PutStr(tag);
    b.PutStr("] chunk table:");
    const int32_t count = GaCount();
    for (int32_t i = 0; i < 16; ++i) {
        const uint64_t c = GaU64(bg3fix::kOffsetChunksArray + static_cast<size_t>(i) * 8ULL);
        if (c == 0 && i >= count) {
            continue;
        }
        b.PutStr(" [");
        b.PutDec(static_cast<uint64_t>(i));
        b.PutStr("]=");
        b.PutHex(c);
        b.PutChar('+');
        b.PutHex(i == 0 ? GaU64(bg3fix::kOffsetChunk0Size) : bg3fix::kStockChunkSize);
    }
    bg3diag::End(b);

    bg3diag::Begin(b);
    b.PutStr("GA[");
    b.PutStr(tag);
    b.PutStr("] raw:");
    for (size_t off = 0x28; off < 0x100; off += 8) {
        const uint64_t v = GaU64(off);
        if (v != 0) {
            b.PutStr(" +");
            b.PutHex(off);
            b.PutChar('=');
            b.PutHex(v);
        }
    }
    bg3diag::End(b);
}

// ------------------------------------------------------------------------------------------------
// Hook-side events (cold, noinline, stack-only)
// ------------------------------------------------------------------------------------------------
__declspec(noinline) void LogEvent(const char* what) noexcept {
    bg3fix::LogBuffer b;
    bg3diag::Begin(b);
    b.PutStr(what);
    AppendState(b);
    bg3diag::PutMemoryStatus(b);
    bg3diag::End(b);
}

__declspec(noinline) void LogChunkAdded(int32_t prevCount, int32_t newCount) noexcept {
    bg3fix::LogBuffer b;
    bg3diag::Begin(b);
    b.PutStr("CHUNK game added a stock 256 MiB chunk: count ");
    b.PutDec(prevCount >= 0 ? static_cast<uint64_t>(prevCount) : 0ULL);
    b.PutStr(" -> ");
    b.PutDec(newCount >= 0 ? static_cast<uint64_t>(newCount) : 0ULL);
    if (newCount >= 1 && newCount <= 16) {
        b.PutStr(" base=");
        b.PutHex(GaU64(bg3fix::kOffsetChunksArray + static_cast<size_t>(newCount - 1) * 8ULL));
    }
    if (newCount >= 16) {
        b.PutStr(" (LAST SLOT - stock pool ceiling reached after this one)");
    }
    bg3diag::End(b);
    LogEvent("CHUNK state:");
}

__declspec(noinline) void LogCommitFailure(uint64_t superpage, DWORD lastError) noexcept {
    bg3fix::LogBuffer b;
    bg3diag::Begin(b);
    b.PutStr("COMMIT FAILED for superpage ");
    b.PutHex(superpage);
    b.PutStr(" GetLastError=");
    b.PutDec(lastError);
    b.PutStr(" (1455 = paging file too small). Returning NULL to the game: expect an access violation"
             " near address 0 right after this line.");
    bg3diag::End(b);
    LogEvent("COMMIT FAILED state:");
}

// ------------------------------------------------------------------------------------------------
// Hooks
// ------------------------------------------------------------------------------------------------
void* __fastcall Hook_GA_AllocSuperpage(void* ga) {
    if (gLateAttachPending.load(std::memory_order_acquire) && ga == gGA) {
        if (bg3fix::TrySwitchToChunk0Extension(
                static_cast<uint8_t*>(ga), gLateExt.start, gLateExt.end, gLateAttachPending)) {
            gLateSwitched.store(true, std::memory_order_release);
            LogEvent("LATE stock chunk exhausted -> now serving superpages from the chunk-0 extension:");
        }
    }
    void* p = gOrigGAAllocSuperpage(ga);
    gSuperpageCalls.fetch_add(1ULL, std::memory_order_relaxed);
    if (p && !bg3fix::EnsureSuperpageCommitted(gCommitState, reinterpret_cast<uint64_t>(p))) {
        // Never hand the game a superpage whose backing pages are not committed: that turns an
        // out-of-memory condition into a random access violation somewhere else.
        const DWORD err = GetLastError();
        if (!gCommitFailureLogged.exchange(true, std::memory_order_relaxed)) {
            LogCommitFailure(reinterpret_cast<uint64_t>(p), err);
        }
        return nullptr;
    }

    if (ga == gGA) {
        const int32_t count = GaCount();
        if (count != gLastChunkCount.load(std::memory_order_relaxed)) {
            const int32_t prev = gLastChunkCount.exchange(count, std::memory_order_relaxed);
            if (prev != count && prev >= 0) {
                LogChunkAdded(prev, count);
            }
        }
    }
    const uint64_t milestone = CommittedBytes() >> kCommitMilestoneShift;
    uint64_t seen = gCommitMilestone.load(std::memory_order_relaxed);
    if (milestone > seen && gCommitMilestone.compare_exchange_strong(seen, milestone, std::memory_order_relaxed) &&
        bg3diag::gVerbose) {
        LogEvent("COMMIT milestone (every 512 MiB of Layer 1 arena):");
    }
    return p;
}

void* __fastcall Hook_Pool_Alloc(void* poolMgr, size_t size, size_t align, size_t* outWaste) {
    if (bg3fix::ShouldSpillPoolAlloc(size, align, gGA, gSpillToLarge)) {
        if (outWaste) {
            *outWaste = 0;
        }
        const uint64_t n = gSpillCount.fetch_add(1ULL, std::memory_order_relaxed);
        if (n == 0 || (bg3diag::gVerbose && ((n + 1ULL) & n) == 0)) { // first spill; verbose: also powers of two
            LogEvent(n == 0 ? "LAYER2 latched: all 16 chunks nearly full, small pool allocations now go to Large_Alloc:"
                            : "LAYER2 spill count reached a power of two:");
        }
        return gLargeAlloc(size, align);
    }

    return gOrigPoolAlloc(poolMgr, size, align, outWaste);
}

// ------------------------------------------------------------------------------------------------
// Heartbeat: allocator + memory state every 30 s, and any module loaded after us.
// ------------------------------------------------------------------------------------------------
DWORD WINAPI HeartbeatThread(LPVOID) {
    bool budgetNoticeWritten = false;
    for (;;) {
        Sleep(bg3diag::kHeartbeatMs);
        if (!bg3diag::gVerbose) {
            bg3diag::RefreshModuleTable(false, false); // normal log: keep crash symbolisation current, silently
            continue;
        }
        if (!bg3diag::PeriodicBudgetLeft()) {
            if (!budgetNoticeWritten) {
                bg3diag::Line("HEARTBEAT stopped: this session already wrote 16 MiB of log. Events and crashes are still logged.");
                budgetNoticeWritten = true;
            }
            bg3diag::RefreshModuleTable(false, false); // keep crash symbolisation current, silently
            continue;
        }
        LogEvent("HEARTBEAT");
        bg3diag::RefreshModuleTable(false, true);
    }
}

void ReleaseSingleInstance() noexcept;

void CloseLogAfterError() noexcept {
    ReleaseSingleInstance(); // only used on paths where nothing was patched
    if (bg3diag::gLog != INVALID_HANDLE_VALUE) {
        CloseHandle(bg3diag::gLog);
        bg3diag::gLog = INVALID_HANDLE_VALUE;
    }
}

// BG3MemFix.ini next to the DLL (an .ini is never redirected to LoaderFix\Logs).
struct IniResult {
    bool fileFound = false;
    bool keyFound = false;
    bool verbose = false;
};

IniResult ReadIni(HMODULE hModule) noexcept {
    IniResult r{};
    wchar_t iniPath[MAX_PATH]{};
    bg3fix::BuildLogPath(hModule, L"BG3MemFix.ini", iniPath);
    if (!iniPath[0]) {
        return r;
    }
    const HANDLE h = CreateFileW(iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return r;
    }
    r.fileFound = true;
    char text[4096];
    DWORD got = 0;
    if (!ReadFile(h, text, sizeof(text), &got, nullptr)) {
        got = 0;
    }
    CloseHandle(h);
    r.keyFound = bg3fix::ParseLogVerbose(text, got, r.verbose);
    return r;
}

// Per-process named mutex "Local\BG3MemFix.Active.<pid>". The handle is kept open for the life of the process.
bool AcquireSingleInstance() noexcept {
    wchar_t name[64] = L"Local\\BG3MemFix.Active.";
    size_t len = 0;
    while (name[len]) {
        ++len;
    }
    wchar_t digits[16]{};
    size_t nd = 0;
    for (DWORD pid = GetCurrentProcessId(); nd == 0 || pid != 0; pid /= 10) {
        digits[nd++] = static_cast<wchar_t>(L'0' + (pid % 10));
    }
    while (nd) {
        name[len++] = digits[--nd];
    }
    name[len] = L'\0';
    const HANDLE h = CreateMutexW(nullptr, FALSE, name);
    if (!h) {
        return true; // cannot tell; the signature scan still refuses to patch already-hooked code
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return false;
    }
    gInstanceMutex = h;
    return true;
}

// Give up the claim when this copy patched nothing (unsupported binary) or is unloaded with FreeLibrary.
void ReleaseSingleInstance() noexcept {
    if (gInstanceMutex) {
        CloseHandle(gInstanceMutex);
        gInstanceMutex = nullptr;
    }
}

void InstallOnAttach(HMODULE hModule) noexcept {
    bg3fix::BuildLogPath(hModule, L"BG3MemFix.log", gLogPath);
    uint64_t prevLogBytes = 0;
    bool logWasReset = false;
    bg3diag::gLog = bg3fix::OpenLogFile(gLogPath, true, bg3diag::kLogMaxBytesAtStart, &prevLogBytes, &logWasReset);
    const IniResult ini = ReadIni(hModule);
    bg3diag::gVerbose = ini.verbose;
    bg3diag::LogSessionHeader(kVersion, hModule, prevLogBytes, logWasReset);
    bg3diag::Line(!ini.fileFound ? "Log level: normal (BG3MemFix.ini not found next to the DLL; LogVerbose=0 is the default)."
                  : ini.verbose  ? "Log level: VERBOSE (BG3MemFix.ini LogVerbose=1): module list, allocator dumps, 30 s heartbeat."
                  : ini.keyFound ? "Log level: normal (BG3MemFix.ini LogVerbose=0). Set LogVerbose=1 for debug logs."
                                 : "Log level: normal (BG3MemFix.ini has no LogVerbose line; default 0).");

    // One active copy per process: the same fix can be installed for more than one loader (LoaderFix,
    // Native Mod Loader, YANML) from different paths. The first copy wins; later copies do nothing.
    if (!AcquireSingleInstance()) {
        bg3diag::Line("Another BG3MemFix copy is already active in this process (e.g. LoaderFix\\00_BG3MemFix.dll and"
                      " NativeMods\\00_BG3MemFix.dll both installed). This copy does nothing; remove one of them.");
        CloseLogAfterError();
        return;
    }

    const HMODULE hExe = GetModuleHandleW(nullptr);
    const uint64_t base = reinterpret_cast<uint64_t>(hExe);
    wchar_t exePathBuf[MAX_PATH]{};
    const wchar_t* exeName = bg3fix::GetModuleBaseName(hExe, exePathBuf);

    bg3fix::LogBuffer b;
    bg3fix::PeImageIdentity id{};
    if (!bg3fix::ReadPeImageIdentity(base, id)) {
        bg3diag::Begin(b);
        b.PutStr("ERROR: Unsupported BG3 binary (invalid PE header). Exe=");
        b.PutWideAsAscii(exeName);
        b.PutStr(" ImageBase=");
        b.PutHex(base);
        bg3diag::End(b);
        CloseLogAfterError();
        return;
    }

    bg3fix::PeSection execSecs[kMaxExecSections]{};
    const size_t secCount = bg3fix::FindExecutableSections(base, execSecs, kMaxExecSections);

    const ULONGLONG t0 = GetTickCount64();
    bg3fix::ResolvedMemTargets targets{};
    const char* failReason = nullptr;
    const bool resolved = bg3fix::ResolveMemTargets(base, id.sizeOfImage, execSecs, secCount, targets, failReason);
    const ULONGLONG scanMs = GetTickCount64() - t0;

    bg3diag::Begin(b);
    b.PutStr("Exe=");
    b.PutWideAsAscii(exeName);
    b.PutStr(" Base=");
    b.PutHex(base);
    b.PutStr(" TimeDateStamp=");
    b.PutHex(id.timeDateStamp, 8);
    b.PutStr(" SizeOfImage=");
    b.PutHex(id.sizeOfImage, 8);
    b.PutStr(" ExecSections=");
    b.PutDec(secCount);
    b.PutStr(" ScanMs=");
    b.PutDec(scanMs);
    bg3diag::End(b);

    if (!resolved) {
        bg3diag::Begin(b);
        b.PutStr("ERROR: Unsupported BG3 binary. Exe=");
        b.PutWideAsAscii(exeName);
        b.PutStr(" Reason=");
        b.PutStr(failReason ? failReason : "unknown");
        b.PutStr(". Nothing was patched; the game runs unmodified.");
        bg3diag::End(b);
        CloseLogAfterError();
        return;
    }

    bg3diag::Begin(b);
    b.PutStr("ResolvedRVAs GA_Get=");
    b.PutHex(targets.fnGAGet - base);
    b.PutStr(" Superpage=");
    b.PutHex(targets.fnGAAllocSuperpage - base);
    b.PutStr(" PoolCtor=");
    b.PutHex(targets.fnPoolManagerCtor - base);
    b.PutStr(" PoolBind=");
    b.PutHex(targets.fnPoolBindBackend - base);
    b.PutStr(" PoolAlloc=");
    b.PutHex(targets.fnPoolAlloc - base);
    b.PutStr(" LargeAlloc=");
    b.PutHex(targets.fnLargeAlloc - base);
    b.PutStr(" GlobalPtr=");
    b.PutHex(targets.addrGlobalAllocator - base);
    b.PutStr(" GlobalBuf=");
    b.PutHex(targets.addrGlobalAllocatorStorage - base);
    bg3diag::End(b);

    // From here on the game process is known; record crashes from now on.
    bg3diag::gAppendState = &AppendState;
    bg3diag::InstallCrashHandler();
    {
        // From now on game code / the exception dispatcher can call into this DLL: never unload it.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&InstallOnAttach), &pinned);
    }
    bg3diag::Line(bg3diag::gVehHandle ? "Crash logger installed (vectored, first-chance, never swallows exceptions)."
                                      : "WARNING: AddVectoredExceptionHandler failed; crashes will not be logged here.");

    const uint64_t fnSuperpage = targets.fnGAAllocSuperpage;
    const uint64_t fnPoolAlloc = targets.fnPoolAlloc;
    const uint64_t minHook = (fnSuperpage < fnPoolAlloc) ? fnSuperpage : fnPoolAlloc;
    const uint64_t maxHook = (fnSuperpage > fnPoolAlloc) ? fnSuperpage : fnPoolAlloc;

    gRelay = bg3fix::AllocateNearRelay(base, id.sizeOfImage, minHook, maxHook + 16ULL, kRelaySize);
    if (!gRelay) {
        bg3diag::Line("ERROR: Failed to allocate near relay within +-2 GiB. Nothing was patched.");
        return;
    }
    std::memset(gRelay, 0, kRelaySize);

    // Relay Page 0: trampolines and detours for GA_AllocSuperpage and Pool_Alloc.
    uint8_t* const trampSuperpage = gRelay + 0x000;
    uint8_t* const detourSuperpage = gRelay + 0x020;
    uint8_t* const trampPoolAlloc = gRelay + 0x040;
    uint8_t* const detourPoolAlloc = gRelay + 0x060;

    // Trampoline + detour for GA_AllocSuperpage (first 5 bytes: mov [rsp+10h], rbx).
    std::memcpy(trampSuperpage, reinterpret_cast<const void*>(fnSuperpage), 5);
    bg3fix::WriteAbsJump(trampSuperpage + 5, fnSuperpage + 5ULL);
    bg3fix::WriteAbsJump(detourSuperpage, reinterpret_cast<uint64_t>(&Hook_GA_AllocSuperpage));
    gOrigGAAllocSuperpage = reinterpret_cast<PfnGAAllocSuperpage>(trampSuperpage);

    // Trampoline + detour for Pool_Alloc (first 5 bytes: mov [rsp+8], rbx).
    std::memcpy(trampPoolAlloc, reinterpret_cast<const void*>(fnPoolAlloc), 5);
    bg3fix::WriteAbsJump(trampPoolAlloc + 5, fnPoolAlloc + 5ULL);
    bg3fix::WriteAbsJump(detourPoolAlloc, reinterpret_cast<uint64_t>(&Hook_Pool_Alloc));
    gOrigPoolAlloc = reinterpret_cast<PfnPoolAlloc>(trampPoolAlloc);
    gLargeAlloc = reinterpret_cast<PfnLargeAlloc>(targets.fnLargeAlloc);

    // Seal relay Page 0 as PAGE_EXECUTE_READ before patching target code.
    DWORD oldRelayProt = 0;
    if (!VirtualProtect(gRelay, kRelaySize, PAGE_EXECUTE_READ, &oldRelayProt)) {
        VirtualFree(gRelay, 0, MEM_RELEASE);
        gRelay = nullptr;
        bg3diag::Line("ERROR: Failed to protect relay page as PAGE_EXECUTE_READ. Nothing was patched.");
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), gRelay, kRelaySize);

    bg3diag::Begin(b);
    b.PutStr("Relay=");
    b.PutHex(reinterpret_cast<uint64_t>(gRelay));
    b.PutStr(" (trampolines + detours, RX)");
    bg3diag::End(b);

    auto* const globalAllocPtr = reinterpret_cast<PVOID volatile*>(targets.addrGlobalAllocator);
    const PVOID preAttachGA = *globalAllocPtr;
    gGA = preAttachGA
        ? static_cast<uint8_t*>(preAttachGA)
        : reinterpret_cast<uint8_t*>(targets.addrGlobalAllocatorStorage);

    bg3diag::Begin(b);
    b.PutStr("Attach type: ");
    b.PutStr(preAttachGA ? "LATE (game allocator already built - YAML loader / delayed injector)"
                         : "EARLY (game allocator not built yet - Native Mod Loader / proxy DLL)");
    b.PutStr(" PreAttachGA=");
    b.PutHex(reinterpret_cast<uint64_t>(preAttachGA));
    bg3diag::End(b);
    if (preAttachGA) {
        LogGaDump("before");
    }

    // Install Layer 1:
    // - Early attach (original NML): pre-initialize 16 GiB chunk[0] before GlobalAllocator exists.
    // - Late attach (YANML / delayed injectors): grow chunk 0 in place into the free address range right
    //   after it (see ReserveChunk0Extension). Never add chunks to slots 1..15: the game hard-codes
    //   256 MiB for those in ~18k inlined pointer-range checks.
    bool hookSuperpageInstalled = false;
    if (preAttachGA == nullptr) {
        bg3fix::ReservedArena arena = bg3fix::ReserveAlignedArena(kChunk0Size, bg3fix::kSuperpageSize);
        bg3diag::Begin(b);
        b.PutStr("EARLY reserve 16 GiB arena: raw=");
        b.PutHex(reinterpret_cast<uint64_t>(arena.rawBase));
        b.PutStr(" aligned=");
        b.PutHex(arena.alignedBase);
        b.PutStr(arena.rawBase == nullptr ? " FAILED" : " ok");
        bg3diag::End(b);
        if (arena.alignedBase != 0 && (arena.alignedBase & (bg3fix::kSuperpageSize - 1ULL)) == 0) {
            hookSuperpageInstalled =
                bg3fix::WriteNearJmpPatch(fnSuperpage, reinterpret_cast<uint64_t>(detourSuperpage), 5);
            if (hookSuperpageInstalled) {
                const uint64_t chunk0 = arena.alignedBase;
                gCommitState.base = chunk0;
                gCommitState.end = chunk0 + kChunk0Size;
                InitializeSRWLock(&gCommitState.lock);
                gCommitState.hwm.store(chunk0, std::memory_order_relaxed);
                gCommitState.failures.store(0, std::memory_order_relaxed);

                std::memset(gGA, 0, bg3fix::kGlobalAllocatorSize);
                InitializeCriticalSectionAndSpinCount(reinterpret_cast<CRITICAL_SECTION*>(gGA), 0xFA0);
                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetChunk0Size) = kChunk0Size;

                auto poolMgrCtor = reinterpret_cast<PfnPoolManagerCtor>(targets.fnPoolManagerCtor);
                auto poolBindBackend = reinterpret_cast<PfnPoolBindBackend>(targets.fnPoolBindBackend);
                poolMgrCtor(gGA + bg3fix::kOffsetPoolManager);

                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetCurSuperpage) = chunk0;
                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetAltSuperpage) = 0;
                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetRemSuperpages) = kChunk0Size >> 17;
                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetAltRemSuperpages) = 0;
                *reinterpret_cast<uint64_t*>(gGA + bg3fix::kOffsetChunksArray) = chunk0;
                *reinterpret_cast<int32_t*>(gGA + bg3fix::kOffsetChunkCount) = 1;

                poolBindBackend(gGA + bg3fix::kOffsetPoolManager, gGA);

                if (gCommitState.failures.load(std::memory_order_relaxed) == 0 &&
                    gCommitState.hwm.load(std::memory_order_relaxed) > chunk0) {
                    InterlockedExchangePointer(globalAllocPtr, gGA);
                    gLayer1Active = true;
                } else {
                    bg3diag::Line("EARLY: initial commit failed; restoring stock allocator path.");
                    gCommitState.base = 0;
                    gCommitState.end = 0;
                    gCommitState.hwm.store(0, std::memory_order_relaxed);
                    DeleteCriticalSection(reinterpret_cast<CRITICAL_SECTION*>(gGA));
                    std::memset(gGA, 0, bg3fix::kGlobalAllocatorSize);
                    bg3fix::ReleaseReservedArena(arena);
                }
            } else {
                bg3diag::Line("EARLY: GA_AllocSuperpage hook install failed.");
                bg3fix::ReleaseReservedArena(arena);
            }
        } else {
            bg3fix::ReleaseReservedArena(arena);
        }
    } else {
        gLayer1LateAttach = true;
        const int32_t curChunks = *reinterpret_cast<const volatile int32_t*>(gGA + bg3fix::kOffsetChunkCount);
        const uint64_t chunk0 = *reinterpret_cast<const volatile uint64_t*>(gGA + bg3fix::kOffsetChunksArray);
        const uint64_t chunk0Size = *reinterpret_cast<const volatile uint64_t*>(gGA + bg3fix::kOffsetChunk0Size);
        bool reserved = false;
        if (curChunks < 1 || curChunks > 16 || chunk0 == 0) {
            gLateSkipReason = "game allocator has no chunk 0";
        } else {
            reserved = bg3fix::ReserveChunk0Extension(chunk0, chunk0Size, kChunk0Size, gLateExt, gLateSkipReason);
        }

        bg3diag::Begin(b);
        b.PutStr("LATE chunk0=");
        b.PutHex(chunk0);
        b.PutStr(" size=");
        b.PutHex(chunk0Size);
        b.PutStr(" its allocation=");
        b.PutHex(gLateExt.allocBase);
        b.PutStr("..");
        b.PutHex(gLateExt.allocEnd);
        b.PutStr(" next region=");
        b.PutHex(gLateExt.nextBase);
        b.PutStr(" size=");
        bg3diag::PutMiB(b, gLateExt.nextSize);
        b.PutStr(gLateExt.nextState == MEM_FREE ? " FREE"
                 : (gLateExt.nextState == MEM_RESERVE ? " RESERVED(in use)"
                 : (gLateExt.nextState == MEM_COMMIT ? " COMMITTED(in use)" : " ?")));
        bg3diag::End(b);

        if (reserved) {
            gCommitState.base = reinterpret_cast<uint64_t>(gLateExt.reserveBase);
            gCommitState.end = gCommitState.base + gLateExt.reserveSize;
            InitializeSRWLock(&gCommitState.lock);
            gCommitState.hwm.store(gCommitState.base, std::memory_order_relaxed);
            gCommitState.failures.store(0, std::memory_order_relaxed);

            // Hook first: with gLateAttachPending == false it is a pure pass-through.
            hookSuperpageInstalled =
                bg3fix::WriteNearJmpPatch(fnSuperpage, reinterpret_cast<uint64_t>(detourSuperpage), 5);
            if (hookSuperpageInstalled) {
                // Publish under the allocator lock. Widening chunk 0's size first is safe: nothing in
                // [old chunk0 end, extension end) has been handed out to anyone yet.
                auto* const lock = reinterpret_cast<CRITICAL_SECTION*>(gGA);
                EnterCriticalSection(lock);
                *reinterpret_cast<volatile uint64_t*>(gGA + bg3fix::kOffsetChunk0Size) = gLateExt.newChunk0Size;
                gLateAttachPending.store(true, std::memory_order_release);
                LeaveCriticalSection(lock);
                gLayer1Active = true;
            } else {
                gCommitState.base = 0;
                gCommitState.end = 0;
                gCommitState.hwm.store(0, std::memory_order_relaxed);
                bg3fix::ReleaseChunk0Extension(gLateExt);
                gLateSkipReason = "GA_AllocSuperpage hook install failed";
            }
        }
    }

    // Install Layer 2 (Pool_Alloc overflow safety net).
    if (bg3fix::WriteNearJmpPatch(fnPoolAlloc, reinterpret_cast<uint64_t>(detourPoolAlloc), 5)) {
        gLayer2Active = true;
    }

    // If zero hooks were patched into target code, release the unused relay page.
    if (!hookSuperpageInstalled && !gLayer2Active) {
        VirtualFree(gRelay, 0, MEM_RELEASE);
        gRelay = nullptr;
    }

    const uint64_t reservedMiB = !gLayer1Active ? 0ULL
        : (gLayer1LateAttach ? (gLateExt.reserveSize / (1024ULL * 1024ULL)) : (kChunk0Size / (1024ULL * 1024ULL)));

    bg3diag::Begin(b);
    b.PutStr("Layer1=");
    b.PutStr(gLayer1Active ? (gLayer1LateAttach ? "ACTIVE(LateAttach:GrowChunk0)" : "ACTIVE")
                           : (gLayer1LateAttach ? "SKIPPED(LateAttach)" : "SKIPPED"));
    b.PutStr(" PostAttachGA=");
    b.PutHex(reinterpret_cast<uint64_t>(*globalAllocPtr));
    b.PutStr(" ArenaBase=");
    b.PutHex(gCommitState.base);
    b.PutStr(" ReservedMiB=");
    b.PutDec(reservedMiB);
    b.PutStr(" InitCommittedMiB=");
    b.PutDec(CommittedBytes() / (1024ULL * 1024ULL));
    bg3diag::End(b);

    if (gLayer1LateAttach) {
        bg3diag::Begin(b);
        if (gLayer1Active) {
            b.PutStr("LATE chunk0Size ");
            b.PutHex(gLateExt.oldChunk0Size);
            b.PutStr(" -> ");
            b.PutHex(gLateExt.newChunk0Size);
            b.PutStr(" extension=");
            b.PutHex(gLateExt.start);
            b.PutStr("..");
            b.PutHex(gLateExt.end);
            b.PutStr(" (");
            bg3diag::PutMiB(b, gLateExt.end - gLateExt.start);
            b.PutStr("). Used once the current stock chunk runs out.");
        } else {
            b.PutStr("LATE Layer1 not enabled: ");
            b.PutStr(gLateSkipReason ? gLateSkipReason : "unknown");
            b.PutStr(". Game keeps the stock pool limit (no corruption). Load 00_BG3MemFix.dll with an early"
                     " loader (LoaderFix or Native Mod Loader) for the full fix.");
        }
        bg3diag::End(b);
    }

    bg3diag::Begin(b);
    b.PutStr("Layer2=");
    b.PutStr(gLayer2Active ? "ACTIVE" : "FAILED");
    bg3diag::End(b);

    gLastChunkCount.store(GaCount(), std::memory_order_relaxed);
    gCommitMilestone.store(CommittedBytes() >> kCommitMilestoneShift, std::memory_order_relaxed);
    LogGaDump("attach");

    if (gRelay) {
        gHeartbeatThread = CreateThread(nullptr, 64 * 1024, &HeartbeatThread, nullptr,
                                        STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!gHeartbeatThread) {
            bg3diag::Line("WARNING: heartbeat thread not started.");
        } else if (bg3diag::gVerbose) {
            bg3diag::Line("Heartbeat every 30 s enabled.");
        }
    }
    bg3diag::Line("Attach complete.");
}

void LogOnDetach(bool processTerminating) noexcept {
    if (bg3diag::gLog == INVALID_HANDLE_VALUE) {
        return;
    }
    bg3fix::LogBuffer b;
    bg3diag::Begin(b);
    b.PutStr("DETACH ");
    b.PutStr(processTerminating ? "(process exit)" : "(FreeLibrary)");
    b.PutStr(" PeakArenaCommittedMiB=");
    b.PutDec(CommittedBytes() / (1024ULL * 1024ULL));
    b.PutStr(" CommitFailures=");
    b.PutDec(gCommitState.failures.load(std::memory_order_relaxed));
    b.PutStr(" Layer2Spills=");
    b.PutDec(gSpillCount.load(std::memory_order_relaxed));
    b.PutStr(" LateExtInUse=");
    b.PutDec(gLateSwitched.load(std::memory_order_acquire) ? 1ULL : 0ULL);
    b.PutStr(" ExceptionsLogged=");
    b.PutDec(bg3diag::gCrashCount.load(std::memory_order_relaxed));
    bg3diag::PutMemoryStatus(b);
    bg3diag::End(b);
    LogGaDump("detach");
    bg3diag::Line("==================== session end ====================");

    const HANDLE h = bg3diag::gLog;
    bg3diag::gLog = INVALID_HANDLE_VALUE;
    CloseHandle(h);
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID reserved) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        InstallOnAttach(hModule);
    } else if (ulReasonForCall == DLL_PROCESS_DETACH) {
        LogOnDetach(reserved != nullptr);
        if (reserved == nullptr) {
            ReleaseSingleInstance();
        }
    }
    return TRUE;
}
