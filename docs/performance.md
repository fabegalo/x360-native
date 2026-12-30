# Performance-first, correctness-preserving

Performance é objetivo central do x360-native. A recompilação estática PowerPC
para x64 permite investir em AOT e runtime compartilhado, preservando os originais.
Toda melhoria exige medição antes/depois. Não reduzir fidelidade, omitir erros,
misturar módulos de versões, alterar semântica PPC/XAM, retirar sincronizações
necessárias ou usar stubs para obter números melhores. Preservar C7/C8, perfis,
saves e biblioteca. Compilador, AOT, CPU, memória, GPU e carregamento são frentes
contínuas, priorizadas por evidência.

O desenvolvimento Native, suspenso em 2026-10-15, foi retomado pelo mantenedor
na G3 em 22–23/10. Xenos continua padrão; Native D3D12/Vulkan e Enhanced foram
integrados em código. Naquela entrega, os testes de execução e medições foram
transferidos pelo mantenedor para depois, sem novo ganho comprovado ou aceite de FPS.
[Entrega G3](reports/graphics-g3-2026-10-22.md). A investigação histórica de resolves está em
[Xenos: resolves vazios](reports/graphics/xenos-empty-resolves.md) e
[X2: vertex fetch predicado](reports/graphics/xenos-fetch-predication.md).

Histórico: Native foi a prioridade gráfica iniciada em 2026-10-14: primeiro scanout D3D12
executado, com fronteira própria para Vulkan futuro e Xenos mantido como padrão.
[Resultados e limites](reports/graphics/native-renderer.md). A comparação de pixels passou;
o fixture com readback não é benchmark de FPS. A meta competitiva frente ao
Pinyon exige cenas equivalentes, mesma fidelidade, 1% low/P95/P99, CPU/GPU,
RAM/VRAM e pacing, sem mudar física/áudio/simulação. Ainda não há resultado
competitivo. Native N3 demonstrou dashboard e ciclo Castle em modo trial, mas
continua lento; Forza Native não está certificado. [Resultados N3](reports/graphics/native-renderer-n3.md).
P1/P2/P3 preservados.

## Renderizadores — PERF-GPU-01 (31/10)

06/12 — revisão Native, SDK 0.13.1/Windows x64/RTX 4070: o host diagnóstico
recusa opções inválidas ou desconhecidas em vez de medir o valor padrão que o
SDK conservou. O memo de tabelas de textura D3D12 não entrou: dashboard 17559
1,0319 [0,8582; 1,1448] em sete pares; FH2 inconclusivo contra controle A/A.
Uma captura aos 45 s do FH2 divergiu também no baseline, sem cache de texturas
e sem submissão antecipada; persistiu após atualizar executável, módulos e
recibo. Não serve para benchmark; isolar essa lacuna de captura/replay antes de
medir essa cena. Evidência compacta em `.local/tmp/native-review-20261206/`.

14/11 — restaurar 32 pipelines Xenos/D3D12 sintéticos, Windows x64/RTX 4070:
a expansão temporária de workers do Canary `4f04bc7` não melhorou carregamento
mais primeiro frame. Três execuções por variante: mediana automática
5,125 → 5,309 s (inconclusivo); com dois workers explícitos, 4,374 → 5,296 s
(piora de 21%). Pixels e bytes do cache foram idênticos. Mantido o comportamento
local de workers; o teste `native.pipeline-cache-d3d12` cobre restauração de
32 pipelines e seis frames. Ensaio sintético de cache, sem conclusão de FPS
ou desempenho de jogos.

13/11 — revisão de Pinyon/ShiftGlue `3274f788` e ReImagined/ReIGlue
`d253875b`: Native reúne constantes por bits ativos do Xenos pinado, com cópia
de blocos completos inspirada no ShiftGlue. Teste CPU sintético, 32.768 chamadas:
7,14 → 0,56 ms (esparso), 7,24 → 1,46 ms (completo); 3.304 asserts de bytes,
bancos e limites passaram. **Sem ganho de FPS comprovado** no Forza: cinco
pares de 11 passes quentes, razão 1,0690 [0,8677; 1,0922], saídas equivalentes;
P50/P95/P99 46,48/87,84/93,45 → 48,41/76,50/125,67 ms. A primeira variante
por trechos também foi inconclusiva (0,9398 [0,8523; 1,0200]) e foi substituída.
Não alterar o upload Xenos: trechos variáveis pioraram o teste esparso em memória
write-combined (0,66 → 8,14 ms); a variante final ficou equivalente nesse custo.
JSONs `constant-*-forza-ab.json` e `constant-gather-cost*-summary.json` na mesma
evidência local. Não transplantar presets que retiram efeitos ou o cache VR
`fh1_keep_uploaded` do ReIGlue para o caminho geral. ReGPU é plugin opcional do
ReImagined, não uma substituição aprovada do Xenos. Mantidas as licenças BSD
das adaptações; nenhum código GPL do ReImagined atual foi incorporado.

13/11 — Native D3D12 distribui os contadores de amostras em 256 grupos privados
e soma os oito valores canônicos nas leituras/snapshots, preservando resets,
overflow uint32, visibilidade e o formato da gravação (SDK 0270). Padrão ligado;
`native_d3d12_striped_sample_counts=false` conserva o caminho escalar. Forza,
mesma cena/RTX 4070, cinco pares de 11 passes quentes sem contadores opcionais:
razão de frame 0,7900, IC 95% [0,7625; 0,9253] (~26,6% mais frames/s no replay),
P50/P95 57,60/86,75 → 45,85/70,47 ms. P99 variou para pior nesta coleta
(102,12 → 115,80 ms); o A/A seguinte também variou muito: razão 0,9746
[0,9242; 1,1507], P99 117,99/90,42 ms. Não há ganho comprovado de cauda.
Combinar a cor híbrida foi inconclusivo (0,9481 [0,9215; 1,1037]); permanece
desligada. Somar amostras antes do atomic piorou 8,4% com extração de bits;
`countbits` foi inconclusivo e ambas as tentativas foram retiradas. Limites de
submissão 32/64 e profundidade de fila 1 também não comprovaram ganho; 128/0
mantidos. JSONs `striped-forza-ab.json`, `striped-hybrid-forza-ab.json` e
`hybrid-final-checks.json` na evidência local. Testes de contadores escalares e
distribuídos, resets/snapshots, filas, índices e os replays finais de Forza e
Skate passaram; Skate exercita o fallback ROV da cor. Sem novo aceite de FPS
ao vivo, de 60+ FPS, de outras cenas/GPUs/hosts ou de Vulkan.

13/11 — primeira etapa do Native híbrido aprovado: D3D12 oferece
`native_d3d12_hybrid_color=true` (experimental, padrão desligado). Cores HDR
7e3 opacas dos formatos 3/12 usam RGBA16F com quantização guest; profundidade,
stencil e contadores permanecem ROV, com importação/exportação para a mesma
EDRAM. Patch SDK 0269, sem trocar a revisão. Forza: 6.357 desenhos híbridos
em nove frames, imagens, 765 regiões escritas e 144 contadores equivalentes;
Skate também equivalente (fallback ROV). Dez transferências integrais e 24 pares de desenhos
ROV/híbridos cobrem MSAA 1/2/4, alfa, profundidade, transições e evicção. **Sem ganho
comprovado**: cinco pares de 11 passes quentes sem contadores opcionais deram
razão 1,0238, IC 95% [0,9649; 1,0587]. JSON `hybrid-forza-ab.json` na evidência
local. Índices R16 com reinício 0xFFFF residentes e a dica de escrita antecipada
de profundidade preservam equivalência, mas seus A/Bs também foram inconclusivos.
60+ FPS ainda não atingidos; somente replay Windows x64/RTX 4070 foi verificado.

13/11 — continuação FPS do Forza Horizon, mesma gravação/RTX 4070: Native
D3D12 espera apenas os lotes anteriores com writeback quando o lote atual
contém somente trabalho de EDRAM, e o limite automático de submissão passa
de 512 a 128 (fila ociosa). Escritas atuais continuam submetidas e concluídas;
as opções explícitas e o automático desligado de Vulkan/Microsoft permanecem.
Cinco pares de 11 passes quentes, contadores opcionais desligados, deram
razão de frame 0,9065, IC 95% [0,8555; 0,9717] (~10,3% mais frames/s no
replay); P50 85,81 → 77,98 ms. A coleta anterior confirmou a combinação
(0,8724 [0,6748; 0,9187]); sincronização ou limite 128 isolados não mostraram
ganho consistente. A/A anterior: 0,9770 [0,7911; 1,1156]. Skate 3 manteve
equivalência, desempenho inconclusivo: 0,9060 [0,7792; 1,2307]. O contrato
de filas bloqueadas falha antes da alteração e verifica a publicação exata
sem submeter o trabalho atual. JSONs `ab-fps-*.json` na mesma evidência local.
Tempos variáveis; ganho restrito ao replay do Forza, sem novo aceite de FPS
ao vivo, Vulkan, outros hosts ou outras cenas.

13/11 — Native D3D12, Windows x64/RTX 4070: três frames do Forza Horizon
0.0.0.10 gravados em escala 1 e reutilizados sem reabrir o jogo. D3D12/Vulkan
compartilham a expansão de índices por palavras, com os mesmos limites,
endian e reinício de primitivas. No replay D3D12, cinco pares de 12 passes
reduziram a fase acumulada de índices em 21,6% (razão 0,7841, IC 95%
[0,6440; 0,9066], incluindo o passe frio e alocações). Os 782 checks de
índices/reinício passaram. **Sem ganho comprovado no frame nessa mudança**: sete rodadas
de 11 passes quentes, contadores opcionais desligados, deram razão 1,0326
[0,8932; 1,1286]; A/A 1,0171 [0,8911; 1,3100]. Desligar a submissão
antecipada ou elevá-la a 2048 também foi inconclusivo; padrão mantido.
Todos os replays exigiram imagem composta, memória GPU e contadores
equivalentes. Captura e medições em
`.local/evidence/native-forza-replay-20261113/`. Vulkan compilado, sem
certificação de execução; sem novo aceite de FPS ao vivo ou de outros hosts.

12/11 — Native D3D12, Windows x64/RTX 4070: gravados três frames de gameplay
do Skate 3 0.0.0.3 em escala 1, reutilizados nos A/Bs sem reabrir o jogo.
O modo automático (`native_eager_submit=-1`) passa a submeter após 512 unidades
de trabalho quando a fila está ociosa; `0` desativa, e valores positivos
continuam explícitos. Vulkan e adaptadores Microsoft mantêm o automático desligado.
Com os contadores opcionais desligados, sete rodadas alternadas de 19 passes
quentes deram P50/P95/P99 de 39,61/119,89/460,33 → 26,28/45,48/55,95 ms;
razão pareada 0,7655, IC 95% [0,6536; 0,8052]. Houve variabilidade significativa:
o A/A deu 0,9817 [0,8712; 1,0814]. Na coleta anterior com contadores, 512 deu
0,8208 [0,7875; 0,8787], também com P95/P99 menores. Todos os replays exigiram
imagem composta e memória equivalentes. A tentativa de empacotar constantes
não comprovou ganho e foi retirada; a primeira coleta, concorrendo com outro
build, não fundamenta o padrão. Captura e JSONs locais:
`.local/evidence/native-skate-replay-20261112/`. Contratos D3D12/Vulkan incluem
o automático e a desativação explícita. **Não é aceite de FPS ao vivo, de outras
cenas, GPUs ou plataformas.**

Análise documental em 04/11: o Native do skate3recomp é um renderer específico
da engine, enquanto o nosso preserva a execução genérica de comandos Xenos.
Foram mapeadas oportunidades em perfil GPU por operação, reutilização de
texturas Vulkan, evicção de caches, subalocação e conversão de texturas, com
pontos de encaixe e contratos de validação. Workers de PSO, arenas e replay já
existentes são preservados. Sem implementação ou novo ganho medido.
[Estudo e prioridades](reports/graphics/skate3recomp-native-review-2026-11-04.md).

Pedidos residentes Xenos evitam o lock global; Native/D3D12 conserva readbacks
até a fence e espera somente onde seus bytes são observáveis. Corrigidos
aliases de escrita física Native e saturação inteira MEMEXPORT Vulkan.
Custos de operações reduziram em testes pareados, com bytes conferidos; isso
não demonstra ganho de FPS de jogos. Native continua com desempenho não aceito
pelo mantenedor. Resultados sem ganho, tentativas Vulkan retiradas, PSO frio,
testes focados e validação manual pendente estão no
[relatório PERF-GPU-01](reports/performance/perf-gpu-01-2026-10-31.md).

Continuação Windows sobre o PR #9: PSOs compute nos workers existentes,
supressão de listas D3D12 vazias com dependências preservadas, descritores
Vulkan por arena e cache de driver Xenos Vulkan (0245). Contratos reais
aprovados; Castle manual confirma menos submissões, mas não aumento de FPS.
Polls de registradores deixaram de drenar readbacks e hits de textura evitam
o lock global. Em Skate D3D12 manual, 25,98 → 6,10 submissões/frame e
14,58 → 16,31 FPS observados, com 1% low menor e trajetos diferentes.
Resultados desfavoráveis de frametime também registrados. Sem novo aceite de
performance Native ou superioridade ao Canary; detalhes e evidências no
[relatório Windows PERF-GPU-02](reports/performance/perf-gpu-02-windows-2026-10-31.md).

## Launcher desktop

O launcher desktop mantém I/O e autenticação fora da thread Win32 e reutiliza
digests apenas durante lotes com exclusão de escrita/remoção. A comparação
sintética alternada reduziu a conferência de 21,60 para 11,56 s; não mede startup
real ou desempenho dos jogos. Instrumentação, regressões, limites e roteiro
manual: [launcher em 18/10/2026](reports/launcher-performance-2026-10-18.md).
No complemento com o acervo local, a espera inicial de 84–85 s caiu para 5,98 s:
abertura lista metadados, sem autenticar antecipadamente todos os títulos.
SHA-256/recibos continuam obrigatórios antes de preparar/iniciar; a verificação
completa também pode ser solicitada explicitamente. Não é medição de startup guest.

## Preflight de lançamento

**Dashboard 17559, Windows x64 Release, 20/12/2026.** Ao abrir uma biblioteca
com três jogos AOT e o editor de avatar, a mediana de `x360n_launch_benchmark`
em modo `shared` caiu de 6,048 para 3,842 s antes de criar o processo. A etapa
até verificar o catálogo caiu de 5,020 para 2,784 s. Foram três execuções por
versão, alternadas em pares após aquecimento, na mesma preparação. Ambas
verificaram 8.241 arquivos e 3.225.966.058 bytes. O pico mediano de memória
residente subiu de 58,2 para 63,3 MiB. A medição exclui a primeira imagem e
não estima o tempo de abertura com cache frio.

Em lotes de pelo menos 64 arquivos, até quatro threads abrem arquivos comuns
com os diretórios já protegidos e dividem também os hashes pequenos. A thread
da sessão mantém os handles, verifica duplicatas e compara todos os hashes.
Links e nomes sem proteção mantêm a resolução original. Nenhuma aprovação
é reaproveitada entre sessões.

**Configuração de produção:** frontend, supervisor, extrator e preparação normal
de títulos/SDK/DLLs exigem Release. Debug/RelWithDebInfo são diagnósticos explícitos.
Os benchmarks abaixo preservam as configurações históricas; não extrapolar suas
latências para o pacote final. [Política, correções e validação de Release](reports/release-configuration-2026-10-18.md).

O ambiente local foi posteriormente migrado, com aceite final reduzido a 17559
e Castle em Release. Ambos executaram smokes de 30 s e registraram swaps, com
preflight de 13,354 e 5,498 s, respectivamente. O conjunto de títulos preparados
e os binários mudaram; esses tempos não formam um novo antes/depois equivalente
e não medem clique até imagem. Situação dos demais alvos, gates e preservação:
[migração Release local](reports/local-release-migration-2026-10-18.md).

A continuação sobre `99a7764` reduziu a validação anterior ao processo em 38,13%
na 17559, 16,47% em Charlie, 26,83% em Moto e 15,32% em Castle, em comparação
alternada no mesmo acervo. Read-ahead de até quatro hashes grandes preserva
exclusão de escrita/remoção; inventários compartilham enumeração somente dentro
da mesma chamada. Dois fontes do verificador usam `-O2` em Debug com asserts,
símbolos e CRT Debug preservados. Não há aprovação persistente por metadados.

Os smokes curtos autorizados executaram os quatro títulos: três registraram
swaps; Charlie retornou à dashboard após bootstrap NetCF. Não certificam gameplay
nem tempo de clique até imagem. Os ganhos não eliminam os hashes integrais ou
o custo de handles/inventários e acrescentam memória/leitura especulativa em
alguns caminhos. Controle antigo com `-O2`, experiência sem ganho, I/O e resultados:
[preflight de 18/10/2026](reports/startup-preflight-2026-10-18.md).

## Primeira preparação

PERF-BOOT-01 compartilha somente o SDK genérico por identidade e recibo
verificados, paraleliza probes/downloads e reduz inventários/canonicalizações
redundantes. O agregado explícito de setup com downloads, importação/projeto,
dois preparos e registro caiu 42,515% (1.909,702 → 1.097,788 s); os dois drivers
caíram 47,73%. A primeira 17559 ainda levou 10min16s; setup completo não ganhou
parede e operações de leitura/pico de commit aumentaram. ZIP e fluxo visual
continuam NOT RUN por falha do helper Computer Use. Não é medição completa da
primeira abertura nem aceite gráfico. [Condições, recursos, garantias e limites](reports/perf-boot-01-2026-10-29.md).

## Builds incrementais

A otimização seguinte reduziu a reconstrução nativa completa da 17559 em 21,40%
e os no-ops de 17559/Charlie/Moto/Castle em 31,69–32,96%. O núcleo de fingerprints
de Motocross caiu de 68,26 para 10,75 s com 1.166 produtos idênticos. O lançamento
usa outra melhoria: uma transação protegida no supervisor, sem rehashes de bytes
já retidos e sem nova normalização dos mesmos nomes. A validação anterior ao
processo caiu 24,03% / 12,51% / 12,25% / 6,09%, respectivamente. O custo novo de
reler o catálogo está incluído; o caminho padrão de abertura foi mantido.
Resultados negativos, memória adicional, metodologia, commits e procedimento
manual de janela/primeiro frame:
[preparação e startup](reports/preparation-startup-2026-10-18.md).
O complemento corrigiu dependências Ninja obsoletas em objetos AOT genéricos
longos e a criação indevida de marcador ao regenerar projeto idêntico. O teste
real preservou 34/5 DLLs de Charlie/Moto e compilou só um objeto host; o custo
restante dos inventários/hashes ainda manteve Charlie em cerca de 123 s, sem
ganho de parede no incremental estável medido.

O driver de títulos reutiliza produtos certificados por conteúdo e dependências
reais do Ninja. Configuração, codegen e compilação têm decisões separadas; estado
inválido exige rebuild seguro. Metodologia, contagens, tempos e limites:
[builds incrementais de 18/10/2026](reports/incremental-builds-2026-10-18.md).

13/11 — Na 17559 Windows x64, `Products` passou a reutilizar nomes somente
enquanto o `DigestBatch` existente protege os arquivos e seus ancestrais. O
escopo termina antes de invalidar/recompilar; caminhos por junction continuam
resolvidos a cada uso. Sobre `7361a8a` com a remoção local da resolução duplicada
já aplicada, duas medições por variante no mesmo build real, sem builds
simultâneos, deram média de 43,1 → 27,8 s (−35,4%). Os 357 produtos mantiveram
caminhos, hashes e assinaturas idênticos, comparados por caminho: a ordem dos
nós do Ninja varia. Esse ganho é da etapa isolada de fingerprints.

Preparação oficial completa da 17559 em 13/11, com o mesmo supervisor otimizado:
788,451 s (**13min08,45s**), 8,45 s acima da meta de 13 minutos. A execução
Windows x64 Release fez uma nova geração do SDK (830 compilações nativas),
`safe-rebuild`, codegen e 344 compilações do título; concluiu com recibo e os
16 artefatos publicados conferidos. Ferramentas/originais já estavam presentes;
não inclui download, importação ou execução da dashboard. Medição única, sem
workers externos nas amostras; três processos antigos do CMake permaneceram
ociosos. Resumo local em `.local/evidence/performance/dashboard-full-20261113/`.

30/11 — O driver oficial da release 1.45.8, com ReXGlue v0.12.0, concluiu uma
nova geração do SDK e uma saída isolada da 17559 em **832,801 s (13min52,8s)**:
975 compilações nativas do SDK e 370 do título, incluindo `safe-rebuild`,
codegen, publicação e recibo. Ferramentas e originais já estavam presentes;
downloads e importação ficam fora desse tempo. O mantenedor permitiu carga
compartilhada, portanto não é uma comparação A/B controlada com 13/11.

O bootstrap Windows passou a usar o mesmo `--depth 1` dos fluxos POSIX e da CI
Native, mantendo os gitlinks fixados e a verificação dos patches. A transferência
do FFmpeg fixado preservou o commit e a árvore de fontes, com pack de 15,7 MiB
contra 241,6 MiB do histórico completo (−93,5%). Isso reduz os dados baixados;
não estabelece um tempo total da primeira preparação pela interface com downloads.

## Instrumentação

O patch 0070 reutiliza `rex::perf` e seu CSV. `perf_log_csv` passa a ser conectado
à inicialização. Sem `--perf_log_csv=<arquivo>` ou `--perf_counters=true`, os
contadores ficam desligados; o checkbox `Perf counters` do overlay (F3) os liga
durante a sessão (sem CSV). O suporte funciona também em Release;
`REXGLUE_ENABLE_PERF_COUNTERS=OFF` remove os callsites existentes. O snapshot é
feito no XE_SWAP, depois de IssueSwap. Não há polling de UI para inferir FPS.

Cada linha registra timestamp monotônico desde Runtime::Setup e tempo acumulado
de CPU do processo (GetProcessTimes no Windows). CSV bufferizado, flush a cada
60 swaps; encerramento forçado pode perder o final. O runner conserva margem
após a janela e verifica cobertura. CSV e CPU por frame só são coletados quando
habilitados. Configurar antes dos workers; flush após o produtor parar.
Intervalos que cruzam as bordas são excluídos dos percentis; o JSON informa
`boundary_excluded_ms` e `window_coverage_fraction`. Uma janela só é completa se
o CSV cobre início/fim e os intervalos inteiros somam pelo menos 95% da duração
pedida. Perda maior nas bordas permanece registrada e invalida a comparação,
em vez de transformar uma longa espera atravessando o início em FPS artificial.
O gravador termina cada registro com newline. Um último fragmento sem newline,
possível no cleanup forçado, é descartado e contado em
`discarded_unterminated_records`. A cobertura continua obrigatória; linhas
internas inválidas e timestamps não monotônicos não são ignorados.
Essa validação cobre também aquecimento e linhas completas após a janela;
timestamps/contadores ausentes, negativos ou não inteiros invalidam a captura.
CPU ausente continua indisponível. Totais dos contadores usam inteiros de 64 bits
com verificação de overflow, sem arredondamento intermediário para double.

| Métrica | Definição e limite |
|---|---|
| FPS médio | intervalos / soma dos intervalos; swaps guest, não scanout |
| 1% low | inverso da média dos ceil(N×0,01) intervalos mais lentos |
| Frame time médio/P95/P99 | diferenças entre timestamps; percentil nearest-rank |
| CPU por frame | CPU agregada de todas as threads entre swaps; pode exceder parede |
| Uso de CPU | CPU agregada / parede / processadores lógicos × 100 |
| CPU externa P2 | TotalProcessorTime / janela de parede comum OFF/ON; ms de CPU/s e percentual da máquina |
| RAM | pico observado de working set e private commit em amostras de 1 s |
| Inicialização | Runtime::Setup até primeiro swap; não é gameplay pronto nem inclui criação do processo |
| Shader/pipeline | parede somada de tradução/criação D3D12, incluindo falhas/workers; não é duração GPU |
| Caches | textura/pipeline existentes; pipeline exclui fast path de estado idêntico consecutivo |
| Dispatch | FunctionDispatcher::Execute, não todas as chamadas AOT/indiretas |
| Swap failures | IssueSwap sem sucesso; cadência de tentativas não certifica imagem correta |
| GPU, VRAM, PMU, CPU critical path, gameplay ready | indisponíveis: JSON null com motivo, nunca zero inventado |

Eventos atômicos são resetados no snapshot. Tempos de workers entram no frame da
conclusão, não determinam a causa de um hitch. Traduções/criações antes do primeiro
swap entram na primeira linha, preservada no CSV mesmo se excluída da janela.
Não interpretar contadores sem callsites no backend como ausência de gargalo.
Tracy existente pode aprofundar investigações; não é necessário para o benchmark.

## Metodologia e execução

### Instrumentação OFF/ON em jogos reais (P2)

`benchmark-runtime.ps1 -Instrumentation Off|On` usa o mesmo executável e DLLs.
OFF passa `--perf_counters=false` e omite `perf_log_csv` (o parser CLI11 recusa
`--perf_log_csv=` vazio). Configurações TOML com override de CSV são recusadas
em OFF. ON habilita contadores, snapshots, timestamps de CPU e CSV bufferizado.
Não é comparação com remoção dos callsites em compile time. O runner exige
um log de runtime em até 10 s para detectar falha de inicialização/CLI.

CPU/RAM são coletadas externamente em **ambos** os modos, aproximadamente a
cada segundo. A janela usa o relógio monotônico do runner após Process.Start;
o custo agregado de CPU vem de `Process.TotalProcessorTime`, interpolado nas
duas bordas entre amostras. A interpolação assume taxa local aproximadamente
constante no intervalo de até ~1 s; não é CPU por frame ou caminho crítico.
São exigidas cobertura das bordas, CPU/timestamps monotônicos, RAM válida e
intervalos de amostragem de no máximo 2,5 s. Working set e private commit são
picos **amostrados**, não máximos absolutos. Uma CPU ocupada corresponde a
1000 ms de CPU/s; uso da máquina divide também pelos processadores lógicos.

O CSV nativo continua medindo frames somente em ON. A origem aproximada do
runtime (criação do CSV) alinha a janela de frames à janela externa; os intervalos
e percentis usam timestamps nativos. OFF tem FPS/1% low/P95/P99 `null`, com motivo:
não há coletor independente de frames validado. Assim, a comparação quantifica
CPU total e RAM da instrumentação, **não** seu efeito em FPS. GPU/VRAM também
continuam indisponíveis; identidade da placa/driver não é medição de uso.

```powershell
pwsh -NoProfile -File scripts/performance/benchmark-instrumentation.ps1 -Label p2-measured -Samples 4
# Ampliar a mesma série após examinar dispersão, sem sobrescrever as primeiras:
pwsh -NoProfile -File scripts/performance/benchmark-instrumentation.ps1 -Label p2-measured -Samples 8 -FirstSample 5
```

Quatro amostras usam OFF/ON/ON/OFF; oito acrescentam ON/OFF/OFF/ON. O driver
executa títulos sequencialmente, com watchdog de 330 s por filho; o runner limita
o jogo a menos de 300 s. Revisar `before.png`, `after.png`, eventos e logs de
cada coleta, registrar `scene_verified` e `scene_review` no ambiente e resultado,
e só então executar `compare-instrumentation.ps1 -Runs <diretórios-em-ordem>
-Output <json>`. O parâmetro `Runs` é um array PowerShell, passado por uma chamada
de script dentro de PowerShell, não como string contendo vírgulas em `pwsh -File`.

Esse comparador exige identidade de **todos** os binários, inclusive runtime,
originais, seeds, hardware, configuração, coletor e janela. Só admite variação
dos switches de instrumentação e caminhos de saída isolados. Reporta médias,
desvios, min/max e diferenças de CPU entre pares adjacentes. O IC95% t pareado
é exploratório: pressupõe diferenças aproximadamente normais e independentes;
2 ou 4 pares não certificam ausência de overhead nem determinismo da cena.
Frames individuais não são tratados como milhares de execuções independentes.
O redutor e o exportador preservam os dois modos e os hashes da evidência.

Os benchmarks são diagnósticos diretos com encerramento limitado forçado.
Não substituem nem alteram o ciclo original Dashboard → Forza → Dashboard.
Reusar a evidência funcional existente quando runtime/AOT/sessão não mudaram.

Usar PowerShell 7 e binários compilados por `scripts/devshell.cmd`, com SDK fixado
em `deps.lock.json`. Cenários: `benchmarks/scenarios.json`.

```powershell
pwsh -File scripts/performance/benchmark-runtime.ps1 -Title dash_17559 -Label baseline-1
pwsh -File scripts/performance/benchmark-runtime.ps1 -Title castle_crashers -Label baseline-1
pwsh -File scripts/performance/benchmark-runtime.ps1 -Title forza_horizon -Label baseline-1
```

Na retomada local de 2026-10-14, o prepare anterior do Forza foi interrompido
durante o build e seu diretório padrão está sem executável. Os artefatos
congelados, auditados e suficientes para o benchmark estão disponíveis:

```powershell
pwsh -File scripts/performance/benchmark-runtime.ps1 -Title forza_horizon -Label nova-coleta -BinaryDirectory .local/evidence/benchmarks/binaries/sdk72/forza_horizon
```

Usar `sdk71/forza_horizon` para o outro lado desse A/B. Não copiar executáveis
congelados para uma preparação incompleta nem emitir recibos a partir deles.

O runner recusa sobrescrita, sessões existentes e cenários acima de 300 s. Usa
ProcessStartInfo sem console, entrada/captura por scripts locais e PID exato,
deadline e cleanup em finally. Sem Computer Use. Capturas fora da janela medida.
PrintWindow roda em helper próprio com timeout de 5 s e cleanup, para que um
jogo sem resposta não bloqueie indefinidamente a coleta.
Uma seed imutável em `.local/evidence/benchmarks/seeds/<title>` alimenta cópias de perfis,
saves e caches por execução, preservando dados reais. A condição inicial de cache
é idêntica; cache do SO/driver não é controlado. Outra condição exige outro conjunto
explícito de seeds preservando o anterior. Não misturar originais entre títulos.

Saídas em `.local/evidence/benchmarks/<label>/<title>`: ambiente, CSV, resultado JSON,
amostras do processo, eventos, logs e PNGs. Registram hardware/driver/resolução,
power plan quando disponíveis, hashes de binários/DLLs/configuração, lock, cenário
e seed. É diagnóstico direto com guardas de originais do título; não publica
recibos nem comprova a biblioteca. Binários alterados exigem preparação normal
antes de uso em sessão certificada ou distribuição.

`-BinaryDirectory` permite congelar os mesmos AOT/DLLs por variante. Um
`provenance.json` opcional nessa pasta é incorporado ao ambiente: registrar a
origem real do build, inclusive alterações não commitadas. HEAD e hash do lock
registrados no lançamento identificam o checkout naquele momento; não comprovam
a origem de um executável congelado anteriormente.

O CSV nativo pode negar leitura concorrente no Windows; o runner só o lê depois
de encerrar o processo. O horário de criação do CSV aproxima a origem do runtime.
Nas capturas anteriores à P2, servia para agendar término e alinhar RAM ao runtime;
na P2, alinha a janela nativa ON ao relógio externo comum, sem controlar o prazo
ou a CPU/RAM externas. FPS e CPU por frame usam timestamps e CPU acumulada
nativos; os campos `external_*` usam as amostras do processo. Encerramento limitado
forçado é explicitado e não equivale a um retorno normal à dashboard.

```powershell
pwsh -File scripts/performance/compare-benchmarks.ps1 -Before .local/evidence/benchmarks/before/dash_17559 -After .local/evidence/benchmarks/after/dash_17559 -Output .local/evidence/benchmarks/delta.json
pwsh -File scripts/performance/export-benchmark.ps1 -Run .local/evidence/benchmarks/before/dash_17559 -Output .local/evidence/benchmarks/public.json
pwsh -File scripts/performance/reduce-benchmark.ps1 -Run .local/evidence/benchmarks/before/dash_17559
```

A comparação exige a mesma cena revisada, janela completa, seed, configuração,
hardware e AOT; permite explicitamente apenas as DLLs de runtime modificadas.
Exige também hashes dos coletores e dos módulos originais, recusando mudança na
implementação da medição. Conferir o diff do runtime continua necessário: a lista
de DLLs permitidas, por si só, não prova que apenas uma otimização mudou.
`reduce-benchmark.ps1` reprocessa evidência existente sem iniciar o título ou
alterar o CSV, preserva `result.initial.json` e registra hashes do CSV/redutor.
Reprocessar ambos os lados com a mesma versão antes de comparar; o comparador
recusa redutores divergentes. A procedência original da coleta permanece intacta.
Reduções repetidas preservam o erro de `result.initial.json`, inclusive após a
recuperação de uma cauda truncada. RAM sem amostras fica null com motivo. O
comparador recusa métricas obrigatórias ou identidade do executável ausentes,
além de erros explícitos de redução; dois registros incompletos iguais não
constituem evidência comparável.
Falhas de swap invalidam a comparação automática. Os erros de draw/resolve e
demais logs permanecem no resultado para revisão; contagens abrangem apenas os
arquivos retidos pela rotação. Exportação mantém métricas e hashes de evidências,
sem copiar perfis, saves, capturas ou caminhos de entrada para o documento público.
Execuções com entrada adicional durante calibração recebem `calibration_only=true`
no ambiente/resultado e são recusadas pelo comparador, mesmo com gameplay visível.
O cenário Forza confirma Start e Single Player antes da introdução; mede a primeira
cena dirigível após o carro parar, com HUD e tráfego ativos, sem entrada na janela.
O roteiro não é um replay determinístico: conferir também posição e estado nas
capturas antes de aceitar um par, sem atribuir variações de uma execução a ganho.

`x360n_perf_counter_probe` é um alvo explícito, fora dos benchmarks automáticos:
executa chamadas reais de `rex::perf`, valida totais e registra sete amostras de
um/quatro writers com contadores independentes, habilitados/desabilitados.
`scripts/performance/benchmark-counters.ps1 -Executable <probe.exe> -Output <resultado.json>`
limita a execução a 30 s. É uma carga sintética do runtime, não FPS de um jogo.

```powershell
scripts/devshell.cmd cmake --build .local/build/win-amd64 --config Release --target x360n_perf_counter_probe
pwsh -File scripts/performance/benchmark-counters.ps1 -Executable .local/build/win-amd64/tests/Release/x360n_perf_counter_probe.exe -Output .local/evidence/benchmarks/counters.json
scripts/devshell.cmd ctest --test-dir .local/build/win-amd64 -C Release -R "x360n[.]benchmark"
```

O probe é `EXCLUDE_FROM_ALL`: compilado apenas quando solicitado. Testes CTest
dos scripts são sintéticos e não lançam jogos. Os testes SDK dos contadores usam
`sdkcheck.Performance` como filtro; não é necessário executar toda a suíte.

Conferir capturas e logs antes do aceite: `scene_verified` nasce false. Se a cena
não for a pedida, classificar o resultado como diagnóstico inválido para ela.
Registrar falhas de draw/resolve do Forza, nunca tratá-las como otimização.
Entrada temporizada não é replay determinístico: tráfego/simulação podem divergir.
Usar repetições alternadas A/B, mesmos AOT, perfis, configuração, hardware e carga
externa; registrar dispersão e não apenas o melhor resultado. Não executar jogos
de benchmark durante builds ou outros jogos. Testar apenas regressões pertinentes.

### Vigilância de escritas físicas em 1.52.6 com ReXGlue 0.13.1

No patch 0349, o runtime deixa de percorrer cada página do host quando os
64 bits de vigilância do bloco já estão armados ou a proteção da página guest
inteira impede escrita. O mesmo mutex protege a decisão nos três aliases físicos.
Na RTX 4070 com Windows x64, nove pares alternados de `[.native-watch-cost]`
mediram a publicação repetida de regiões já residentes. Para 4.096 notificações
de 3.768.320 bytes, a mediana caiu de **49,26 para 5,15 ms**. A razão pareada
foi 0,1045 (IC 95% de 0,0916 a 0,1643). Para 32.768 notificações de 16 bytes
e de 32 KiB, os intervalos incluíram 1.

No Native D3D12, sete pares reproduziram os pixels e a memória da abertura do
FH2 0.0.0.12 e da dashboard 17559. O P99 do FH2 subiu de 18,86 para 69,83 ms
na primeira série. Em seis novas rodadas com controle A/A, o P50/P95/P99 foi
9,66/12,66/16,99 ms na referência, 8,83/12,59/17,60 ms no candidato e
9,38/12,38/17,63 ms no controle. A razão pareada do candidato foi 0,9440
(IC 95% de 0,6882 a 1,3497).
O efeito no frametime dessas capturas continua inconclusivo.
No replay quente do candidato, a sincronização com o guest ocupou 1,15 dos
2,52 ms médios do backend. Os timestamps da GPU registraram 1,37 ms ocupados.

No Xenos D3D12, cada par executou o mesmo AOT e diferiu apenas em `rexkernel.dll`.
No Ryzen 7 5700X3D com RTX 4070, cada janela da abertura durou 12 s, a partir
do segundo 12 do processo, sem entrada. Os dois testes com cache pré-carregado
usaram cópias de estado com hashes idênticos dentro de cada par. As setas
indicam a referência e o candidato. Cada linha contém um único par.

| Abertura e cache local | Apresentações/s | 1% low | P50/P95/P99 (ms) |
| --- | ---: | ---: | --- |
| FH2, vazio | 59,92 → 60,00 | 48,62 → 55,87 | 16,73/17,40/17,72 → 16,72/17,38/17,71 |
| FH2, pré-carregado | 60,00 → 60,00 | 56,22 → 56,32 | 16,71/17,37/17,67 → 16,71/17,39/17,58 |
| Minecraft, vazio | 59,16 → 59,92 | 25,07 → 50,26 | 16,58/17,56/17,88 → 16,51/17,49/17,78 |
| Minecraft, pré-carregado | 60,00 → 59,92 | 56,29 → 50,28 | 16,47/17,40/17,67 → 16,49/17,43/17,82 |

O FH2 manteve 54 draws por apresentação em todas as janelas e zero falhas de
swap. Mesmo com o cache local pré-carregado, as duas execuções do FH2
traduziram oito shaders e criaram sete pipelines nos dez primeiros segundos.
Na janela medida todos os acessos a pipelines acertaram o cache. No Minecraft,
o par frio percorreu 15,86 e 18,55 draws por apresentação. O par quente fez
18,65 e 18,62 e a variação do 1% low mudou de sentido. A carga variou
entre as execuções e impede atribuir a diferença no 1% low ao patch.
As janelas cobrem a abertura dos jogos. A comparação de corrida e mundo jogável
continua pendente.

O replay Native D3D12 do mesmo quadro de Minecraft passou a comparação de pixels
e memória nas cinco rodadas. O P50/P95/P99 quente foi 7,26/14,62/17,18 ms na
referência e 7,43/14,90/17,32 ms no candidato. A razão pareada foi 1,0119
(IC 95% de 0,7043 a 1,4930). Em `.local/tmp/readback-perf-20261208/`,
`real-title-metrics.json` contém CPU, RAM, contadores e as amostras WDDM
disponíveis. `minecraft-replay-ab.json` separa os passes frios e quentes.

O preparo oficial do FH2 após a troca do lock levou 878 s para renovar o SDK,
recompilar o título e publicar o recibo. O primeiro preparo do Minecraft
0.0.0.1 levou 246 s com a mesma geração do SDK já verificada. São durações de
operações diferentes, observadas durante a atividade de compilação do host.
Com o recibo e os módulos já verificados, a repetição do comando de preparo
levou 54,53 s no FH2 e 40,89 s no Minecraft, incluindo o ambiente de compilação.
Com os módulos publicados pelo preparador, o Native D3D12 capturou um quadro
após 120 apresentações em cada jogo. Dois passes por captura reproduziram os
pixels do apresentador e as escritas de GPU (quatro verificações no FH2 e duas
no Minecraft). A verificação de equivalência ocorreu sem coleta de desempenho.

### Gameplay Xenos e Canary em 09/12

Gameplay manual, Xenos D3D12, Ryzen 7 5700X3D/RTX 4070, armazenamento real do
console, janela a partir de 20 s. FH2 0.0.0.12 (limite original de 30):
29,85 FPS, 1% low 18,74, P50/P95/P99 33,33/34,59/35,21 ms, 2,37 núcleos. O
pior quadro, 467 ms, criou 2 pipelines em 437 ms. Minecraft (limite de 60):
59,87 FPS, 1% low 42,92, 16,66/18,25/19,07 ms, 1,94 núcleos, ~900 MB de
working set e ~260 MB de VRAM; o pior quadro, 132 ms, criou 3 pipelines.

O patch 0350 do SDK traduz shaders na thread do processador. Só a criação do
pipeline no driver vai para as threads, e a lista adiada espera cada pipeline
na submissão, sem pular draws. Numa sessão de 366 s em áreas novas, um quadro
com 12 pipelines levou 199 ms contra 349 ms de criação somada. Pipelines
isolados ainda custam de 100 a 330 ms no driver. A sessão fez 29,53 FPS e 1% low
11,37, mas a rota foi outra, então os números não formam um par. **Sem ganho de
FPS comprovado**. O jogador não viu defeitos de imagem, e oito testes Xenos
focados passaram.

Xenia Canary oficial `02d2cb5` (zip SHA-256 `1adbb2c1…0796`), FH2, 237 s:
2,89 núcleos; máximos de 1,69 GB de working set, 3,35 GB privados e 1,35 GB de
VRAM. O x360n com 0350 teve máximos de 1,48/2,89/1,32 GB. O FPS não foi
comparado: o título da janela do Canary não mostra quadros, e não há
PresentMon. O Canary pulou 6.035 draws de 291 pipelines ainda não prontos, ou
seja, esconde os travamentos omitindo geometria. O x360n espera o pipeline
(0158) por fidelidade. Na impressão do jogador, o Canary rodou pior. Evidência
em `.local/evidence/benchmarks/gameplay-20261209/`.

Native D3D12 no mesmo FH2 e na mesma máquina: 21,10 FPS, 1% low 1,91, P50
48,64 ms; o perfil mostrou o backend acima de 33 ms em quadros com mais de
1.500 draws. No replay de 30 quadros dessa sessão, um resolve contava como o
limite inteiro da submissão antecipada (128), então quase todo resolve
submetia (~80 submissões por quadro) e girava a arena, descartando descritores,
uploads e caches. Agora um resolve conta como um draw; a ordem e o conteúdo do
trabalho na GPU não mudam, e limites de 96 a 192 empataram. Três pares
alternados, medianas: quadro 43,09 → 37,41 ms, renderer 38,76 → 33,19 ms, 77
→ 23 submissões; espera de fence 7,0 → 9,6 ms. Todos equivalentes e
repetíveis; dashboard e Minecraft sem mudança. Memo de tabelas de textura e
manter a arena entre submissões antecipadas não ganharam nada depois disso e
foram descartados. Gameplay manual com a DLL só desse commit, 225 s, rota
livre (não é par exato): 27,93 FPS, 1% low 5,76, P50/P95/P99
33,46/50,35/64,82 ms, 2,43 núcleos; quadros acima de 50 ms caíram de 728 em
115 s para 571 em 223 s. **Native melhorou mas segue abaixo do Xenos** (29,85,
1% low 18,74, 3 quadros acima de 50 ms): os picos são o próximo alvo.

Picos do Native no FH2 (10/12): o 1% low vem da primeira criação de PSOs ROV,
não de fences. 118 PSOs custaram de 200 a 1825 ms cada (93 s no total, ~110
pixel shaders distintos); no 1% pior, a espera por pipelines somou 479 ms
contra 19,8 ms de fences. As chaves do cache persistente são estáveis (440 de
447 acertos), então os picos são de cache frio. Mudar isso (pré-compilação ou
outro modelo de criação) é decisão de arquitetura ainda não aprovada.
`native_lazy_resolve` (experimental na época) no replay da mesma
captura, D3D12: P50 de 52–98 para 34–39 ms e espera de sincronização de 18–39
para 1,5–2,6 ms, todas as execuções equivalentes e repetíveis. No Vulkan (10
pares ABBA, medianas): espera de sincronização de 45,6 para 2,8 ms por quadro e
P50 de 190 para 156 ms (menor em 7 de 10 pares), sem ganho em P95/P99 (5 e 4
de 10); a gravação de draws subiu de 139 para 150 ms (8 de 10), causa não
isolada, e é o gargalo do Vulkan nesse replay (~2,7 mil draws por quadro).
Gravada no D3D12, a captura não é bit-exata no Vulkan (30 de 30 front buffers
diferem), mas o `result_digest` do replay é idêntico com lazy ligado e
desligado em cada backend. É só replay, não gameplay. Leituras reais da CPU,
aliases e escritas posteriores são cobertas por `native.lazy-access-*`.

### Entrega de dados da GPU sob demanda

No Windows, o Native entrega os resultados de resolve e MEMEXPORT no primeiro
acesso por padrão. A captura continua com entrega imediata. O patch 0375 cobre
também a leitura de comandos PM4 pela memória física. Para comparar, use
`native_lazy_resolve=false`. Nos demais sistemas, a entrega imediata continua
até validar os aliases de memória.

No tutorial de Motocross Madness (Windows x64, RTX 4070, D3D12, 1×), o perfil
dos 30 s após acelerar com o mesmo cache de 95 pipelines registrou 20,93 → 12,37 ms
por quadro no renderizador e 10,08 → 0,84 ms em sincronização. Sem o perfil,
Native e Xenos sustentaram média de 30,00 FPS com os caches aquecidos e 899
intervalos por modo. O percurso após as quedas e a carga externa variaram.
A média não garante vantagem nas pausas nem no primeiro uso. Uma passagem
sem cache do Native registrou uma pausa de 693 ms na primeira queda.

### Native com cache de texturas e reinício de strips

No Windows x64 com RTX 4070, contra `4b8e14d`, o replay alternado do menu
do Motocross em D3D12 passou de 11,22 para 9,35 ms de mediana e de 25,60
para 20,87 ms no P95 (408 quadros aquecidos por versão). Imagem e memória
coincidiram com a captura nas oito execuções. Na janela, a mediana variou
de 17,21 a 18,89 ms contra 17,70 ms antes, sem ganho consistente. Em Vulkan,
no mesmo trecho do menu com 207 desenhos por quadro, a mediana passou de
20,82 para 19,48 ms e o P95 de 32,06 para 25,57 ms em uma comparação.
O replay antigo de FH2 manteve o mesmo resultado entre versões por API,
mas ambas divergem do original gravado. Nesse replay, o tempo mediano
caiu de 126,6 para 95,6 ms em Vulkan e ficou próximo de 50 ms em D3D12.
Essas medições não comprovam desempenho em corrida. A publicação de
escritas da GPU continua síncrona nos pontos de observação do convidado.

Contra `3baf1af`, reutilizar a imagem Vulkan após invalidar os texels
reduziu a mediana do replay do mesmo menu de 18,87 para 9,89 ms e o P95
de 33,21 para 23,90 ms (324 quadros aquecidos por versão, oito execuções
alternadas). Imagem e memória coincidiram. Na janela, o tempo mediano
dentro do renderizador passou de 17,44 para 7,79–8,32 ms. O quadro
completo passou de 20,24 para 17,68–19,16 ms, com P95 de 30,24–30,57 ms
contra 30,89 ms. A espera de sincronização subiu de 2,98 para 5,99–6,40 ms.
No replay antigo de FH2, a mediana caiu de 105,91 para 55,20 ms com o
mesmo resultado entre versões e a divergência anterior frente à captura.

Contra `3ebd611`, o Native D3D12 passou a reutilizar a decodificação de texturas
e samplers por draw, a tabela de índices de descritores e as constantes de
textura inalteradas, e a reservar a conversão de índices. No replay de gameplay
do FH2 (Windows x64, RTX 4070, 5 pares alternados, 120 quadros aquecidos por
versão): P50/P95/P99 31,93/37,00/39,08 → 28,74/32,62/33,71 ms; quadro pareado
0,893 (IC 95% 0,837–0,929) e gravação de draws 0,809. O resultado é idêntico
entre versões, mas a captura já divergia da gravação. O Minecraft não mudou de
forma conclusiva. A GPU ocupa ~23 dos 29 ms e passa a ser o limite dessa cena.

Motocross Madness na janela, sem entrada, 1×, ordem Xenos/Native/Native/Xenos
com caches aquecidos: ambos seguram os 30 FPS do título, P50 33,3 e P95 34,1–34,3
ms; o pior quadro da troca de cena foi 139–147 ms no Xenos e 156–183 no Native, e
o da abertura 1290–1529 e 1225–1380 ms. **Empate com cache quente.**

No primeiro uso o Native é pior, e 76–93% da pausa é espera por PSOs ROV. A opção
experimental D3D12 `native_rov_specialization`, desligada por padrão, traduz o shader
para formatos, amostras, blend e profundidade fixos no draw. O experimento de buffer,
encerrado e fora do código, deixava um envio encher até 48 MB a mais de resultados em
vez de enviar por falta de espaço (~2 envios por quadro, nenhum por sobreposição).
Duas execuções por coluna, cache frio:

| ms | Xenos | Native | ROV | buffer | ambos |
|---|---|---|---|---|---|
| pior quadro da abertura | 2246–2394 | 4111–4599 | 2611–2642 | 3260–3388 | 2055–2087 |
| pior quadro da troca de cena | 205–206 | 625–655 | 403–405 | 684–755 | 388–398 |
| espera por PSOs | – | 4402–4859 | 2409–2415 | 3277–3765 | 1817–1841 |

O buffer sozinho piorou a troca de cena e subiu o pico de 128 para 160 MB. Com ROV as
variantes de pixel shader sobem de 23 para 33 e o Native segue pior que o Xenos a frio;
com cache quente não há diferença clara. Imagem e memória iguais em seis capturas; o
custo por quadro nos replays ficou inconclusivo. Sem medição em outros títulos.

## Roadmap priorizado

1. Base implementada: referências, coleta opcional e patch 0072 contra false
   sharing dos contadores. Manter A/B de overhead e capturas de referência para
   cada mudança relevante; investigar caudas de frame antes de alegar ganho.
2. GPU timestamps D3D12 e memória DXGI, leitura atrasada sem introduzir esperas;
   distinguir GPU busy, pacing, fila e tempo CPU.
3. Medir fast path do pipeline, uploads/cópias, waits e PSOs; separar cache hit,
   tradução, criação no driver e startup.
4. Tracy focado nos hitches comprovados: locks, fibers, scheduling, alocações e
   chamadas runtime/AOT. Não remover sincronizações por especulação.
5. Avaliar LTO/PGO/inlining e qualidade do código nativo em builds isolados,
   preservando strict FP, aliasing e testes semânticos PPC.
6. Marcadores semânticos de carregamento/transição; caches persistentes somente
   com identidade/versionamento/invalidação comprovados.

Resultados: [2026-10-14](reports/performance/performance-results-2026-10-14.md).
P3: [encerramento por reversão da otimização 0073](reports/performance/performance-p3-2026-10-14.md).
G2 (2026-10-22): o patch 0142 tira do caminho de draw Xenos/Vulkan a consulta de
cvar por nome, que passava pelo lock do registro. Prova: com o lock ocupado, as
draws deixaram de bloquear. Capturas idênticas. No probe sintético, o tempo do CP
caiu −3,8% em média (t −1,90, 15 pares), sem significância comprovada e sem
medição em jogo. [Relatório G2](reports/performance/g2-xenos-2026-10-22.md).
Instrumentação e benchmarks preservados; a redução isolada de CPU não foi aceita
como ganho global diante da piora observada de 1% low.

0201 (25/10): a correção de full resolve fixed16 rejeitou a recompilação
integral dos kernels após regressões medidas. A versão final preserva o IR
pinado nos caminhos sem escala de 16–128 bpp e recompila os caminhos escalares
e escalados necessários à correção. P50 local entre −10,76% e +0,28%, com
caudas mistas e sem ganho global certificado. Cenário equivalente, resultados
CPU/GPU e candidato sem ganho estão no
[relatório fixed16](reports/graphics/full-resolve-fixed16-0201-2026-10-25.md).

0227 (30/10): resolução de caminhos de conteúdo com quota lógica deixa de
recalcular o volume na condição de cada ancestral. Preserva todos os checks e
consulta dados atuais na próxima chamada. Teste Release sintético, 258 arquivos,
4 leituras de atributos por amostra: mediana de 24.521,4 para 8.450,17 ms em
3 amostras por variante (−65,54%). Sem ganho de FPS ou tempo gráfico certificado;
varreduras restantes continuam custosas. Tamanho, canários e quota após escrita
passaram antes/depois; 1.325 asserções/20 regressões focadas aprovadas.
[Cenário e limites](reports/dash-os-features-03-2026-10-30.md).

0228 (30/10): a consulta nativa de atributos no Windows evita consultar cada
ancestral também por `symlink_status`, mantendo a rejeição de reparse points e
erros. Na mesma medição protegida, mediana de 8.450,17 para 4.466,78 ms (−47,14%);
junction real e descendentes rejeitados antes/depois. Sem extrapolação para
desktop sem sandbox ou FPS; 1.337 asserções/21 regressões de Storage aprovadas.
[Cenário e limites](reports/dash-os-features-03-2026-10-30.md).

0230 (30/10): a varredura de quota valida raiz/ancestrais uma vez e cada entrada
antes de descer nela, mantendo rejeição de links/junctions e valores atuais.
Mesmo cenário protegido de 0229: mediana de 4.612,38 para 454,023 ms (−90,16%,
10,16×), 3 amostras por variante. Junction aninhada e ancestral de volume:
28 asserções antes/depois, sem alterar snapshot no erro. Conjunto focado:
1.550 asserções/25 casos aprovados. Sem extrapolar para FPS ou sessões gráficas.
[Cenário e limites](reports/dash-os-features-03-2026-10-30.md).
