#include "hook/hook_state.hpp"

#include <dbghelp.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace sf::hook {

namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;
std::atomic<bool>            g_dumpInProgress{false};

void write_crash_text_report(const wchar_t* path, EXCEPTION_POINTERS* ep) {
    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    auto write_line = [&](const char* s) {
        DWORD w = 0;
        WriteFile(hFile, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    };

    char buf[512]{};
    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();
    const auto* rec = ep ? ep->ExceptionRecord : nullptr;
    const auto* ctx = ep ? ep->ContextRecord : nullptr;

    std::snprintf(buf, sizeof(buf),
                  "=== SplitForge Crash Report ===\r\n"
                  "PID: %lu | TID: %lu\r\n"
                  "ExceptionCode: 0x%08lX | ExceptionAddress: 0x%p\r\n",
                  static_cast<unsigned long>(pid),
                  static_cast<unsigned long>(tid),
                  rec ? static_cast<unsigned long>(rec->ExceptionCode) : 0ul,
                  rec ? rec->ExceptionAddress : nullptr);
    write_line(buf);

    if (rec && rec->ExceptionAddress) {
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(rec->ExceptionAddress), &mod) && mod) {
            wchar_t modPath[MAX_PATH]{};
            GetModuleFileNameW(mod, modPath, MAX_PATH);
            const uintptr_t rva = reinterpret_cast<uintptr_t>(rec->ExceptionAddress) -
                                  reinterpret_cast<uintptr_t>(mod);
            std::snprintf(buf, sizeof(buf), "FaultingModule: %ls + 0x%llX\r\n",
                          modPath, static_cast<unsigned long long>(rva));
            write_line(buf);
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    if (ctx) {
        std::snprintf(buf, sizeof(buf),
                      "RIP=0x%016llX RSP=0x%016llX RBP=0x%016llX\r\n"
                      "RAX=0x%016llX RBX=0x%016llX RCX=0x%016llX RDX=0x%016llX\r\n"
                      "RSI=0x%016llX RDI=0x%016llX R8 =0x%016llX R9 =0x%016llX\r\n\r\nStack Trace:\r\n",
                      static_cast<unsigned long long>(ctx->Rip),
                      static_cast<unsigned long long>(ctx->Rsp),
                      static_cast<unsigned long long>(ctx->Rbp),
                      static_cast<unsigned long long>(ctx->Rax),
                      static_cast<unsigned long long>(ctx->Rbx),
                      static_cast<unsigned long long>(ctx->Rcx),
                      static_cast<unsigned long long>(ctx->Rdx),
                      static_cast<unsigned long long>(ctx->Rsi),
                      static_cast<unsigned long long>(ctx->Rdi),
                      static_cast<unsigned long long>(ctx->R8),
                      static_cast<unsigned long long>(ctx->R9));
        write_line(buf);

        HANDLE hProc   = GetCurrentProcess();
        HANDLE hThread = GetCurrentThread();
        SymInitialize(hProc, nullptr, TRUE);

        CONTEXT walkCtx = *ctx;
        STACKFRAME64 frame{};
        frame.AddrPC.Offset    = walkCtx.Rip;
        frame.AddrPC.Mode      = AddrModeFlat;
        frame.AddrFrame.Offset = walkCtx.Rbp;
        frame.AddrFrame.Mode   = AddrModeFlat;
        frame.AddrStack.Offset = walkCtx.Rsp;
        frame.AddrStack.Mode   = AddrModeFlat;

        for (int i = 0; i < 48; ++i) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, hProc, hThread, &frame, &walkCtx,
                             nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) {
                break;
            }
            if (frame.AddrPC.Offset == 0) break;

            HMODULE m = nullptr;
            wchar_t mName[MAX_PATH]{L"<unknown>"};
            uintptr_t off = frame.AddrPC.Offset;
            if (GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(frame.AddrPC.Offset), &m) && m) {
                GetModuleFileNameW(m, mName, MAX_PATH);
                const wchar_t* slash = wcsrchr(mName, L'\\');
                if (slash) {
                    std::memmove(mName, slash + 1, (wcslen(slash + 1) + 1) * sizeof(wchar_t));
                }
                off = frame.AddrPC.Offset - reinterpret_cast<uintptr_t>(m);
            }
            std::snprintf(buf, sizeof(buf), "  #%02d  0x%016llX  (%ls + 0x%llX)\r\n",
                          i,
                          static_cast<unsigned long long>(frame.AddrPC.Offset),
                          mName,
                          static_cast<unsigned long long>(off));
            write_line(buf);
        }
        SymCleanup(hProc);
    }
#endif

    CloseHandle(hFile);
}

LONG WINAPI splitforge_unhandled_exception_filter(EXCEPTION_POINTERS* ep) {
    if (!g_dumpInProgress.exchange(true)) {
        auto& st = state();
        if (st.cfg.logDir[0] != L'\0') {
            const wchar_t* instName = st.cfg.instanceName[0] ? st.cfg.instanceName : L"Instance";
            const DWORD pid = GetCurrentProcessId();

            wchar_t txtPath[MAX_PATH * 2]{};
            wchar_t dmpPath[MAX_PATH * 2]{};
            std::swprintf(txtPath, MAX_PATH * 2, L"%ls\\crash_%ls_%lu.txt",
                          st.cfg.logDir, instName, static_cast<unsigned long>(pid));
            std::swprintf(dmpPath, MAX_PATH * 2, L"%ls\\crash_%ls_%lu.dmp",
                          st.cfg.logDir, instName, static_cast<unsigned long>(pid));

            write_crash_text_report(txtPath, ep);

            HANDLE hDmp = CreateFileW(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hDmp != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId          = GetCurrentThreadId();
                mei.ExceptionPointers = ep;
                mei.ClientPointers    = FALSE;
                MiniDumpWriteDump(
                    GetCurrentProcess(), pid, hDmp,
                    static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo),
                    ep ? &mei : nullptr, nullptr, nullptr);
                CloseHandle(hDmp);
            }

            hook_log("Captured unhandled exception 0x%08lX — saved crash report & minidump.",
                     ep && ep->ExceptionRecord ? static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode) : 0ul);
        }
    }

    if (g_prevFilter) {
        return g_prevFilter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

bool install_crash_handler() {
    g_prevFilter = SetUnhandledExceptionFilter(&splitforge_unhandled_exception_filter);
    hook_log("Installed persistent crash handler (MiniDump + StackWalk64).");
    return true;
}

}  // namespace sf::hook
