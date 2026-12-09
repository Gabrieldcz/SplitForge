#pragma once

// Montagem da linha de comando dos processos dos jogadores (regras do CRT / CommandLineToArgvW)

#include <string>

namespace sf {

// Regras do CRT (CommandLineToArgvW): barras invertidas só são especiais antes de aspas, então as que
// vêm antes de uma aspa (ou do fim, que recebe a aspa de fechamento) precisam ser dobradas. Sem isso,
// -logdir=C:\My Logs\ terminava em \" (aspa literal) e engolia todos os argumentos seguintes.
inline std::wstring quote_arg(const std::wstring& arg) {
    // Vazio vira "" (senão o argumento some e os seguintes andam uma posição)
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        out.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out += L"\"";
    return out;
}

}  // namespace sf
