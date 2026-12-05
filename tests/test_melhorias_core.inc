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
        const fs::path hookDll = get_exe_dir() / L"splitforge_hook64.dll";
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
}
