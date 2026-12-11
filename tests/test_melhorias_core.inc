// Testes das melhorias do núcleo (isolamento de saves, workspace, journal, IDs, patches e sessão sem hook).
// Incluído por tests/test_main.cpp logo antes de main(): usa SF_CHECK, write_minimal_pe_exe e get_exe_dir de lá.

#include "core/launcher/session_manager.hpp"

namespace {

std::string mc_read_all(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void mc_write(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << text;
}

bool mc_is_reparse(const fs::path& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool mc_is_real_dir(const fs::path& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
}

DWORD mc_link_count(const fs::path& p) {
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    return ok ? info.nNumberOfLinks : 0;
}

}  // namespace

void test_melhorias_core(const fs::path& tempRoot) {
    std::cout << "-- Test MC: Melhorias do nucleo (saves isolados, copy_dirs, overlay, journal, IDs, sessao sem hook) --\n";
    std::error_code ec;
    const fs::path base = tempRoot / L"MelhoriasCore";
    fs::create_directories(base, ec);

    // Instalação falsa do jogo: assets pesados, saves na raiz e uma pasta Saved profunda (estilo Unreal)
    const fs::path gameDir = base / L"FakeGame";
    const fs::path exe     = gameDir / L"FakeGame.exe";
    write_minimal_pe_exe(exe, true);
    mc_write(gameDir / L"HeavyAssets" / L"big.pak", "ASSET_ORIGINAL");
    mc_write(gameDir / L"Saves" / L"slot1.sav", "SAVE_ORIGINAL");
    mc_write(gameDir / L"Saves" / L"Sub" / L"deep.sav", "DEEP_ORIGINAL");
    mc_write(gameDir / L"Content" / L"Paks" / L"pak0.pak", "PAK_ORIGINAL");
    mc_write(gameDir / L"Content" / L"Saved" / L"SaveGames" / L"world.dat", "WORLD_ORIGINAL");
    mc_write(gameDir / L"Mods" / L"Sub" / L"mod.txt", "MOD_ORIGINAL");
    mc_write(gameDir / L"Data" / L"game.ini", "[Video]\nWidth=1920\n");
    mc_write(gameDir / L"Data" / L"Deep" / L"Deeper" / L"Deepest" / L"blob.bin", "BLOB");

    sf::GameProfile prof;
    prof.id = "mc_fake_game";
    prof.workspace.copyDirs = {"Mods"};
    {
        sf::ConfigPatchRule rule;
        rule.type   = "ini";
        rule.scope  = "instance_file";
        rule.target = "Data/game.ini";
        sf::PatchOperation op;
        op.section  = "Video";
        op.key      = "Width";
        op.iniValue = "{WIDTH}";
        rule.operations.push_back(op);
        prof.configPatches.push_back(rule);
    }

    const fs::path instRoot = base / L"Instances";
    sf::InstanceWorkspace ws1, ws2;
    std::string err;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(gameDir, exe, prof, instRoot, 0, ws1, &err),
             "MC: workspace do Player1 montado: " + err);
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(gameDir, exe, prof, instRoot, 1, ws2, &err),
             "MC: workspace do Player2 montado: " + err);

    // 1. Pasta Saves vira diretório real com arquivos COPIADOS; HeavyAssets continua junção
    SF_CHECK(mc_is_real_dir(ws1.gameLinkDir / L"Saves") && mc_is_real_dir(ws2.gameLinkDir / L"Saves"),
             "MC: Saves e diretorio real (nao juncao) nos dois jogadores");
    SF_CHECK(mc_link_count(ws1.gameLinkDir / L"Saves" / L"slot1.sav") == 1 &&
                 mc_link_count(ws1.gameLinkDir / L"Saves" / L"Sub" / L"deep.sav") == 1,
             "MC: arquivos de Saves (inclusive subpastas) sao copias, nao hardlinks");
    SF_CHECK(mc_is_reparse(ws1.gameLinkDir / L"HeavyAssets"), "MC: HeavyAssets continua juncao (sem copiar assets pesados)");
    SF_CHECK(mc_is_real_dir(ws1.gameLinkDir / L"Content") && mc_is_reparse(ws1.gameLinkDir / L"Content" / L"Paks") &&
                 mc_is_real_dir(ws1.gameLinkDir / L"Content" / L"Saved"),
             "MC: Content/Saved profundo isolado; Content/Paks continua juncao");
    SF_CHECK(ws1.saveDirsIsolated >= 2, "MC: contador de pastas de save isoladas");

    mc_write(ws1.gameLinkDir / L"Saves" / L"slot1.sav", "P1_PROGRESS");
    mc_write(ws1.gameLinkDir / L"Content" / L"Saved" / L"SaveGames" / L"world.dat", "P1_WORLD");
    SF_CHECK(mc_read_all(ws2.gameLinkDir / L"Saves" / L"slot1.sav") == "SAVE_ORIGINAL",
             "MC: save do Player1 NAO aparece no Player2");
    SF_CHECK(mc_read_all(gameDir / L"Saves" / L"slot1.sav") == "SAVE_ORIGINAL" &&
                 mc_read_all(gameDir / L"Content" / L"Saved" / L"SaveGames" / L"world.dat") == "WORLD_ORIGINAL",
             "MC: save do Player1 NAO altera a instalacao original");

    // 2. copy_dirs: todo descendente é diretório real e todo arquivo é cópia
    SF_CHECK(mc_is_real_dir(ws1.gameLinkDir / L"Mods") && mc_is_real_dir(ws1.gameLinkDir / L"Mods" / L"Sub") &&
                 mc_link_count(ws1.gameLinkDir / L"Mods" / L"Sub" / L"mod.txt") == 1,
             "MC: copy_dirs cria diretorios reais e copia os arquivos (sem juncao/hardlink)");
    mc_write(ws1.gameLinkDir / L"Mods" / L"Sub" / L"mod.txt", "P1_MOD");
    SF_CHECK(mc_read_all(gameDir / L"Mods" / L"Sub" / L"mod.txt") == "MOD_ORIGINAL" &&
                 mc_read_all(ws2.gameLinkDir / L"Mods" / L"Sub" / L"mod.txt") == "MOD_ORIGINAL",
             "MC: alterar copy_dir do Player1 nao muda original nem Player2");

    // 6. Alvo instance_file vira cópia própria mesmo dentro de uma pasta que seria junção
    SF_CHECK(mc_is_real_dir(ws1.gameLinkDir / L"Data") && mc_link_count(ws1.gameLinkDir / L"Data" / L"game.ini") == 1 &&
                 mc_is_reparse(ws1.gameLinkDir / L"Data" / L"Deep"),
             "MC: alvo instance_file (Data/game.ini) e copia propria; Data/Deep continua juncao");
    {
        sf::BackupJournal pj(base / L"PatchJournal");
        pj.init_session("mc_patch");
        sf::PatchScopeDirs dirs{ws1.gameLinkDir, ws1.appDataDir, ws1.localAppDataDir, ws1.localAppDataLowDir,
                                ws1.documentsDir, false};
        sf::TemplateVars tv;
        tv.width = 1280;
        std::string perr;
        SF_CHECK(sf::ConfigPatcher::apply_profile_patches(prof, dirs, tv, pj, &perr), "MC: patch instance_file aplicado: " + perr);
        SF_CHECK(mc_read_all(ws1.gameLinkDir / L"Data" / L"game.ini").find("Width=1280") != std::string::npos &&
                     mc_read_all(gameDir / L"Data" / L"game.ini").find("Width=1920") != std::string::npos,
                 "MC: patch instance_file mudou so a copia do jogador (original intacto)");
        // Alvo dentro de junção: o patch é recusado em vez de alterar a instalação real
        sf::GameProfile badProf = prof;
        badProf.configPatches[0].target = "HeavyAssets/evil.ini";
        perr.clear();
        SF_CHECK(!sf::ConfigPatcher::apply_profile_patches(badProf, dirs, tv, pj, &perr) &&
                     !fs::exists(gameDir / L"HeavyAssets" / L"evil.ini"),
                 "MC: patch instance_file dentro de juncao e recusado (nada gravado na instalacao real)");
        pj.restore_all();
    }

    // 3. Save gravado na pasta do jogo sobrevive entre sessões (keepPlayerSaves=true)
    mc_write(ws1.gameLinkDir / L"progress.dat", "P1_ROOT_SAVE");
    SF_CHECK(sf::WorkspaceBuilder::cleanup_workspace(ws1, true, &err), "MC: limpeza do Player1 mantendo saves");
    SF_CHECK(!fs::exists(ws1.gameLinkDir), "MC: pasta game\\ do Player1 removida");
    const fs::path overlay = sf::WorkspaceBuilder::game_overlay_dir(ws1);
    SF_CHECK(fs::exists(overlay / L"progress.dat") && fs::exists(overlay / L"Saves" / L"slot1.sav") &&
                 fs::exists(overlay / L"Content" / L"Saved" / L"SaveGames" / L"world.dat"),
             "MC: saves gravados em game\\ preservados em _profile\\game_overlay");
    SF_CHECK(!fs::exists(overlay / L"FakeGame.exe") && !fs::exists(overlay / L"HeavyAssets") &&
                 !fs::exists(overlay / L"Saves" / L"Sub" / L"deep.sav"),
             "MC: overlay ignora hardlinks, juncoes e arquivos iguais ao original");
    SF_CHECK(fs::exists(gameDir / L"FakeGame.exe") && fs::exists(gameDir / L"HeavyAssets" / L"big.pak") &&
                 !fs::exists(gameDir / L"progress.dat"),
             "MC: limpeza nao tocou na instalacao real");

    sf::InstanceWorkspace ws1b;
    SF_CHECK(sf::WorkspaceBuilder::build_instance_workspace(gameDir, exe, prof, instRoot, 0, ws1b, &err),
             "MC: nova sessao do Player1 montada: " + err);
    SF_CHECK(mc_read_all(ws1b.gameLinkDir / L"progress.dat") == "P1_ROOT_SAVE" &&
                 mc_read_all(ws1b.gameLinkDir / L"Saves" / L"slot1.sav") == "P1_PROGRESS" &&
                 mc_read_all(ws1b.gameLinkDir / L"Content" / L"Saved" / L"SaveGames" / L"world.dat") == "P1_WORLD",
             "MC: saves da pasta do jogo reaplicados na sessao seguinte");
    SF_CHECK(ws1b.overlayFilesRestored >= 3 && mc_link_count(ws1b.gameLinkDir / L"progress.dat") == 1,
             "MC: arquivos do overlay voltam como copias proprias");
    SF_CHECK(mc_read_all(gameDir / L"Saves" / L"slot1.sav") == "SAVE_ORIGINAL" && !fs::exists(gameDir / L"progress.dat"),
             "MC: reaplicar o overlay nao alterou a instalacao original");
    SF_CHECK(mc_read_all(ws2.gameLinkDir / L"Saves" / L"slot1.sav") == "SAVE_ORIGINAL",
             "MC: overlay do Player1 nao vaza para o Player2");
    sf::WorkspaceBuilder::cleanup_workspace(ws1b, false, &err);
    sf::WorkspaceBuilder::cleanup_workspace(ws2, false, &err);
    SF_CHECK(fs::exists(gameDir / L"Saves" / L"slot1.sav") && fs::exists(gameDir / L"Content" / L"Paks" / L"pak0.pak"),
             "MC: limpeza total preservou a instalacao real");

    // Estimativa (mesmo volume, NTFS): só saves/configs são copiados
    {
        sf::WorkspacePlan plan;
        std::string perr;
        SF_CHECK(sf::WorkspaceBuilder::estimate_workspace(gameDir, exe, prof, instRoot / L"mc_fake_game" / L"Player1", plan, &perr) &&
                     plan.linksSupported && plan.sameVolume && plan.bytesToCopy > 0 && plan.bytesToCopy < 4096,
                 "MC: estimativa do workspace no mesmo volume NTFS copia so poucos bytes: " + perr);
    }

    // 16. Apagar hardlink somente-leitura não muda os atributos do arquivo original
    {
        const fs::path roOrig = base / L"ro_original.dat";
        const fs::path roLink = base / L"ro_link_dir" / L"ro_link.dat";
        mc_write(roOrig, "RO");
        fs::create_directories(roLink.parent_path(), ec);
        SetFileAttributesW(roOrig.c_str(), FILE_ATTRIBUTE_READONLY);
        const bool linked = CreateHardLinkW(roLink.c_str(), roOrig.c_str(), nullptr) != FALSE;
        SF_CHECK(linked && sf::WorkspaceBuilder::safe_remove_tree(roLink.parent_path()), "MC: hardlink somente-leitura removido");
        const DWORD a = GetFileAttributesW(roOrig.c_str());
        SF_CHECK(fs::exists(roOrig) && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY),
                 "MC: arquivo original continua existindo e somente-leitura");
        SetFileAttributesW(roOrig.c_str(), FILE_ATTRIBUTE_NORMAL);
    }

    // 14. IDs estáveis e higienização da raiz das instâncias
    {
        const fs::path jpDir1 = base / L"Lib1" / L"\u30B2\u30FC\u30E0";
        const fs::path jpDir2 = base / L"Lib2" / L"\u30B2\u30FC\u30E0";
        const fs::path jpExe1 = jpDir1 / L"\u30B2\u30FC\u30E0.exe";
        const fs::path jpExe2 = jpDir2 / L"\u30B2\u30FC\u30E0.exe";
        write_minimal_pe_exe(jpExe1, true);
        write_minimal_pe_exe(jpExe2, true);
        const auto e1a = sf::GameLibrary::build_entry_from_exe(jpExe1);
        const auto e1b = sf::GameLibrary::build_entry_from_exe(jpExe1);
        const auto e2  = sf::GameLibrary::build_entry_from_exe(jpExe2);
        SF_CHECK(e1a.id == e1b.id && e1a.id != "custom_game" && e1a.id.rfind("custom_game_", 0) == 0,
                 "MC: exe com nome nao-ASCII tem ID estavel com hash do caminho (" + e1a.id + ")");
        SF_CHECK(e1a.id != e2.id, "MC: dois exes nao-ASCII iguais em pastas diferentes nao colidem");
        write_minimal_pe_exe(base / L"Lib1" / L"Ascii Game" / L"AsciiGame.exe", true);
        const auto ea = sf::GameLibrary::build_entry_from_exe(base / L"Lib1" / L"Ascii Game" / L"AsciiGame.exe");
        SF_CHECK(ea.id == "custom_asciigame", "MC: ID de nome ASCII continua igual ao antigo (compatibilidade)");

        const fs::path instBase = base / L"SafeRoot";
        const fs::path r1 = sf::WorkspaceBuilder::resolve_instance_root(gameDir, instBase, "../../evil", 0);
        const fs::path r2 = sf::WorkspaceBuilder::resolve_instance_root(gameDir, instBase, "C:\\Windows", 0);
        const fs::path r3 = sf::WorkspaceBuilder::resolve_instance_root(gameDir, instBase, "..", 1);
        auto inside = [&](const fs::path& p) {
            const std::wstring pl = sf::to_lower_wide(fs::weakly_canonical(p).wstring());
            const std::wstring bl = sf::to_lower_wide(fs::weakly_canonical(instBase).wstring()) + L"\\";
            return pl.rfind(bl, 0) == 0 && p.parent_path().parent_path() == instBase;
        };
        SF_CHECK(inside(r1) && inside(r2) && inside(r3), "MC: id malicioso (.., :, barras) fica contido na raiz das instancias");
        SF_CHECK(sf::WorkspaceBuilder::sanitize_instance_id("sons_of_the_forest") == "sons_of_the_forest" &&
                     sf::WorkspaceBuilder::sanitize_instance_id("custom_game_2") == "custom_game_2" &&
                     sf::WorkspaceBuilder::sanitize_instance_id("con") == "_con",
                 "MC: IDs existentes nao mudam e nomes reservados sao protegidos");
    }

    // 14b. Migração única dos IDs antigos: pasta da instância, perfil do usuário e lista de ocultos seguem o ID novo
    {
        const fs::path mig      = base / L"IdMig";
        const fs::path appData  = mig / L"appdata";
        const fs::path instRoot = mig / L"Instancias";
        const fs::path settingsPath = appData / L"settings.json";
        // Nome não-ASCII (antes: custom_jogo_a_o_sfmig) e dois exes ASCII iguais (antes: custom_sfmigdup e _2)
        const fs::path jpExe  = mig / L"Jogos" / L"Jogo Ação SfMig" / L"Jogo Ação SfMig.exe";
        const fs::path dupA   = mig / L"Jogos" / L"A" / L"SfMigDup.exe";
        const fs::path dupB   = mig / L"Jogos" / L"B" / L"SfMigDup.exe";
        write_minimal_pe_exe(jpExe, true);
        write_minimal_pe_exe(dupA, true);
        write_minimal_pe_exe(dupB, true);
        const std::string jpLegacy  = "custom_jogo_a_o_sfmig";
        const std::string dupLegacy = "custom_sfmigdup_2";
        mc_write(instRoot / sf::utf8_to_wide(jpLegacy) / L"Player1" / L"_profile" / L"save.dat", "JP");
        mc_write(instRoot / sf::utf8_to_wide(dupLegacy) / L"Player1" / L"_profile" / L"save.dat", "B");
        mc_write(instRoot / L"custom_sfmigdup" / L"Player1" / L"_profile" / L"save.dat", "A");
        mc_write(appData / L"profiles" / sf::utf8_to_wide(dupLegacy + ".json"),
                 "{\"id\":\"" + dupLegacy + "\",\"name\":\"SfMigDup\",\"executable_name\":\"SfMigDup.exe\"}");
        mc_write(settingsPath, "{\"hidden_game_ids\":[\"" + dupLegacy + "\"]}");

        sf::GameLibrary lib;
        sf::AppSettings st;
        lib.load_settings(settingsPath, st);
        st.autoScanExternalGames = false;
        st.customInstanceRoot    = instRoot;
        st.manualExecutables     = {jpExe, dupA, dupB};
        const auto games = lib.scan_all_games(st, mig / L"cache.json", true);

        std::string jpNew, dupANew;
        bool dupBVisible = false;
        for (const auto& g : games) {
            if (g.executablePath == jpExe) jpNew = g.id;
            if (g.executablePath == dupA) dupANew = g.id;
            if (g.executablePath == dupB) dupBVisible = true;
        }
        std::string dupNew;
        try {
            const auto j = nlohmann::json::parse(mc_read_all(appData / L"id_migration.json"));
            for (const auto& e : j["entries"]) {
                if (e.value("legacy_id", "") == dupLegacy && e.value("done", false)) dupNew = e.value("new_id", "");
            }
        } catch (...) {
        }
        SF_CHECK(!jpNew.empty() && jpNew != jpLegacy && dupANew == "custom_sfmigdup" && !dupNew.empty() &&
                     dupNew != dupLegacy,
                 "MC: migracao calcula o ID antigo (slug/_2) e registra antigo->novo (" + dupLegacy + " -> " + dupNew + ")");
        SF_CHECK(mc_read_all(instRoot / sf::utf8_to_wide(jpNew) / L"Player1" / L"_profile" / L"save.dat") == "JP" &&
                     !fs::exists(instRoot / sf::utf8_to_wide(jpLegacy)) &&
                     mc_read_all(instRoot / sf::utf8_to_wide(dupNew) / L"Player1" / L"_profile" / L"save.dat") == "B" &&
                     !fs::exists(instRoot / sf::utf8_to_wide(dupLegacy)) &&
                     mc_read_all(instRoot / L"custom_sfmigdup" / L"Player1" / L"_profile" / L"save.dat") == "A",
                 "MC: pastas de instancia com ID antigo foram renomeadas para o ID novo sem perder saves");
        SF_CHECK(sf::WorkspaceBuilder::resolve_instance_root(jpExe.parent_path(), instRoot, dupLegacy, 0) ==
                     instRoot / sf::utf8_to_wide(dupNew) / L"Player1",
                 "MC: perfil ainda com o ID antigo em memoria e redirecionado para a pasta nova");
        bool profileOk = false;
        try {
            const auto pj = nlohmann::json::parse(mc_read_all(appData / L"profiles" / sf::utf8_to_wide(dupNew + ".json")));
            profileOk = pj.value("id", "") == dupNew && pj.value("name", "") == "SfMigDup";
        } catch (...) {
        }
        SF_CHECK(profileOk && !fs::exists(appData / L"profiles" / sf::utf8_to_wide(dupLegacy + ".json")),
                 "MC: perfil do usuario salvo pelo ID antigo passou para o ID novo");
        sf::AppSettings st2;
        sf::GameLibrary lib2;
        lib2.load_settings(settingsPath, st2);
        const bool hiddenMigrated =
            std::find(st2.hiddenGameIds.begin(), st2.hiddenGameIds.end(), dupNew) != st2.hiddenGameIds.end() &&
            std::find(st2.hiddenGameIds.begin(), st2.hiddenGameIds.end(), dupLegacy) == st2.hiddenGameIds.end();
        SF_CHECK(!dupBVisible && hiddenMigrated, "MC: jogo oculto pelo ID antigo continua oculto e a lista usa o ID novo");

        // Única: uma pasta com o ID antigo que reapareça depois não é movida de novo nem sobrescreve a migrada
        mc_write(instRoot / sf::utf8_to_wide(dupLegacy) / L"Player1" / L"_profile" / L"save.dat", "C");
        st2.autoScanExternalGames = false;
        st2.customInstanceRoot    = instRoot;
        st2.manualExecutables     = {jpExe, dupA, dupB};
        (void)lib2.scan_all_games(st2, mig / L"cache.json", false);
        SF_CHECK(mc_read_all(instRoot / sf::utf8_to_wide(dupLegacy) / L"Player1" / L"_profile" / L"save.dat") == "C" &&
                     mc_read_all(instRoot / sf::utf8_to_wide(dupNew) / L"Player1" / L"_profile" / L"save.dat") == "B",
                 "MC: migracao roda uma vez so (segunda varredura nao mexe em nada)");
    }

    // 8. Journal restaura mesmo sem journal.json (e com journal.json corrompido)
    {
        const fs::path hostFile = base / L"host_cfg.txt";
        mc_write(hostFile, "HOST_ORIGINAL");
        sf::BackupJournal j(base / L"JournalNoFile");
        j.init_session("mc_nofile");
        SF_CHECK(j.record_file(hostFile), "MC: backup do arquivo do host registrado");
        mc_write(hostFile, "HOST_PATCHED");
        const fs::path jf = base / L"JournalNoFile" / L"journal_mc_nofile" / L"journal.json";
        SF_CHECK(fs::exists(jf), "MC: journal.json gravado em disco");
        fs::remove(jf, ec);
        SF_CHECK(j.restore_all() && mc_read_all(hostFile) == "HOST_ORIGINAL",
                 "MC: restore_all usa as entradas em memoria quando journal.json sumiu");

        sf::BackupJournal j2(base / L"JournalCorrupt");
        j2.init_session("mc_corrupt");
        j2.record_file(hostFile);
        mc_write(hostFile, "HOST_PATCHED_2");
        mc_write(base / L"JournalCorrupt" / L"journal_mc_corrupt" / L"journal.json", "{ corrompido");
        SF_CHECK(j2.restore_all() && mc_read_all(hostFile) == "HOST_ORIGINAL",
                 "MC: restore_all restaura com journal.json corrompido");

        // Journal corrompido de um crash anterior: nunca apaga os .bak sem restaurar
        const fs::path orphanDir = base / L"JournalOrphan" / L"journal_old";
        mc_write(orphanDir / L"journal.json", "{ lixo");
        mc_write(orphanDir / L"file_0.bak", "BACKUP_DATA");
        sf::BackupJournal::recover_pending_journals(base / L"JournalOrphan");
        SF_CHECK(fs::exists(orphanDir / L"file_0.bak"), "MC: journal corrompido mantem os .bak em disco");
    }

    // 7. Patches paralelos no MESMO arquivo: tmp único + mutex por caminho (nenhuma chave se perde)
    {
        const fs::path shared = base / L"parallel" / L"shared.json";
        std::vector<std::thread> th;
        std::atomic<int> okCount{0};
        for (int i = 0; i < 8; ++i) {
            th.emplace_back([&, i]() {
                sf::PatchOperation op;
                op.path  = "players.p" + std::to_string(i);
                op.value = i;
                sf::TemplateVars tv;
                if (sf::ConfigPatcher::patch_json_file(shared, {op}, tv)) okCount++;
            });
        }
        for (auto& t : th) t.join();
        bool allKeys = false;
        try {
            const auto jj = nlohmann::json::parse(mc_read_all(shared));
            allKeys = true;
            for (int i = 0; i < 8; ++i) {
                if (!jj["players"].contains("p" + std::to_string(i))) allKeys = false;
            }
        } catch (...) {
            allKeys = false;
        }
        bool leftovers = false;
        for (const auto& e : fs::directory_iterator(shared.parent_path(), ec)) {
            if (e.path().wstring().find(L".sf_tmp") != std::wstring::npos) leftovers = true;
        }
        SF_CHECK(okCount.load() == 8 && allKeys && !leftovers,
                 "MC: 8 patches paralelos no mesmo JSON sem perder chaves nem deixar .sf_tmp");
    }

    // 15. Perfil gravado de forma atômica com os campos novos
    {
        sf::GameProfile p;
        p.id = "mc_roundtrip";
        p.allowWithoutHook = true;
        p.closeGraceMs = 4321;
        p.workspace.autoIsolateSaveDirs = false;
        const fs::path pp = base / L"profiles" / L"mc_roundtrip.json";
        SF_CHECK(sf::ProfileManager::save_profile_file(pp, p), "MC: perfil salvo");
        sf::GameProfile back;
        SF_CHECK(sf::ProfileManager::load_profile_file(pp, back) && back.allowWithoutHook && back.closeGraceMs == 4321 &&
                     !back.workspace.autoIsolateSaveDirs,
                 "MC: allow_without_hook, close_grace_ms e auto_isolate_save_dirs sobrevivem ao salvar/carregar");
        size_t files = 0;
        for (const auto& e : fs::directory_iterator(pp.parent_path(), ec)) {
            (void)e;
            ++files;
        }
        SF_CHECK(files == 1, "MC: gravacao atomica nao deixa arquivo .tmp para tras");
    }

    // 4. Sem hook (jogo x86) com 2 jogadores: preflight bloqueia e a sessão é recusada com mensagem em português
    {
        const fs::path x86Dir = base / L"OldGame32";
        const fs::path x86Exe = x86Dir / L"Old32.exe";
        write_minimal_pe_exe(x86Exe, false);
        sf::GameEntry g;
        g.id             = "mc_old32";
        g.name           = "Old 32";
        g.installDir     = x86Dir;
        g.executablePath = x86Exe;
        sf::GameProfile p32;
        p32.id            = "mc_old32";
        p32.checkFirewall = false;
        sf::AppSettings set;
        // Pasta só com a hook64: o build com GCC i686 põe a splitforge_hook32.dll ao lado dos testes
        const fs::path semHook32 = base / L"SoHook64";
        fs::create_directories(semHook32);
        std::error_code cpEc;
        fs::copy_file(get_exe_dir() / L"splitforge_hook64.dll", semHook32 / L"splitforge_hook64.dll",
                      fs::copy_options::overwrite_existing, cpEc);
        const fs::path hookDll = semHook32 / L"splitforge_hook64.dll";
        const auto rep2 = sf::PreflightChecker::run_checks(g, p32, set, hookDll, 2, false);
        const auto rep1 = sf::PreflightChecker::run_checks(g, p32, set, hookDll, 1, false);
        SF_CHECK(rep2.hasBlockers() && !rep1.hasBlockers(), "MC: preflight bloqueia jogo x86 com 2 jogadores (1 jogador ok)");
        bool claimsIsolation = false;
        for (const auto& it : rep1.items) {
            if (it.detail.find("isolation still work") != std::string::npos) claimsIsolation = true;
        }
        SF_CHECK(!claimsIsolation, "MC: preflight nao diz mais que o isolamento funciona sem hook");
        auto p32allow = p32;
        p32allow.allowWithoutHook = true;
        SF_CHECK(!sf::PreflightChecker::run_checks(g, p32allow, set, hookDll, 2, false).hasBlockers(),
                 "MC: allow_without_hook libera o preflight");

        std::vector<sf::PlayerSlotConfig> slots(2);
        slots[0].playerIndex = 0;
        slots[0].nickname    = "P1";
        slots[0].targetRect  = {0, 0, 640, 480};
        slots[1].playerIndex = 1;
        slots[1].nickname    = "P2";
        slots[1].targetRect  = {640, 0, 640, 480};
        sf::SessionManager sm;
        std::string serr;
        const bool started = sm.start_session(g, p32, set, slots, {}, false, hookDll, nullptr, &serr);
        SF_CHECK(!started && !sm.is_running() && serr.find("allow_without_hook") != std::string::npos &&
                     serr.find("Sessao cancelada") != std::string::npos,
                 "MC: sessao com 2 jogadores sem hook e recusada com mensagem clara");
    }

    // Controles por Bluetooth (PS4/PS5, Switch Pro, BLE) são reconhecidos pelo caminho do dispositivo
    {
        using sf::DeviceManager;
        SF_CHECK(DeviceManager::is_bluetooth_hid_path(
                     L"hid#{00001124-0000-1000-8000-00805f9b34fb}_vid&0002054c_pid&09cc#8&2a1b3c4d&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"),
                 "MC: DualShock 4 por Bluetooth clássico é reconhecido como Bluetooth");
        SF_CHECK(DeviceManager::is_bluetooth_hid_path(
                     L"hid#{00001812-0000-1000-8000-00805f9b34fb}&dev&vid_045e&pid_0b13&rev_0509#9&1&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"),
                 "MC: controle Bluetooth LE (HID-over-GATT) é reconhecido como Bluetooth");
        SF_CHECK(!DeviceManager::is_bluetooth_hid_path(
                     L"hid#vid_054c&pid_09cc&mi_03#7&1a2b3c&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"),
                 "MC: o mesmo controle no cabo USB não é marcado como Bluetooth");
    }
}
