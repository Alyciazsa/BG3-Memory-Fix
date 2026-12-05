#pragma once
// Verbose single-file diagnostics for BG3MemFix (BG3MemFix.log).
//
// Rules for everything in here:
//   * no CRT heap, no C++ exceptions, no USER32 - only kernel32 + stack buffers;
//   * every write is one WriteFile on a FILE_APPEND_DATA handle, so lines from different threads
//     never interleave inside a line and everything already written survives a hard crash;
//   * the crash handler never takes the loader lock (module names come from a cached table).

#include <windows.h>
#include <psapi.h>
// psapi.h maps GetModuleBaseName -> K32GetModuleBaseNameA/W; that would rewrite bg3fix::GetModuleBaseName.
#ifdef GetModuleBaseName
#undef GetModuleBaseName
#endif

#include <atomic>
#include <cstdint>
#include <cstring>

#include "CommonHelpers.h"

namespace bg3diag {

inline constexpr uint64_t kLogMaxBytesAtStart = 4ULL * 1024ULL * 1024ULL;   // older content is dropped above this
inline constexpr uint64_t kLogMaxBytesSession = 16ULL * 1024ULL * 1024ULL;  // periodic lines stop above this
inline constexpr DWORD kHeartbeatMs = 30000;
inline constexpr uint32_t kMaxCrashRecords = 8;
inline constexpr int kMaxStackFrames = 32;
inline constexpr size_t kMaxCachedModules = 384;

// ------------------------------------------------------------------------------------------------
// Log handle + line prefix
// ------------------------------------------------------------------------------------------------
inline HANDLE gLog = INVALID_HANDLE_VALUE;
inline bool gVerbose = false; // BG3MemFix.ini LogVerbose=1: module list, allocator dumps, heartbeat lines
inline std::atomic<uint64_t> gBytesThisSession{0};

// "[2026-12-05 01:23:45.678 T01234] "
inline void Begin(bg3fix::LogBuffer& b) noexcept {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    b.PutChar('[');
    b.PutDecPad4(st.wYear);
    b.PutChar('-');
    b.PutDecPad2(st.wMonth);
    b.PutChar('-');
    b.PutDecPad2(st.wDay);
    b.PutChar(' ');
    b.PutDecPad2(st.wHour);
    b.PutChar(':');
    b.PutDecPad2(st.wMinute);
    b.PutChar(':');
    b.PutDecPad2(st.wSecond);
    b.PutChar('.');
    b.PutChar(static_cast<char>('0' + ((st.wMilliseconds / 100U) % 10U)));
    b.PutDecPad2(static_cast<uint32_t>(st.wMilliseconds % 100U));
    b.PutStr(" T");
    const DWORD tid = GetCurrentThreadId();
    char tmp[12]{};
    DWORD v = tid;
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10U));
        v /= 10U;
    } while (v != 0 && n < 10);
    for (int pad = n; pad < 5; ++pad) {
        b.PutChar('0');
    }
    while (n > 0) {
        b.PutChar(tmp[--n]);
    }
    b.PutStr("] ");
}

inline void End(bg3fix::LogBuffer& b) noexcept {
    // Keep the line terminator even if the buffer is full.
    if (b.len > sizeof(b.data) - 2) {
        b.len = static_cast<DWORD>(sizeof(b.data) - 2);
    }
    b.PutStr("\r\n");
    if (gLog != INVALID_HANDLE_VALUE && b.len > 0) {
        DWORD written = 0;
        WriteFile(gLog, b.data, b.len, &written, nullptr);
        gBytesThisSession.fetch_add(written, std::memory_order_relaxed);
    }
    b.len = 0;
}

inline void Line(const char* msg) noexcept {
    bg3fix::LogBuffer b;
    Begin(b);
    b.PutStr(msg);
    End(b);
}

inline bool PeriodicBudgetLeft() noexcept {
    return gBytesThisSession.load(std::memory_order_relaxed) < kLogMaxBytesSession;
}

inline void PutMiB(bg3fix::LogBuffer& b, uint64_t bytes) noexcept {
    b.PutDec(bytes / (1024ULL * 1024ULL));
    b.PutStr("MiB");
}

// ------------------------------------------------------------------------------------------------
// Memory status (kernel32 only)
// ------------------------------------------------------------------------------------------------
inline void PutMemoryStatus(bg3fix::LogBuffer& b) noexcept {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        b.PutStr(" Sys[load=");
        b.PutDec(ms.dwMemoryLoad);
        b.PutStr("% physAvail=");
        PutMiB(b, ms.ullAvailPhys);
        b.PutStr("/");
        PutMiB(b, ms.ullTotalPhys);
        b.PutStr(" commitAvail=");
        PutMiB(b, ms.ullAvailPageFile);
        b.PutStr("/");
        PutMiB(b, ms.ullTotalPageFile);
        b.PutStr(" vaAvail=");
        PutMiB(b, ms.ullAvailVirtual);
        b.PutStr("]");
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        b.PutStr(" Proc[private=");
        PutMiB(b, pmc.PrivateUsage);
        b.PutStr(" peakCommit=");
        PutMiB(b, pmc.PeakPagefileUsage);
        b.PutStr(" ws=");
        PutMiB(b, pmc.WorkingSetSize);
        b.PutStr(" peakWs=");
        PutMiB(b, pmc.PeakWorkingSetSize);
        b.PutStr("]");
    }
}

// ------------------------------------------------------------------------------------------------
// Module table: filled outside the crash path (attach + heartbeat), read lock-free by the crash
// handler. Two buffers; writers fill the inactive one and flip the index.
// ------------------------------------------------------------------------------------------------
struct ModuleEntry {
    uint64_t base;
    uint64_t size;
    char name[40];
};
struct ModuleTable {
    ModuleEntry e[kMaxCachedModules];
    size_t count;
};
inline ModuleTable gModTables[2]{};
inline std::atomic<int> gModActive{0};
inline SRWLOCK gModWriteLock = SRWLOCK_INIT;

inline void CopyBaseNameAscii(const wchar_t* full, char (&out)[40]) noexcept {
    const wchar_t* name = full;
    for (const wchar_t* p = full; *p; ++p) {
        if (*p == L'\\' || *p == L'/') {
            name = p + 1;
        }
    }
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(out); ++i) {
        const wchar_t wc = name[i];
        out[i] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
    }
    out[i] = '\0';
}

// Refreshes the cached module table. With `logNew`, every module that was not in the previous table
// is logged ("MODULE+"), which shows what other loaders/mods arrive after us.
inline size_t RefreshModuleTable(bool logAll, bool logNew) noexcept {
    HMODULE mods[kMaxCachedModules]{};
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        return 0;
    }
    size_t n = needed / sizeof(HMODULE);
    if (n > kMaxCachedModules) {
        n = kMaxCachedModules;
    }

    AcquireSRWLockExclusive(&gModWriteLock);
    const int active = gModActive.load(std::memory_order_acquire);
    const ModuleTable& prev = gModTables[active];
    ModuleTable& next = gModTables[active ^ 1];
    next.count = 0;
    for (size_t i = 0; i < n; ++i) {
        MODULEINFO mi{};
        if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi))) {
            continue;
        }
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(mods[i], path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            continue;
        }
        ModuleEntry& me = next.e[next.count++];
        me.base = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
        me.size = mi.SizeOfImage;
        CopyBaseNameAscii(path, me.name);

        bool isNew = true;
        if (logNew) {
            for (size_t j = 0; j < prev.count; ++j) {
                if (prev.e[j].base == me.base) {
                    isNew = false;
                    break;
                }
            }
        }
        if (logAll || (logNew && isNew)) {
            bg3fix::LogBuffer b;
            Begin(b);
            b.PutStr(logAll ? "  module " : "MODULE+ ");
            b.PutHex(me.base, 12);
            b.PutStr(" size=");
            b.PutHex(me.size);
            b.PutChar(' ');
            b.PutWideAsAscii(path);
            End(b);
        }
    }
    gModActive.store(active ^ 1, std::memory_order_release);
    ReleaseSRWLockExclusive(&gModWriteLock);
    return next.count;
}

// "bg3.exe+0x49AE7C6" or "0x7FF6...(?)". Lock-free; safe inside the crash handler.
inline void PutAddrSym(bg3fix::LogBuffer& b, uint64_t addr) noexcept {
    const ModuleTable& t = gModTables[gModActive.load(std::memory_order_acquire)];
    for (size_t i = 0; i < t.count && i < kMaxCachedModules; ++i) {
        const ModuleEntry& me = t.e[i];
        if (addr >= me.base && addr - me.base < me.size) {
            b.PutStr(me.name);
            b.PutChar('+');
            b.PutHex(addr - me.base);
            return;
        }
    }
    b.PutHex(addr);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.AllocationBase) {
        b.PutStr("(alloc ");
        b.PutHex(reinterpret_cast<uint64_t>(mbi.AllocationBase));
        b.PutStr(")");
    } else {
        b.PutStr("(?)");
    }
}

// ------------------------------------------------------------------------------------------------
// Session header
// ------------------------------------------------------------------------------------------------
using PfnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);

inline void LogSessionHeader(const char* version, HMODULE hSelf, uint64_t prevLogBytes, bool logWasReset) noexcept {
    bg3fix::LogBuffer b;
    Begin(b);
    b.PutStr("==================== BG3MemFix ");
    b.PutStr(version);
    b.PutStr(" session start (build " __DATE__ " " __TIME__ ") ====================");
    End(b);

    Begin(b);
    b.PutStr("Log: single file, appended per session; reset when larger than ");
    PutMiB(b, kLogMaxBytesAtStart);
    b.PutStr(". Size before this session=");
    b.PutDec(prevLogBytes);
    b.PutStr(logWasReset ? " (was reset)" : "");
    End(b);

    wchar_t path[MAX_PATH]{};
    Begin(b);
    b.PutStr("PID=");
    b.PutDec(GetCurrentProcessId());
    b.PutStr(" Exe=");
    if (GetModuleFileNameW(nullptr, path, MAX_PATH)) {
        b.PutWideAsAscii(path);
    }
    End(b);

    Begin(b);
    b.PutStr("Dll=");
    if (GetModuleFileNameW(hSelf, path, MAX_PATH)) {
        b.PutWideAsAscii(path);
    }
    b.PutStr(" DllBase=");
    b.PutHex(reinterpret_cast<uint64_t>(hSelf));
    End(b);

    Begin(b);
    b.PutStr("CommandLine=");
    const wchar_t* cmd = GetCommandLineW();
    if (cmd) {
        wchar_t clip[400]{};
        size_t i = 0;
        for (; cmd[i] && i + 1 < 400; ++i) {
            clip[i] = cmd[i];
        }
        clip[i] = L'\0';
        b.PutWideAsAscii(clip);
    }
    End(b);

    Begin(b);
    b.PutStr("OS=");
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        auto rtlGetVersion = reinterpret_cast<PfnRtlGetVersion>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
        OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (rtlGetVersion && rtlGetVersion(&vi) == 0) {
            b.PutDec(vi.dwMajorVersion);
            b.PutChar('.');
            b.PutDec(vi.dwMinorVersion);
            b.PutChar('.');
            b.PutDec(vi.dwBuildNumber);
        }
    }
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    b.PutStr(" CPUs=");
    b.PutDec(si.dwNumberOfProcessors);
    b.PutStr(" Page=");
    b.PutHex(si.dwPageSize);
    b.PutStr(" Granularity=");
    b.PutHex(si.dwAllocationGranularity);
    b.PutStr(" AppVA=");
    b.PutHex(reinterpret_cast<uint64_t>(si.lpMinimumApplicationAddress));
    b.PutStr("..");
    b.PutHex(reinterpret_cast<uint64_t>(si.lpMaximumApplicationAddress));
    End(b);

    Begin(b);
    b.PutStr("Memory at attach:");
    PutMemoryStatus(b);
    End(b);

    if (gVerbose) {
        Line("Modules loaded before BG3MemFix (shows which loader/proxy brought us in):");
        RefreshModuleTable(true, false);
    } else {
        RefreshModuleTable(false, false); // still needed to name modules in crash records
    }
}

// ------------------------------------------------------------------------------------------------
// Crash capture: vectored handler, first-chance, logs and always continues the search so the game's
// own crash handling / dumps behave exactly as without us. Only fatal-class codes are recorded.
// ------------------------------------------------------------------------------------------------
using AppendStateFn = void (*)(bg3fix::LogBuffer& b) noexcept;
inline AppendStateFn gAppendState = nullptr; // set by the DLL: GA + Layer state for crash records
inline std::atomic<uint32_t> gCrashCount{0};
inline std::atomic<DWORD> gCrashOwner{0};
inline uint64_t gLastCrashAddr = 0;
inline DWORD gLastCrashCode = 0;
inline PVOID gVehHandle = nullptr;

inline const char* ExceptionName(DWORD code) noexcept {
    switch (code) {
    case 0xC0000005: return "ACCESS_VIOLATION";
    case 0xC000001D: return "ILLEGAL_INSTRUCTION";
    case 0xC0000096: return "PRIV_INSTRUCTION";
    case 0xC0000094: return "INT_DIVIDE_BY_ZERO";
    case 0xC00000FD: return "STACK_OVERFLOW";
    case 0xC0000374: return "HEAP_CORRUPTION";
    case 0xC0000409: return "STACK_BUFFER_OVERRUN/FAST_FAIL";
    case 0xC0000006: return "IN_PAGE_ERROR";
    case 0xC000008C: return "ARRAY_BOUNDS_EXCEEDED";
    default: return nullptr;
    }
}

__declspec(noinline) inline void LogStackWalk(const CONTEXT* start) noexcept {
    ULONG_PTR lowLimit = 0;
    ULONG_PTR highLimit = 0;
    GetCurrentThreadStackLimits(&lowLimit, &highLimit);

    CONTEXT ctx = *start;
    bg3fix::LogBuffer b;
    for (int frame = 0; frame < kMaxStackFrames; ++frame) {
        if (ctx.Rip == 0) {
            break;
        }
        Begin(b);
        b.PutStr("    #");
        b.PutDec(static_cast<uint64_t>(frame));
        b.PutChar(' ');
        PutAddrSym(b, ctx.Rip);
        b.PutStr(" rsp=");
        b.PutHex(ctx.Rsp);
        End(b);

        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (fe) {
            PVOID handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fe, &ctx, &handlerData, &establisher, nullptr);
        } else {
            // Leaf function: return address is at [rsp].
            if (ctx.Rsp < lowLimit || ctx.Rsp + 8 > highLimit) {
                break;
            }
            ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
        }
        if (ctx.Rsp < lowLimit || ctx.Rsp >= highLimit) {
            break;
        }
    }
}

__declspec(noinline) inline void LogCrashRecord(EXCEPTION_POINTERS* ep, uint32_t index) noexcept {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    const CONTEXT* c = ep->ContextRecord;
    const DWORD code = er->ExceptionCode;
    const uint64_t addr = reinterpret_cast<uint64_t>(er->ExceptionAddress);

    bg3fix::LogBuffer b;
    Begin(b);
    b.PutStr("!!! EXCEPTION #");
    b.PutDec(index + 1U);
    b.PutStr(" (first-chance; the game may still handle it) code=");
    b.PutHex(code, 8);
    b.PutChar(' ');
    const char* name = ExceptionName(code);
    b.PutStr(name ? name : "?");
    b.PutStr(" at ");
    PutAddrSym(b, addr);
    if (code == 0xC0000005 && er->NumberParameters >= 2) {
        const ULONG_PTR op = er->ExceptionInformation[0];
        b.PutStr(op == 0 ? " READ of " : (op == 1 ? " WRITE to " : (op == 8 ? " EXECUTE at " : " op? at ")));
        b.PutHex(er->ExceptionInformation[1]);
    }
    End(b);

    if (code == 0xC00000FD) {
        Line("    (stack overflow: registers/stack walk skipped to avoid a second fault)");
        return;
    }

    Begin(b);
    b.PutStr("    RIP=");
    b.PutHex(c->Rip);
    b.PutStr(" RSP=");
    b.PutHex(c->Rsp);
    b.PutStr(" RBP=");
    b.PutHex(c->Rbp);
    b.PutStr(" RAX=");
    b.PutHex(c->Rax);
    b.PutStr(" RBX=");
    b.PutHex(c->Rbx);
    b.PutStr(" RCX=");
    b.PutHex(c->Rcx);
    b.PutStr(" RDX=");
    b.PutHex(c->Rdx);
    End(b);
    Begin(b);
    b.PutStr("    RSI=");
    b.PutHex(c->Rsi);
    b.PutStr(" RDI=");
    b.PutHex(c->Rdi);
    b.PutStr(" R8=");
    b.PutHex(c->R8);
    b.PutStr(" R9=");
    b.PutHex(c->R9);
    b.PutStr(" R10=");
    b.PutHex(c->R10);
    b.PutStr(" R11=");
    b.PutHex(c->R11);
    End(b);
    Begin(b);
    b.PutStr("    R12=");
    b.PutHex(c->R12);
    b.PutStr(" R13=");
    b.PutHex(c->R13);
    b.PutStr(" R14=");
    b.PutHex(c->R14);
    b.PutStr(" R15=");
    b.PutHex(c->R15);
    End(b);

    Begin(b);
    b.PutStr("    Memory:");
    PutMemoryStatus(b);
    End(b);

    if (gAppendState) {
        Begin(b);
        b.PutStr("    State:");
        gAppendState(b);
        End(b);
    }

    Line("    Stack:");
    LogStackWalk(c);
}

inline LONG CALLBACK CrashVectoredHandler(EXCEPTION_POINTERS* ep) noexcept {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord || gLog == INVALID_HANDLE_VALUE) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!ExceptionName(code)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD tid = GetCurrentThreadId();
    DWORD expected = 0;
    if (!gCrashOwner.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) {
        return EXCEPTION_CONTINUE_SEARCH; // nested fault in our own logging, or another thread is logging
    }
    const uint64_t addr = reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress);
    if (!(addr == gLastCrashAddr && code == gLastCrashCode)) {
        const uint32_t idx = gCrashCount.fetch_add(1U, std::memory_order_relaxed);
        if (idx < kMaxCrashRecords) {
            gLastCrashAddr = addr;
            gLastCrashCode = code;
            LogCrashRecord(ep, idx);
        }
    }
    gCrashOwner.store(0, std::memory_order_release);
    return EXCEPTION_CONTINUE_SEARCH;
}

inline void InstallCrashHandler() noexcept {
    if (!gVehHandle) {
        gVehHandle = AddVectoredExceptionHandler(0, &CrashVectoredHandler);
    }
}

} // namespace bg3diag
