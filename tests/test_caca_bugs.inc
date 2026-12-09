// Rodada de caça a bugs (09/12): cada bug tem um teste aqui que falhava antes da correção.
// Incluído por test_main.cpp antes de main(): usa SF_CHECK e g_passed/g_failed.

namespace caca_detail {

bool utf8_valido(const std::string& s) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0) > 0 ||
           s.empty();
}

// Bug 1: nome de jogo em Latin-1 no appmanifest (repack/ferramenta de terceiros) fazia o json::dump do cache lançar
// type_error 316 numa thread sem try/catch: o SplitForge fechava sozinho em toda abertura.
void bug01_nome_latin1_no_manifesto(const fs::path& root) {
    const fs::path lib = root / L"bug01_lib";
    fs::create_directories(lib / L"steamapps" / L"common" / L"Poke");
    write_minimal_pe_exe(lib / L"steamapps" / L"common" / L"Poke" / L"Poke.exe", true, 8192);
    {
        std::ofstream acf(lib / L"steamapps" / L"appmanifest_4242001.acf", std::ios::binary);
        acf << "\"AppState\"\n{\n\t\"appid\"\t\t\"4242001\"\n\t\"name\"\t\t\"Pok\xE9mon Fan\"\n"
               "\t\"installdir\"\t\t\"Poke\"\n}\n";
    }
    sf::GameLibrary glib;
    sf::AppSettings st;
    st.autoScanExternalGames = false;
    st.extraSteamLibraries.push_back(lib);
    const fs::path cache = root / L"bug01_cache.json";
    bool lancou = false;
    std::vector<sf::GameEntry> jogos;
    try {
        jogos = glib.scan_all_games(st, cache, true);
    } catch (...) {
        lancou = true;
    }
    SF_CHECK(!lancou, "bug01: varredura com nome Latin-1 no manifesto não derruba o app");
    bool achou = false;
    for (const auto& g : jogos) {
        if (g.steamAppId == 4242001u) achou = utf8_valido(g.name) && g.name.find("mon Fan") != std::string::npos;
    }
    SF_CHECK(achou, "bug01: o jogo aparece com o nome em UTF-8 válido");
    bool cacheOk = false;
    try {
        std::ifstream f(cache);
        cacheOk = !nlohmann::json::parse(f).is_discarded();
    } catch (...) {
    }
    SF_CHECK(cacheOk, "bug01: o cache da biblioteca foi gravado e lê de volta");
}

// Bug 2: um único campo com tipo errado no settings.json (ex.: "steam_account_offset":"2" editado à mão) fazia o
// j.value lançar; o catch devolvia tudo no padrão e o app depois gravava por cima, apagando jogos ocultos, pastas,
// bibliotecas extras e IPs dos amigos.
void bug02_settings_com_campo_de_tipo_errado(const fs::path& root) {
    const fs::path p = root / L"bug02_settings.json";
    {
        std::ofstream f(p, std::ios::binary);
        f << R"({"steam_account_offset":"2","low_power_mode":"sim","hidden_game_ids":["jogo_x"],)"
             R"("remote_peer_ips":["10.0.0.5"],"ui_scale_percent":125})";
    }
    sf::GameLibrary lib;
    sf::AppSettings st;
    lib.load_settings(p, st);
    SF_CHECK(st.hiddenGameIds.size() == 1 && st.hiddenGameIds[0] == "jogo_x",
             "bug02: jogos ocultos sobrevivem a um campo com tipo errado");
    SF_CHECK(st.remotePeerIps.size() == 1, "bug02: IPs dos amigos sobrevivem a um campo com tipo errado");
    SF_CHECK(st.uiScalePercent == 125, "bug02: campos válidos continuam sendo lidos");
    SF_CHECK(st.steamAccountOffset == 0 && st.lowPowerMode, "bug02: campo com tipo errado fica no padrão");

    // Raiz que não é objeto: não pode virar configuração padrão gravada por cima sem guardar o original
    const fs::path p2 = root / L"bug02_lista.json";
    { std::ofstream(p2, std::ios::binary) << "[1,2,3]"; }
    sf::AppSettings st2;
    lib.load_settings(p2, st2);
    std::error_code ec;
    SF_CHECK(fs::exists(root / L"bug02_lista.json.bad", ec), "bug02: arquivo ilegível é guardado como .bad antes de recomeçar");
    SF_CHECK(!st2.coldClientDir.empty() || sf::GameLibrary::autodetect_coldclient_dir().empty(),
             "bug02: com arquivo ilegível o ColdClient ainda é detectado sozinho");
}

}  // namespace caca_detail

void test_caca_bugs(const fs::path& tempRoot) {
    std::cout << "-- Caça a bugs (09/12) --\n";
    caca_detail::bug01_nome_latin1_no_manifesto(tempRoot);
    caca_detail::bug02_settings_com_campo_de_tipo_errado(tempRoot);
}
