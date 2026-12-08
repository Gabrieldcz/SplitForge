// Testes da revisão de dezembro (bugs achados depois da rodada de 05/12).
// Incluído por test_main.cpp logo antes de main(): usa SF_CHECK, g_passed/g_failed e o alias fs de lá.

namespace revisao_dez_detail {

void write_var_u32(std::vector<uint8_t>& b, uint32_t v) {
    while (v >= 0x80) {
        b.push_back(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    b.push_back(static_cast<uint8_t>(v));
}

void test_photon_valores_sem_bytes() {
    using namespace sf::photon;
    // Hashtable com 10 mil pares BooleanTrue -> BooleanTrue: 2 bytes por par no pacote, mas centenas de
    // bytes de memória por par. Tem que ser recusada pelo teto de valores, não alocada.
    std::vector<uint8_t> pkt{230, 1, 1, 21};
    write_var_u32(pkt, 10000);
    for (int i = 0; i < 10000; ++i) {
        pkt.push_back(28);
        pkt.push_back(28);
    }
    OperationRequest req;
    SF_CHECK(!deserialize_operation_request(ProtocolVersion::V18, pkt.data(), pkt.size(), req),
             "Photon recusa Hashtable gigante de valores que não gastam bytes");

    // Protocolo 1.6: array de 60 mil Null ('*') em 4 bytes
    std::vector<uint8_t> arr{230, 0, 1, 1, 121, 0xEA, 0x60, 42};
    SF_CHECK(!deserialize_operation_request(ProtocolVersion::V16, arr.data(), arr.size(), req),
             "Photon recusa array enorme de Null");

    // Mensagem normal continua funcionando
    OperationRequest ok;
    ok.opCode = 230;
    PhotonValue s;
    s.kind   = ValueKind::String;
    s.strVal = "sala";
    ok.params[255] = s;
    const auto bytes = serialize_operation_request(ProtocolVersion::V18, ok);
    OperationRequest back;
    SF_CHECK(deserialize_operation_request(ProtocolVersion::V18, bytes.data(), bytes.size(), back) &&
                 back.params.count(255) && back.params[255].strVal == "sala",
             "Photon ainda lê operação normal");
}

void test_replace_api_nao_toca_instalacao(const fs::path& tempRoot) {
    // Jogo já preparado com Goldberg: steam_appid.txt e steam_settings\ dentro da instalação.
    const fs::path game = tempRoot / L"RevDezGoldberg";
    fs::create_directories(game / L"steam_settings");
    const fs::path exe = game / L"Jogo.exe";
    { std::ofstream(exe) << "EXE"; }
    { std::ofstream(game / L"steam_api64.dll") << "API"; }
    { std::ofstream(game / L"steam_appid.txt") << "480"; }
    { std::ofstream(game / L"steam_settings" / L"configs.user.ini") << "ORIGINAL"; }

    sf::GameProfile prof;
    prof.id                        = "rev_dez_goldberg";
    prof.steamEmu.enabled          = true;
    prof.steamEmu.mode             = "replace_api";
    prof.steamEmu.steamApiRelPath  = "steam_api64.dll";
    sf::InstanceWorkspace ws;
    std::string err;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(game, exe, prof, tempRoot / L"RevDezInst", 0, ws, &err),
             "replace_api: monta a cópia do jogo");
    SF_CHECK(!fs::exists(ws.gameLinkDir / L"steam_appid.txt") && !fs::exists(ws.gameLinkDir / L"steam_settings"),
             "replace_api: steam_appid.txt e steam_settings do jogo não entram na cópia (seriam gravados por cima)");
    std::ifstream in(game / L"steam_settings" / L"configs.user.ini");
    std::string txt;
    std::getline(in, txt);
    SF_CHECK(txt == "ORIGINAL", "replace_api: steam_settings da instalação real continua intacto");
}

std::string ler_tudo(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void test_journal_parcial_e_sessao_ativa(const fs::path& tempRoot) {
    const fs::path root = tempRoot / L"RevDezJournal";
    const fs::path a = root / L"jogo" / L"a.ini";
    const fs::path b = root / L"jogo" / L"b.ini";
    fs::create_directories(a.parent_path());
    { std::ofstream(a) << "A-original"; }
    { std::ofstream(b) << "B-original"; }

    fs::path sessionDir;
    {
        sf::BackupJournal j(root / L"backups");
        j.init_session("revdez");
        SF_CHECK(j.record_file(a) && j.record_file(b), "journal: backup de dois arquivos");
        { std::ofstream(a) << "A-tela-dividida"; }
        { std::ofstream(b) << "B-tela-dividida"; }
        sessionDir = root / L"backups" / L"journal_revdez";

        // Com a sessão viva, a recuperação de pendentes não mexe neste journal
        SF_CHECK(sf::BackupJournal::recover_pending_journals(root / L"backups") == 0 &&
                     ler_tudo(a) == "A-tela-dividida",
                 "journal: recuperação de pendentes pula a sessão em andamento");

        // Some o .bak de b (antivírus, limpeza...): restauração parcial
        std::error_code ec;
        fs::remove(sessionDir / L"file_1.bak", ec);
        std::string err;
        SF_CHECK(!j.restore_all(&err), "journal: restauração parcial é reportada");
        SF_CHECK(ler_tudo(a) == "A-original", "journal: o que dava para restaurar foi restaurado");
    }

    // Depois o usuário joga fora do SplitForge e o jogo grava a.ini de novo
    { std::ofstream(a) << "A-config-nova-do-usuario"; }
    sf::BackupJournal::recover_pending_journals(root / L"backups");
    SF_CHECK(ler_tudo(a) == "A-config-nova-do-usuario",
             "journal: item já restaurado não é reaplicado na próxima abertura");
    const std::string jj = ler_tudo(sessionDir / L"journal.json");
    SF_CHECK(jj.find("b.ini") != std::string::npos && jj.find("a.ini") == std::string::npos,
             "journal: fica só o item que ainda falta");
}

void test_patcher_nao_apaga_nem_escapa(const fs::path& tempRoot) {
    const fs::path root = tempRoot / L"RevDezPatcher";
    fs::create_directories(root / L"player" / L"AppData");
    sf::TemplateVars tv;

    // Config cuja raiz é uma lista: antes virava {"a":...} e o conteúdo sumia
    const fs::path lista = root / L"lista.json";
    { std::ofstream(lista) << R"([{"nome":"slot1"},{"nome":"slot2"}])"; }
    sf::PatchOperation op;
    op.path  = "a.b";
    op.value = 1;
    std::string err;
    SF_CHECK(!sf::ConfigPatcher::patch_json_file(lista, {op}, tv, &err) &&
                 ler_tudo(lista).find("slot2") != std::string::npos,
             "patch JSON recusa raiz em lista e não apaga o conteúdo");

    // Nó intermediário que é lista não vira objeto vazio
    const fs::path inter = root / L"inter.json";
    { std::ofstream(inter) << R"({"a":[1,2,3],"x":0})"; }
    sf::PatchOperation op2;
    op2.path  = "x";
    op2.value = 5;
    SF_CHECK(sf::ConfigPatcher::patch_json_file(inter, {op, op2}, tv, &err), "patch JSON com nó intermediário em lista");
    const auto j = nlohmann::json::parse(ler_tudo(inter));
    SF_CHECK(j["a"].is_array() && j["a"].size() == 3 && j["x"] == 5,
             "patch JSON mantém a lista intacta e aplica o resto");

    // Perfil com "..\..\" no alvo não sai da pasta do jogador
    const fs::path fora = root / L"fora.json";
    sf::GameProfile prof;
    sf::ConfigPatchRule rule;
    rule.type   = "json";
    rule.scope  = "redirect_app_data";
    rule.target = "..\\..\\fora.json";
    rule.operations = {op2};
    prof.configPatches = {rule};
    sf::PatchScopeDirs dirs;
    dirs.redirectAppData = root / L"player" / L"AppData";
    sf::BackupJournal journal(root / L"backups");
    SF_CHECK(!sf::ConfigPatcher::apply_profile_patches(prof, dirs, tv, journal, &err) && !fs::exists(fora),
             "perfil com ..\\.. no alvo é recusado e não grava fora da pasta do jogador");
}

void test_perfil_por_exe_nao_mistura_jogos() {
    sf::GameProfile salvoA;
    salvoA.id             = "custom_jogo_a";
    salvoA.executableName = "Game.exe";
    sf::GameProfile embutido;
    embutido.id             = "peak";
    embutido.executableName = "PEAK.exe";
    const std::vector<sf::GameProfile> perfis{salvoA, embutido};

    sf::GameEntry a;
    a.id             = "custom_jogo_a";
    a.executablePath = L"C:/Jogos/A/Game.exe";
    sf::GameEntry b;
    b.id             = "custom_jogo_b";
    b.executablePath = L"C:/Jogos/B/Game.exe";
    sf::GameEntry peak;
    peak.id             = "custom_peak";
    peak.executablePath = L"D:/PEAK/PEAK.exe";

    const auto* pa = sf::ProfileManager::match_profile(perfis, a);
    SF_CHECK(pa && pa->id == "custom_jogo_a", "perfil salvo do jogo A continua valendo para A");
    SF_CHECK(sf::ProfileManager::match_profile(perfis, b) == nullptr,
             "jogo B com o mesmo Game.exe não herda o perfil salvo do jogo A");
    const auto* pp = sf::ProfileManager::match_profile(perfis, peak);
    SF_CHECK(pp && pp->id == "peak", "perfil embutido ainda casa pelo nome do exe");
}

void test_copia_utf8_sem_cortar_caractere() {
    // 3 caracteres japoneses de 3 bytes; num buffer de 6 bytes cabem 5: tem que parar em 3 bytes
    const std::string jp = "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0";
    char buf[6];
    sf::ui_logic::copy_utf8_to_buf(buf, sizeof(buf), jp);
    SF_CHECK(std::string(buf) == "\xE3\x82\xB2", "texto cortado não termina no meio de um caractere UTF-8");
    char big[32];
    sf::ui_logic::copy_utf8_to_buf(big, sizeof(big), jp);
    SF_CHECK(std::string(big) == jp, "texto que cabe é copiado inteiro");
}

}  // namespace revisao_dez_detail

void test_revisao_dez(const fs::path& tempRoot) {
    std::cout << "\n-- Teste: revisão de dezembro --\n";
    revisao_dez_detail::test_photon_valores_sem_bytes();
    revisao_dez_detail::test_replace_api_nao_toca_instalacao(tempRoot);
    revisao_dez_detail::test_journal_parcial_e_sessao_ativa(tempRoot);
    revisao_dez_detail::test_patcher_nao_apaga_nem_escapa(tempRoot);
    revisao_dez_detail::test_perfil_por_exe_nao_mistura_jogos();
    revisao_dez_detail::test_copia_utf8_sem_cortar_caractere();
}
