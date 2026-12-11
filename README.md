# SplitForge

Tela dividida local para jogos de PC no **Windows 11 (64 bits)**, tanto da **Steam quanto fora dela**. Cada jogador tem o seu controle, o seu áudio e os seus saves, como se cada um estivesse no próprio PC. Feito em C++20 (Win32 + Direct3D 11 + Dear ImGui + DLL própria com MinHook).

## Download

Baixe a versão portátil em **[Releases](../../releases)**, extraia e abra o `SplitForge.exe`.

## Como funciona

- **`SplitForge.exe`**: o programa principal, nativo (Win32 + Direct3D 11 + Dear ImGui). Usa de 15 a 25 MB de RAM parado, não usa Electron/WebView2 e não muda nenhuma configuração global do Windows.
- **`splitforge_hook64.dll`**: DLL injetada em cada cópia do jogo, iniciada em duas etapas fora do Loader Lock do Windows enquanto a thread principal do jogo está pausada. Ela nunca é descarregada com os hooks ativos, o que evita travamentos `0xC0000005` ao fechar. Faz o seguinte:
  - **Controle separado por jogador**: intercepta `xinput1_4.dll`, `xinput1_3.dll` e `xinput9_1_0.dll` (inclusive o ordinal 100 `XInputGetStateEx` e carregamentos dinâmicos por `LoadLibraryExW`), e cada cópia do jogo vê só o controle do seu jogador, como se fosse o controle 1.
  - **Foco falso e janela presa**: mantém ativas as janelas sem foco (`GetForegroundWindow`, `GetActiveWindow`, `GetFocus`, filtra `WM_ACTIVATE`/`WM_KILLFOCUS`), limita o `ClipCursor` e impede que um jogo tome a tela cheia exclusiva.
  - **Save e configurações por jogador**: redireciona `SHGetKnownFolderPath` (`LocalAppDataLow`, `LocalAppData`, `RoamingAppData`, `Documents`) e `SHGetFolderPathW/A` para a pasta `_profile` de cada jogador.
  - **Áudio por jogador** (opcional): hook WASAPI COM (`IMMDeviceEnumerator::GetDefaultAudioEndpoint`) que manda o som de cada cópia para o dispositivo de saída escolhido, sem mudar o padrão do Windows.
  - **Jogos antigos**: troca a tela cheia exclusiva do Direct3D 9 e 8 por janela (`Direct3DCreate9/9Ex/8`, `CreateDevice`, `Reset`) e filtra os controles também no DirectInput 7 (`dinput.dll`) e nas versões ANSI do DirectInput 8.
  - **Diagnóstico de travamentos**: `SetUnhandledExceptionFilter` grava a pilha de chamadas (`StackWalk64`) e minidumps `.dmp` em `%LOCALAPPDATA%\SplitForge\logs\`.
- **`splitforge_hook32.dll`**: a mesma DLL compilada em 32 bits, para jogos de 32 bits (quase todos os anteriores a 2012). O SplitForge (64 bits) a carrega no jogo pelo `LdrLoadDll` do ntdll de 32 bits, com o jogo ainda pausado. Só é gerada quando o build encontra um GCC i686 (veja abaixo); sem ela, jogos de 32 bits rodam sem isolamento e o pré-teste avisa.
- **Engines reconhecidas**: Unity (inclusive as antigas, sem `UnityPlayer.dll`), Unreal (inclusive Unreal 3), Source, Source 2, GoldSrc, id Tech 3 (Quake 3, Call of Duty 1/2/4), Godot, NW.js (RPG Maker MV/MZ), GameMaker, XNA/FNA/MonoGame, Ren'Py e CryEngine. Cada uma abre já em janela no tamanho do jogador quando a engine aceita argumentos para isso. Jogos DirectDraw são reconhecidos pelo `.exe`, e o pré-teste explica como deixá-los em janela.
- **Isolamento sem administrador**: usa junções de diretório NTFS e hardlinks no mesmo disco. Funciona sem o Modo de Desenvolvedor do Windows e sem direitos de administrador, e a limpeza nunca apaga nada dentro das junções.
- **Perfis de jogo em JSON**: ficam em `profiles/` e em `%LOCALAPPDATA%\SplitForge\profiles\`. Ajustam arquivos JSON (por caminho com pontos e listas de objetos), INI e o registro (HKCU), sempre com backup (`BackupJournal`) que desfaz tudo mesmo se o programa travar.

## Compilar (MinGW-w64 GCC + CMake + Ninja)

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Para gerar também a `splitforge_hook32.dll` (jogos de 32 bits), é preciso um MinGW-w64 i686 (por exemplo o WinLibs i686 extraído em `C:\Tools\winlibs32`). O CMake o encontra sozinho, ou passe `-DSF_I686_GXX=<caminho do i686-w64-mingw32-g++.exe>`.

## Rodar os testes

```powershell
.\build\splitforge_tests.exe
```

## Abrir o programa

```powershell
.\build\SplitForge.exe
```
