#include "hook/hook_state.hpp"

#include <dbghelp.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace sf::hook {

namespace {

// O filtro de exceção roda na thread que travou, muitas vezes com o heap corrompido ou com locks do loader/heap presos.
// Por isso ele NÃO faz trabalho pesado: só entrega o EXCEPTION_POINTERS para uma thread de dump criada ANTES (na
// instalação, fora de qualquer crash) e espera no máximo kDumpTimeoutMs. Se a thread de dump travar (heap/loader lock
// preso) ou ela mesma falhar, o jogo segue para o próximo filtro e encerra normalmente, sem ficar pendurado.
constexpr DWORD kDumpTimeoutMs = 10000;

LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;
std::atomic<bool>            g_dumpInProgress{false};

HANDLE                       g_dumpRequestEvent = nullptr;
HANDLE                       g_dumpDoneEvent    = nullptr;
DWORD                        g_dumpThreadId     = 0;
EXCEPTION_POINTERS*          g_pendingEp        = nullptr;
DWORD                        g_pendingThreadId  = 0;

// Caminhos montados na instalação (o filtro não formata nada)
wchar_t g_txtPath[MAX_PATH * 2]{};
wchar_t g_dmpPath[MAX_PATH * 2]{};

// Buffer estático: nenhuma alocação de heap ao escrever o relatório
char g_lineBuf[768]{};

void write_str(HANDLE hFile, const char* s) {
    DWORD w = 0;
    WriteFile(hFile, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
}

// Nome-base do módulo que contém addr (sem alocar). Retorna false se o endereço não pertence a nenhum módulo (JIT).
bool module_name_for(uintptr_t addr, wchar_t* out, size_t outCount, uintptr_t& outBase) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addr), &m) || !m) {
        return false;
    }
    wchar_t full[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(m, full, MAX_PATH);
    if (len == 0) return false;
    const wchar_t* slash = wcsrchr(full, L'\\');
    const wchar_t* base  = slash ? slash + 1 : full;
    size_t i = 0;
    for (; base[i] != L'\0' && i + 1 < outCount; ++i) out[i] = base[i];
    out[i]  = L'\0';
    outBase = reinterpret_cast<uintptr_t>(m);
    return true;
}

bool is_readable_qword(uintptr_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + sizeof(DWORD64) <= regionEnd;
}

void write_crash_text_report(const wchar_t* path, EXCEPTION_POINTERS* ep) {
    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    const auto* rec = ep ? ep->ExceptionRecord : nullptr;
    const auto* ctx = ep ? ep->ContextRecord : nullptr;

    std::snprintf(g_lineBuf, sizeof(g_lineBuf),
                  "=== SplitForge Crash Report ===\r\n"
                  "PID: %lu | TID: %lu\r\n"
                  "ExceptionCode: 0x%08lX | ExceptionAddress: 0x%p\r\n",
                  static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(g_pendingThreadId),
                  rec ? static_cast<unsigned long>(rec->ExceptionCode) : 0ul,
                  rec ? rec->ExceptionAddress : nullptr);
    write_str(hFile, g_lineBuf);

    if (rec && rec->ExceptionAddress) {
        wchar_t modName[MAX_PATH]{};
        uintptr_t modBase = 0;
        if (module_name_for(reinterpret_cast<uintptr_t>(rec->ExceptionAddress), modName, MAX_PATH, modBase)) {
            std::snprintf(g_lineBuf, sizeof(g_lineBuf), "FaultingModule: %ls + 0x%llX\r\n", modName,
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rec->ExceptionAddress) - modBase));
            write_str(hFile, g_lineBuf);
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    if (ctx) {
        std::snprintf(g_lineBuf, sizeof(g_lineBuf),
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
        write_str(hFile, g_lineBuf);

        // Desenrola a pilha com as tabelas de unwind do próprio Windows (RtlLookupFunctionEntry + RtlVirtualUnwind):
        // não precisa do SymInitialize (que, com fInvadeProcess=TRUE, carregava símbolos de todos os módulos dentro do crash)
        CONTEXT walk = *ctx;
        for (int i = 0; i < 48; ++i) {
            const uintptr_t pc = static_cast<uintptr_t>(walk.Rip);
            if (pc == 0) break;

            wchar_t modName[MAX_PATH]{L"<unknown>"};
            uintptr_t modBase = 0;
            uintptr_t off     = pc;
            if (module_name_for(pc, modName, MAX_PATH, modBase)) off = pc - modBase;
            std::snprintf(g_lineBuf, sizeof(g_lineBuf), "  #%02d  0x%016llX  (%ls + 0x%llX)\r\n", i,
                          static_cast<unsigned long long>(pc), modName, static_cast<unsigned long long>(off));
            write_str(hFile, g_lineBuf);

            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(walk.Rip, &imageBase, nullptr);
            if (fe) {
                PVOID   handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, walk.Rip, fe, &walk, &handlerData, &establisher, nullptr);
            } else {
                // Função folha (sem tabela de unwind): o endereço de retorno está no topo da pilha
                if (!is_readable_qword(static_cast<uintptr_t>(walk.Rsp))) break;
                walk.Rip = *reinterpret_cast<const DWORD64*>(static_cast<uintptr_t>(walk.Rsp));
                walk.Rsp += sizeof(DWORD64);
            }
        }
    }
#endif

    CloseHandle(hFile);
}

void write_minidump(const wchar_t* path, EXCEPTION_POINTERS* ep) {
    HANDLE hDmp = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDmp == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId          = g_pendingThreadId;
    mei.ExceptionPointers = ep;
    mei.ClientPointers    = FALSE;
    // Gravado de OUTRA thread do mesmo processo (forma recomendada pela Microsoft para o MiniDumpWriteDump)
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hDmp,
                      static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo),
                      ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(hDmp);
}

DWORD WINAPI crash_dump_thread_proc(LPVOID) {
    for (;;) {
        if (WaitForSingleObject(g_dumpRequestEvent, INFINITE) != WAIT_OBJECT_0) return 0;
        EXCEPTION_POINTERS* ep = g_pendingEp;
        write_crash_text_report(g_txtPath, ep);
        write_minidump(g_dmpPath, ep);
        hook_log("Captured unhandled exception 0x%08lX — saved crash report & minidump.",
                 ep && ep->ExceptionRecord ? static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode) : 0ul);
        SetEvent(g_dumpDoneEvent);
    }
}

LONG WINAPI splitforge_unhandled_exception_filter(EXCEPTION_POINTERS* ep) {
    // A própria thread de dump falhou no meio do dump (heap corrompido): libera quem espera e encerra só esta thread
    if (g_dumpThreadId != 0 && GetCurrentThreadId() == g_dumpThreadId) {
        if (g_dumpDoneEvent) SetEvent(g_dumpDoneEvent);
        ExitThread(1);
    }

    if (g_dumpRequestEvent && g_dumpDoneEvent && !g_dumpInProgress.exchange(true)) {
        g_pendingEp       = ep;
        g_pendingThreadId = GetCurrentThreadId();
        SetEvent(g_dumpRequestEvent);
        // Nunca trava o jogo: espera no máximo kDumpTimeoutMs pelo relatório + minidump
        WaitForSingleObject(g_dumpDoneEvent, kDumpTimeoutMs);
    }

    if (g_prevFilter) {
        return g_prevFilter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

bool install_crash_handler() {
    auto& st = state();
    if (st.cfg.logDir[0] == L'\0') return false;

    const wchar_t* instName = st.cfg.instanceName[0] ? st.cfg.instanceName : L"Instance";
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
    std::swprintf(g_txtPath, MAX_PATH * 2, L"%ls\\crash_%ls_%lu.txt", st.cfg.logDir, instName, pid);
    std::swprintf(g_dmpPath, MAX_PATH * 2, L"%ls\\crash_%ls_%lu.dmp", st.cfg.logDir, instName, pid);

    // Eventos sem nome (o isolamento de mutex/evento só mexe em objetos nomeados) e thread de dump criados agora,
    // fora de qualquer crash: o filtro não precisa criar thread nem alocar nada
    g_dumpRequestEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_dumpDoneEvent    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_dumpRequestEvent || !g_dumpDoneEvent) return false;

    HANDLE hThread = CreateThread(nullptr, 256 * 1024, &crash_dump_thread_proc, nullptr,
                                  STACK_SIZE_PARAM_IS_A_RESERVATION, &g_dumpThreadId);
    if (!hThread) return false;
    CloseHandle(hThread);

    g_prevFilter = SetUnhandledExceptionFilter(&splitforge_unhandled_exception_filter);
    hook_log("Installed persistent crash handler (dump thread + RtlVirtualUnwind + MiniDump, timeout %lu ms).",
             static_cast<unsigned long>(kDumpTimeoutMs));
    return true;
}

}  // namespace sf::hook
