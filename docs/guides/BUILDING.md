# Building and development

Guia técnico para Windows x64. Para conhecer o aplicativo e o fluxo gráfico,
comece pelo [README](../../README.md). As instruções já utilizadas no projeto foram
preservadas aqui; requisitos mínimos de hardware e Windows limpo não foram validados.

Há uma **prévia gráfica de preparação para Windows**, que abre mesmo sem conteúdo,
mostra os conjuntos cadastrados, verifica os componentes e inicia a sessão original.
Execute os comandos abaixo no PowerShell, na raiz do repositório. Depois do build, abra
`.local/build/win-amd64/src/desktop/Debug/x360-native.exe`.
Esta é a execução pela árvore de desenvolvimento; o pacote desktop leva sua
própria cópia das fontes. O aceite completo para usuários leigos segue pendente.

- Windows 10 (1903 ou posterior)/11 x64. A execução de referência foi feita no Windows 11.
- Visual Studio 2022 Build Tools com C++, MSVC x64 e Windows SDK. Ambiente
  de referência: MSVC 14.44.35207 e SDK 10.0.26100; ferramentas fixadas: CMake 4.5.1 e Ninja 1.13.2.
- Git e acesso à rede para preparar as dependências.
- LLVM/Clang **23.1.7**, baixado e verificado pelo bootstrap em `.local/toolchains`.
  Não exige instalação global do LLVM, Python ou privilégios administrativos.

Execute no PowerShell, na raiz do repositório:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\bootstrap.ps1
scripts\devshell.cmd cmake --preset win-amd64
scripts\devshell.cmd cmake --build --preset win-amd64-debug
```

O bootstrap prepara os submódulos, a toolchain e os patches locais do SDK fixados
em [deps.lock.json](../../deps.lock.json). O script de ambiente configura MSVC e LLVM apenas
para o comando executado. Esse build produz as ferramentas e testes da plataforma;
os títulos são compilados separadamente, depois de preparar os arquivos locais.

## Onde colocar os arquivos

Conteúdo original, pacotes, fontes, saves e logs ficam em **.local/**, ignorado
pelo Git. O repositório não inclui jogos, dashboards ou módulos proprietários.
Mantenha os pacotes de origem e os registros de procedência e hashes.

### Jogos

Agrupe o conteúdo por jogo; mantenha discos e DLCs separados:

```text
.local/inputs/games/meu_jogo/
  source/       pacote original, ISO ou arquivos recebidos
  content/      pacote/demo extraído, quando presente
  disc-1/       default.xex e recursos do disco 1
  disc-2/       somente quando houver conteúdo do disco 2
  dlc/          pacotes adicionais, quando presentes
  metadata/     identidade, procedência e hashes
```

Quando o executável se chamar `default.xex`, ele deve ficar diretamente em
`content/` ou no diretório do disco correspondente. Não criar diretórios vazios.
Preserve todos os demais recursos e subdiretórios do jogo. Veja o
[layout de conteúdo e catálogo](content-layout.md).
Pacotes STFS (CON, LIVE, PIRS) podem ser extraídos com
`x360n-content extract <pacote> <destino>`. A ferramenta fica em
`.local/build/win-amd64/src/content/Debug/x360n-content.exe`.

A extração de ISO/GDFX está implementada: `x360n-content extract-disc <imagem.iso> <destino>`.
A interface gráfica também importa ISO e pacotes CON/LIVE/PIRS, conforme a auditoria E10.
Esse comando extrai a partição de jogo; não converte o título em um alvo executável.

**Copiar ou extrair arquivos não cria suporte ao jogo.** Ainda são necessários
identificação, análise, geração AOT, compilação e validação. A biblioteca gera
projetos genéricos automaticamente; perfis em `titles/` são overrides opcionais.
Consulte [Configurações por título](../../titles/README.md).

### Dashboards e módulos do sistema

O acervo usa `.local/inputs/dashboards/<versão>/<variante>/`; seu catálogo
local fica em `dashboards/metadata/organization/catalog.csv`. O perfil funcional
17559 mantém `.local/inputs/dashboards/17559/runtime/` como raiz de execução.

O [manifesto da 17559](../../titles/dash_17559/dash_17559_manifest.toml) registra os
caminhos e associações de `dash.xex`, `bootanim.xex`, `SegoeXbox-Light.xtt` e
módulos da interface. A dashboard usa rotinas XUI originais explicitamente
ligadas; o entrypoint do XAM não é executado e os serviços do SDK continuam ativos.
O uso experimental de rotinas originais para avatares está documentado em
[Sistema de avatares](../avatar-system.md).

`dashboards/resources/fonts/` é um acervo local, não um pacote global de fontes
para todas as versões. Cada versão usa exclusivamente seus recursos originais
identificados, sem fallback por nome, ordinal ou export para outra versão.
Saves e dados de usuário ficam sob
`.local/user/<perfil-de-execução>/`, conforme o manifesto.

### DLC e atualizações

DLC e addons (`00000002`) pertencem à pasta do jogo: pacote em
`source/<TitleID>/00000002/`, extração em `dlc/<nome>/` e hashes em
`metadata/dlc_<nome>.sha256`. Preserve ZIP/7z recebidos em `source/archives/`.
Uma atualização de título (`000B0000`) pode mudar o executável: verifique sua
identidade e prepare o alvo AOT correspondente, em vez de tratá-la como DLC.

O SDK procura DLC extraída em
`<user_data_root>/0000000000000000/<TitleID>/00000002/<pacote>/`.
**Esse caminho ainda não foi validado com uma DLC real.**

### Chaves locais

Nenhuma chave é versionada, embutida em patch ou distribuída no pacote. Chaves
são material do usuário: ficam em `.local/keys/` (no pacote, em
`data/environment/.local/keys/` ou no ambiente selecionado), e valores nunca
aparecem em logs, relatórios ou testes. Os dois arquivos aceitam uma chave por
linha, `<nome> <hex>`, e `#` inicia comentário. Nome desconhecido, repetido ou
com tamanho errado invalida o arquivo inteiro, para que um erro de digitação não
descarte uma chave em silêncio.

| Arquivo | Nomes e tamanho | Usado por | Sem ele |
|---|---|---|---|
| `xex-keys.txt` | `xex1-retail`, `xex1-devkit` (e `xex2-*` aceitos), 32 dígitos hex | Imagens XEX legadas (XEX1) no runtime; `x360n-content apply-patch` (`.xexp`); a preparação AOT recebe o arquivo por `X360N_XEX_KEYS` | O XEX legado não carrega e `apply-patch` para com a mensagem do formato. XEX2 não depende do arquivo. |
| `rsa-public-keys.txt` | `rsa-pub-<n>` e `xekey-0x<índice>`, 544 dígitos hex (blob de 0x110 bytes) | `XeKeysVerifyRSASignature`, `XeKeysGetKey` e `XeCryptBnQwBeSigVerify` (patch 0259) | Opcional na 17559: as assinaturas originais são reconhecidas pelo hash (patch 0264). Qualquer outra assinatura é recusada, com erro no log. |

**Como os arquivos chegam ao processo:** o supervisor passa
`--xex_keys_file` e `--xekeys_rsa_public_file` quando os arquivos existem em
`.local/keys/`. As variáveis `X360N_XEX_KEYS` e `X360N_RSA_KEYS` indicam outro
caminho e têm prioridade. Uma variável apontando para um arquivo ausente é erro
na preparação AOT; no runtime, a chave fica indisponível.

**Assinaturas originais sem chave (patch 0264):** na 17559, o XAM confere com a
chave RSA 0 o `system.manifest` e os quatro pacotes PIRS de
`systemext/Content/0000000000000000/FFFE07DF/00008000/`. As fontes XTT ele
confere com `XeKeysGetKey(0x39)`. Sem a chave, o Guide esperaria para sempre por
um novo dispositivo. O SDK guarda o SHA-256 do que é verificado: o índice da
chave, o digest e a assinatura (para XTT: hash, salt e assinatura). Isso vale
para esses nove arquivos originais. Um hash de assinatura pública não é uma chave. O resultado é o mesmo
do console para esses arquivos, e qualquer alteração deixa de corresponder.
`[xekeys-rsa][local]` confirma, com as chaves reais do mantenedor, que cada hash
fixado corresponde a uma assinatura válida. Sem as chaves, o teste confere apenas
os hashes. Assinatura sem hash fixado aparece no log como
`Kernel signature <sha256> is not pinned`, seguida do resultado da verificação.
Nova versão ou novo arquivo assinado exige um novo hash, confirmado da mesma
forma.

## Compilar e executar a sessão 17559

Os arquivos locais precisam corresponder aos manifestos da
[dashboard](../../titles/dash_17559/dash_17559_manifest.toml) e do
[Castle Crashers](../../titles/castle_crashers/castle_crashers_manifest.toml).
Os scripts não fornecem nem preparam automaticamente esse conteúdo.

Para reproduzir a sessão de referência, compile os dois alvos em sequência.
As saídas do SDK são isoladas por build (C5); cada preparação possui recibo de
identidade e integridade (C2). Alterações nas dependências invalidam a reutilização:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-title.ps1 -Title castle_crashers
powershell -ExecutionPolicy Bypass -File scripts\build-title.ps1 -Title dash_17559
```

O script executa configure, build do gerador, codegen, reconfigure e build, interrompendo na primeira
falha. Os executáveis ficam em `.local/build/titles/<nome>/`.

Preparações já certificadas são reutilizadas por SHA-256. Nas demais, um checkpoint
privado identifica objetos e produtos afetados pelos comandos, fontes e headers
reais do Ninja; C++ e módulos AOT inalterados permanecem. Toolchain, SDK/patches,
flags, inventários e originais fazem parte da invalidação. Estado inválido ou build
interrompido exige reconstrução conservadora. Logs por tentativa usam
`x360n-build-<etapa>.<id>.log`; o caminho exato aparece na saída do script e no
marcador de erro. [Contratos, testes e medições](../reports/incremental-builds-2026-10-18.md).

A configuração exige o mesmo inventário de arquivos CMake, incluindo remoções.
Response files declarados nas regras Ninja são expandidos e rastreados; flags
externas/aninhadas `@arquivo` que não forem expandidas são recusadas no preflight,
inclusive quando vêm do ambiente. Declare seu conteúdo na regra Ninja; não
desative a certificação para contornar o erro.

Inicie a sessão pelo supervisor:

```powershell
$x360n = '.\.local\build\win-amd64\src\supervisor\Debug\x360n.exe'
& $x360n doctor
& $x360n session titles\dash_17559\dash_17559_manifest.toml --timeout 900
```

Após a intro, use **My Games → Castle Crashers**. Para voltar, use **Return to
Arcade** no menu do jogo. Fechar a janela encerra a plataforma. O timeout do
exemplo é de 900 segundos por título; `--timeout 0` desativa esse limite.

Para um teste manual que precise capturar crash, `session --crash-stack` usa a
API de debug para cada processo e grava `crash.txt`/`report.json` na exceção não
tratada. É diagnóstico opcional, com overhead, desligado por padrão. Use
`--user-data-root C:/caminho/absoluto/da/copia` para redirecionar somente essa
sessão: cada título conserva o nome de sua pasta e todos compartilham o perfil
da dashboard copiada. Prepare a cópia antes, incluindo os registros/conteúdos
My Games necessários. O parâmetro não copia arquivos nem altera a seleção
global de armazenamento. As verificações de recibos e originais continuam ativas.

A navegação foi confirmada com controle e teclado (`Shift` + setas na dashboard).
A inicialização direta continua disponível para diagnóstico, executando o alvo
com `--dash17559_boot_intro=false`; veja os detalhes em [Dashboard](../dashboard.md).

## Testes e diagnóstico

Após um build bem-sucedido, inspecione e execute somente os testes pertinentes.
`project` e `local.*` incluem testes gráficos; não são seleções padrão para
edições pequenas. Exemplo focado sem sessão de jogo:

```powershell
scripts\devshell.cmd ctest --preset win-amd64-debug -N -R "x360n[.]sha256"
scripts\devshell.cmd ctest --preset win-amd64-debug -R "x360n[.]sha256" --output-on-failure --timeout 30
```

Os testes `local.*` dependem dos arquivos de entrada correspondentes. Suítes
completas, testes visuais e sessões longas exigem necessidade e autorização
prévia; siga [CONTRIBUTING.md](../../CONTRIBUTING.md#choose-tests-that-match-the-change).
Não use binários antigos para validar um build que falhou.

A última suíte completa registrada em 13/10/2026, após C9/C12, executou 1.807 testes:
**1.802 aprovados, quatro ignorados e uma falha preexistente** em
`unit.Depfile escapes characters make treats as syntax`. Os 136 testes
`project` passaram. Consulte [a auditoria, E11](../reports/maintenance/PROJECT_AUDIT.md#e11-c9c12--ambiente-dos-testes-e-sessões-contínuas--13102026).
Esses resultados históricos não substituem uma nova validação após mudanças de código.

`x360n identify <arquivo> --json` registra identidade e SHA-256.
`x360n run <exe> [--label L] [--timeout S] [-- args...]` executa um alvo compilado
isoladamente; isso não valida a integração com My Games. O comando aceita saídas de
build, nunca executáveis em `.local/inputs`.

Cada execução gera `.local/evidence/runs/<UTC>-<label>/`, com logs e `report.json`
contendo identidade do executável, revisões e resultado. Hipóteses experimentais,
incluindo a região de memória específica da 17559, permanecem identificadas em
[Dashboard](../dashboard.md); não são contratos comprovados do console.
