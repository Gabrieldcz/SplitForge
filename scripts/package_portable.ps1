param(
    [string]$BuildDir = (Join-Path $PSScriptRoot '..\build'),
    [string]$OutDir   = (Join-Path $PSScriptRoot '..\dist\SplitForge'),
    [switch]$CreateZip,
    [switch]$NoDesktopCopy
)

$ErrorActionPreference = 'Stop'

$BuildDir = (Resolve-Path $BuildDir).Path
$OutDir   = [System.IO.Path]::GetFullPath($OutDir)

Write-Host "Packaging SplitForge portable distribution..."
Write-Host "  Source build: $BuildDir"
Write-Host "  Destination : $OutDir"

$requiredFiles = @(
    'SplitForge.exe',
    'splitforge_hook64.dll',
    'runtime\steam\steamclient64.dll',
    'runtime\steam\steamclient.dll',
    'runtime\steam\THIRD_PARTY_LICENSES.txt'
)
foreach ($rel in $requiredFiles) {
    $src = Join-Path $BuildDir $rel
    if (-not (Test-Path $src)) {
        throw "Required build artifact missing: $src"
    }
}

if (Test-Path $OutDir) {
    Remove-Item -Recurse -Force $OutDir
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Copy-Item -Force (Join-Path $BuildDir 'SplitForge.exe')        (Join-Path $OutDir 'SplitForge.exe')
Copy-Item -Force (Join-Path $BuildDir 'splitforge_hook64.dll') (Join-Path $OutDir 'splitforge_hook64.dll')
# DLL de hook de 32 bits (jogos antigos x86): só existe quando o build achou um GCC i686
$hook32 = Join-Path $BuildDir 'splitforge_hook32.dll'
if (Test-Path $hook32) {
    Copy-Item -Force $hook32 (Join-Path $OutDir 'splitforge_hook32.dll')
    Write-Host "  + splitforge_hook32.dll (jogos de 32 bits)"
} else {
    Write-Warning "splitforge_hook32.dll ausente: jogos de 32 bits ficam sem isolamento neste pacote"
}
Copy-Item -Recurse -Force (Join-Path $BuildDir 'runtime')      (Join-Path $OutDir 'runtime')
Copy-Item -Recurse -Force (Join-Path $BuildDir 'profiles')     (Join-Path $OutDir 'profiles')
Copy-Item -Recurse -Force (Join-Path $BuildDir 'assets')       (Join-Path $OutDir 'assets')

$readme = @"
SplitForge — Tela Dividida & Multiplayer Local/Remoto Portatil (Windows 10/11 x64)
===================================================================================

COMO USAR EM QUALQUER PC (ZERO INSTALACAO):
1. Extraia esta pasta 'SplitForge' inteira para qualquer lugar do PC e abra SplitForge.exe.
2. Nao precisa instalar Nucleus, Goldberg, Radmin nem ZeroTier para jogar local ou com amigos remotos.
3. Escolha um jogo detectado na biblioteca (ou clique em '+ Jogo' para qualquer executavel).
4. Selecione de 1P a 6P por monitor (ate 12P em 2+ monitores), escolha o layout de cada monitor e clique em 'Jogar em Tela Dividida'.

MODO MULTI-MONITOR E ATE 6 JOGADORES POR TELA:
- 1 Monitor : 1P ate 6P com layouts selecionaveis (Lado a Lado, Cima/Baixo, 1+2, 3 Colunas, Grade 2x2, 1+3, 2+3, 3+2, 1+Grade, Grade 3x2, Grade 2x3 e Custom).
- 2+ Monitores : atribua cada jogador livremente ao Monitor 1, Monitor 2, etc. (1+1, 1+2, 2+1, 2+2, 2+3, 3+3, ou ate 6+6 = 12P), escolhendo um layout independente para cada monitor.
- Controles 1..4 usam XInput + HID isolados; jogadores 5..12 suportam controles HID/DirectInput extras (DualSense, DS4, Switch Pro, 8BitDo DInput, USB generico) ou Teclado e Mouse sem vazamento entre telas.

ATALHOS GLOBAIS DURANTE A SESSAO:
- Ctrl+Home : Liberar ou travar Teclado e Mouse (clique na tela desejada para digitar codigos/chat).
- Ctrl+Down : Minimizar ou restaurar todas as telas do jogo de uma vez.
- Ctrl+M    : Alternar entre 16:9 Sem Cortes e Preencher Slot.
- Ctrl+R    : Reposicionar todas as telas e reativar foco.
- Ctrl+T    : Ocultar/mostrar a barra de tarefas.
- Ctrl+Q    : Encerrar todas as instancias e restaurar backups.

JOGAR COM AMIGOS EM OUTRO ESTADO (SEM RADMIN, SEM ZEROTIER, SEM SERVIDOR PAGO):
1. No PC Host, abra a aba 'Amigos Remotos' e clique em 'Hospedar Servidor Direto no Meu PC (Sem VPN)'.
2. Clique em 'Copiar Convite Direto (SF2)' e envie o codigo para o seu amigo.
3. No PC do amigo, abra 'Amigos Remotos', cole o codigo SF2 e clique em 'Conectar Direto (Sem VPN)'.
4. Se o roteador/CGNAT bloquear entrada direta, o amigo clica em 'Copiar Codigo de Retorno (SFP)' e envia ao Host para Hole Punch simultaneo.
5. Depois basta abrir o jogo normalmente no SplitForge (Steam LAN, Photon e LAN direta passam criptografados pelo tunel).

JOGOS ANTIGOS (32 BITS, DIRECTX 8/9, DIRECTINPUT):
- Jogos de 32 bits usam a splitforge_hook32.dll (deixe-a ao lado do SplitForge.exe).
- Jogos Direct3D 8 e 9 que pedem tela cheia exclusiva abrem em janela automaticamente.
- Controles do DirectInput 7 e 8 sao separados por jogador, como no XInput.
- Jogos DirectDraw (anos 90): coloque um conversor para janela (ex.: cnc-ddraw) na pasta do jogo; o pre-teste avisa.

Licencas de terceiros: veja runtime\steam\THIRD_PARTY_LICENSES.txt.
"@
[System.IO.File]::WriteAllText((Join-Path $OutDir 'LEIA-ME.txt'), $readme, [System.Text.UTF8Encoding]::new($false))

if ($CreateZip) {
    $zipPath = Join-Path (Split-Path $OutDir -Parent) 'SplitForge_Portable_x64.zip'
    if (Test-Path $zipPath) { Remove-Item -Force $zipPath }
    Compress-Archive -Path $OutDir -DestinationPath $zipPath -CompressionLevel Optimal
    $zipSizeMb = [math]::Round((Get-Item $zipPath).Length / 1MB, 2)
    $zipHash   = (Get-FileHash -Algorithm SHA256 $zipPath).Hash
    Write-Host "  Portable ZIP: $zipPath ($zipSizeMb MB, SHA256=$zipHash)"

    if (-not $NoDesktopCopy) {
        $desktopDir = [Environment]::GetFolderPath('Desktop')
        if ($desktopDir -and (Test-Path $desktopDir)) {
            $desktopZip = Join-Path $desktopDir 'SplitForge_Portable_x64.zip'
            Copy-Item -Force $zipPath $desktopZip
            Write-Host "  Desktop ZIP : $desktopZip ($zipSizeMb MB — atualizado para envio aos amigos)"
        }
    }
}

Write-Host "Portable package ready at: $OutDir"
Get-ChildItem $OutDir -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($OutDir.Length + 1)
    Write-Host ("  {0,-44} {1,10:N0} bytes" -f $rel, $_.Length)
}
