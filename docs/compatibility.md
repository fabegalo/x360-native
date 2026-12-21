# Matriz de resultados

Base consolidada em **2026-10-27**, com revalidações pontuais datadas abaixo. Resultados por conteúdo e backend; não há título
certificado como plenamente funcional. Importar, gerar e compilar não comprovam
jogabilidade. Os links preservam hashes completos, runs, testes e falhas anteriores.

| Alvo / versão | Estado demonstrado em Windows x64 | Limites / evidência |
|---|---|---|
| Forza Horizon 2 4D530AA4 / 0.0.0.12 / Native D3D12 | Controle A/A local em 17/12/2026, RTX 4070 (32.0.16.1742), replay Release de 14/12 sobre captura de 06/12. Dois controles e três pares alternados, três passes por processo, saída equivalente e digest `5a468a6bdc3ef757e1d51104358ecb4d`. | Só um quadro por passe. Mesmo executável, razão mediana dos tempos médios de quadro de 18,48 (1,00 a 35,17). Amostra instável para desempenho. Esperas de fence agregadas não identificam o custo de readback. Sem inferência sobre gameplay, Xenos ou a Stable publicada. |
| Dashboard Retail 1888 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: intro original → Blades com perfil local salvo → três ciclos de Guide → Blades, com capturas reais na RTX 4070 e sem crash nas sessões limitadas a 40/50 s | Guide acionado por sonda de serviço; aceite físico restrito à troca de foto. Fotos corrigidas: 13 miniaturas originais, troca pelo menu confirmada pelo mantenedor e persistência após reiniciar, na RTX 4070/Xenos D3D12. pt-BR ausente; jogos e nova criação manual de perfil após a correção não certificados. Áudio/controle/navegação têm evidências históricas, não novo aceite. [1888](reports/dashboard-1888-2026-10-18.md), [intro](reports/dashboard-1888-intro-2026-10-18.md) |
| Dashboard Retail 17559 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release na RTX 4070: intro visual com áudio confirmado pelo mantenedor, Home e perfil existente; dashboard → editor original com avatar → salvamento → dashboard. Mantenedor confirmou miniaturas das roupas e saída sem aviso | Correção compartilhada de identidade VFS (0344) elimina a recarga do XAM que bloqueava a inicialização do editor. Guide e ciclo com jogos têm evidência histórica, sem novo aceite nesta rodada. Serviços de sistema ainda parciais; um usuário ativo no slot 0. [Dashboard](dashboard.md), [Forza](reports/titles/validation-forza-horizon.md) |
| Dashboard Retail 6770 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: Blades originais e textos renderizados na RTX 4070, por 45 s sem crash; encerramento pelo prazo do supervisor | Painel central de Games permaneceu vazio. Apenas dash/shrdres da 6770 e fontes base Convection fornecidas separadamente; pacote integral, perfis, Guide, jogos e navegação ainda não certificados. Import legado `0xAE6` corrigido no SDK compartilhado; os demais serviços Curl continuam incompletos. |
| Dashboard Retail 7357 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: experimento aprovado ultrapassa a queda inicial; 45 s sem crash na RTX 4070, encerrados pelo supervisor. A captura mostra apenas Back sobre fundo preto | Mecanismo da 17559 compartilhado: página zerada de 64 KiB em `0x8E030000`, aviso explícito e opção `--dash7357_experimental_region=false` (controle negativo reproduz a leitura inválida `0x8E038630`). Conteúdo original da página não comprovado. O player original recebe caminho vazio e pede Unplayable Content; o diálogo retorna `80070490` sem HUD correspondente. A origem do caminho vazio ainda não foi determinada; serviços de primeira inicialização continuam em stub e XAM/flash da mesma revisão não estão disponíveis localmente. Pacote parcial com fontes Convection separadas; Home, perfis, Guide, áudio, navegação e jogos não certificados. |
| Dashboard Retail 9199 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: preparação Release validada e 45 s na RTX 4070 sem crash com o experimento aprovado; supervisor encerrou no prazo. As nove capturas entre 14 e 30 s são pretas, sem Home | XAM `0x2AC` implementado conforme o original e coberto por regressões de flags/ABI/reset. Controle negativo no mesmo binário, `--dash9199_experimental_region=false`, reproduz a leitura inválida `0x8E038630`; ligada, a página zerada permite avançar, mas seu conteúdo original continua desconhecido. O fluxo tenta abrir mídia com caminho vazio; primeira inicialização/contexto permanecem em stub e o diálogo falha `80070490` sem HUD correspondente. A origem da seleção desse fluxo não foi comprovada. Dash e recursos compartilhados verificados contra o pacote/XAM 9199; fontes base Convection separadas, sem deltas 9199. Menu, perfis, Guide, áudio, navegação, jogos e demais backends não certificados. |
| Dashboard Retail 13604 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: interface original Kinect/NXE com fundo verde, textos e painéis de My Xbox/Welcome/Xbox LIVE na RTX 4070; 45 s sem crash, encerrados pelo supervisor. Oito capturas entre 16 e 30 s, seis imagens distintas durante a apresentação | Experimento de sistema aprovado: página zerada de 64 KiB em `0x8E030000`, com aviso e opção de desligar. Controle negativo no mesmo executável, `--dash13604_experimental_region=false`, reproduz a leitura inválida `0x8E038630`; valores originais da página desconhecidos. Dash coincide com o pacote local; shrdres coincide com o recurso do XAM original 13604. Fontes base fornecidas separadamente, sem deltas 13604. Logs ainda registram DASHUSER não montado e serviços XAM incompletos; navegação física, perfil/saves, Guide, áudio, Kinect, jogos/retorno e demais backends não certificados. |
| Dashboard Retail 15574 / Xenos D3D12 | 04/12/2026, ReXGlue v0.12.0 Release: interface Metro original com abas, blocos, imagens e textos na RTX 4070; 45 s sem crash, encerrados pelo supervisor. Oito capturas entre 16 e 30 s, seis imagens distintas durante a apresentação; captura final na aba apps | Região experimental aprovada: 64 KiB zerados em `0x8E030000`, com aviso e opção de desligar. Controle negativo no mesmo executável, `--dash15574_experimental_region=false`, reproduz a leitura inválida `0x8E038630`; valores originais da página desconhecidos. Dash, shrdres e SegoeXbox-Light verificados contra o pacote/XAM 15574; fontes base separadas, sem deltas 15574. Persistem DASHUSER não montado e serviços XAM em stub; navegação física, perfis/saves, Guide, áudio, Kinect, jogos/retorno e demais backends não certificados. |
| Dashboard Retail 6717 | Compilada; blades/navegação observadas historicamente | Fonte `XenonJKLatin.xtt` correspondente ausente; smoke posterior com acesso nulo. Somente diagnóstico, sem sessão guiada. [Auditoria](reports/maintenance/PROJECT_AUDIT.md) |
| Iruka / Dolphin, XEX `66ec34f2…cb61e31` (histórico) | Renderização/animação; regressão L1–L5 | Removido dos inputs pelo mantenedor em 18/10, sem restauração. Entrada, áudio, execução longa e encerramento normal não validados. [Iruka](reports/titles/validation-iruka.md) |
| Castle Crashers 584108B7 / 0.0.1.3 / AOT genérico / Xenos Vulkan | Em 20/12, o pacote de 708 arquivos passou pelo menu local, seleção de personagem e cena inicial do trial, sem perfil manual. Tela de abertura a 59,34 FPS entre 22 e 40 s. | Sessão direta com serviços 17559 encerrada pelo supervisor aos 100 s. A medição é da abertura. Retorno, campanha e saves pendentes no genérico. Histórico [Castle](reports/titles/validation-castle-crashers.md), [N3](reports/graphics/native-renderer-n3.md) |
| A World of Keflings 584109DB / 0.0.0.2 / Xenos Vulkan | 19/12/2026, AOT genérico no supervisor, RTX 4070. Play Game → perfil local pelo Guide 17559 → New Game → tutorial Fire Pit com avatar. 480 quadros em 16 s a 30 FPS, p95 de 34,17 ms, sem falhas de apresentação (123–139 s). | Modo de avaliação, XEX `c49b1bba…7ae0`. Em 20/12, menu com cenário 3D usando perfil já conectado e dados de abertura 17559 em D3D12 e Vulkan. Teste isolado com a primeira notificação de login preservada (0363). Coleta limitada por arquivos. Movimento e salvamento pendentes. Um `DEVICE_RESET` anterior na navegação D3D12 não se repetiu no ciclo abaixo. |
| Motocross Madness 58410B0F / 0.0.0.3 / AOT genérico / Xenos | 20/12, D3D12, tutorial do Egito com textura e sombras no chão, sem forçar fetches inválidos (0362). Com o mesmo roteiro de controle virtual, 600 quadros na largada a 30 FPS nas duas versões, p95 de 34,44 → 34,69 ms. | Perfil e dados de lançamento isolados. Moto parada, variação de custo inconclusiva. No Vulkan foram verificados abertura a 30 FPS, avatar e Guide 17559. Corrida e saves pendentes. [Diagnóstico inicial](reports/titles/validation-motocross-madness.md) |
| Skate 3 454108E6 / 0.0.0.3 / AOT genérico / Xenos D3D12 | 20/12, escolha de idioma com receptor XInput e SDL3. A identificação da conexão (0365) corrigiu o pedido inicial de vibração de 0/3276 para 0/0. Reprodução independente com controle virtual ao alternar o sinal de conexão sem fio. | Medição antes da saída física, com os motores bloqueados. Abertura e menu verificados em sessão isolada. Resposta tátil em jogo pendente. |
| Forza Horizon 4D5309C9 / 0.0.0.10 / Xenos | 20/12, AOT genérico e Xenos Vulkan, abertura, seleção de armazenamento e introdução em sessão direta de 65 s. Histórico de 14/10, My Games → condução com entrada/áudio → Guide/Xbox Home → 17559, mesma janela/perfil | Ciclo com recibos aprovado em 14/10; X2 em harness isolado, gate de produção não recertificado e navegação pós-retorno inconclusiva. Campanha/saves pendentes. [Forza](reports/titles/validation-forza-horizon.md), [X2](reports/graphics/xenos-fetch-predication.md) |
| Charlie Murder 58410B83 / 0.0.0.2 | Em 18/10, recibos e 31 DLLs verificados; pedido My Games executou HostLoader/RuntimeHost/NetCF e retornou sozinho. Registro duplicado por tipo divergente corrigido genericamente | Bootstrap XNA incompleto; renderização, entrada, Guide/Xbox Home, gameplay e saves não aprovados. Recibo antigo exige novo preparo no SDK atual. [Teste manual e limites](reports/charlie-functional-2026-10-18.md) |
| Minecraft 584111F7 / 0.0.0.1 / genérico / Xenos D3D12 | 27/10, build com 0212: tutorial 3D, deslocamento e extração de madeira na hotbar; 120 s sem crash usando configuração global. Build 0210 também mostrou pesca | Cópia completa isolada do console, encerramento no limite. Versão de avaliação explícita; save/reload e versão integral sem aceite. [Evidência](reports/titles/generic-forza-horizon-2-minecraft-2026-10-26.md) |
| Forza Horizon 2 4D530AA4 / 0.0.0.12 / genérico / Xenos D3D12 | 27/10, build com 0212: introdução e condução “Dirija até o Festival”, HUD/minimapa, 138–206 km/h e distância 9,3 → 6,9 km; 180 s sem crash | Console completo isolado, encerramento no limite. Campanha, save/reload e Native sem aceite; a lista nula anterior não reapareceu nesta tentativa, sem causa demonstrada. [Evidência](reports/titles/generic-forza-horizon-2-minecraft-2026-10-26.md) |

1888, 04/12: corrigida a queda após logon usando o localizador original do
recurso `gamercrd` embutido no XAM, reutilizando a mesma imagem no Guide e
inicializando seus heaps CRT originais. Os 22 originais conservaram seus hashes.
Passaram 105 asserções de adaptadores/recursos e a sonda dinâmica de
inicialização/malloc/realloc/free com preservação dos dados. A sonda isolada do
Guide sem janela retornou `C0000001` na inicialização XUI: sem aceite headless.
As sessões GPU foram encerradas pelo prazo do supervisor; não são teste de
jogabilidade, desempenho comparativo ou encerramento normal pelo usuário.

Fotos 1888, 04/12: o patch `0341` lê XUIZ v1/v3, entrega a PNG padrão original
e atende o registro de imagem `8001` do GPD da dashboard (tipos 4/5), usando
o mesmo armazenamento de perfil. Passaram 500 asserções de imagens/perfis,
105 de adaptadores/recursos e as 13 imagens originais em sonda dinâmica isolada.
A sessão real de 38 s mostrou seleção, troca e retorno à dashboard; outra de
18 s confirmou a foto após reiniciar. Ambas terminaram no prazo do supervisor.
Permanece sem correção a queda anterior após 407 s numa chamada AOT não resolvida
(`92164098` → `92164008`); esta rodada não certifica execução longa nem jogos.

9199, 04/12: aprovado estender o experimento de região de sistema da 7357, com aviso e opção de desligar; conteúdo original da página desconhecido. Também aprovado reproduzir no XAM compartilhado o ordinal legado `0x2AC`, verificado no XAM original 2.0.9199.0: OR/AND-NOT atômico em flags por título, ABI sem retorno. Nome público e demais consumidores ainda desconhecidos; não equivale a suporte completo do XAM original.

13604, 04/12: aprovada a extensão do mesmo experimento de região de sistema da 7357/9199, com aviso e opção `--dash13604_experimental_region=false`; os valores originais da página permanecem desconhecidos.

15574, 04/12: aprovada a extensão do mesmo experimento de região de sistema da 13604, com aviso e opção `--dash15574_experimental_region=false`; os valores originais da página permanecem desconhecidos.

**Dashboard 17559 e AOT genérico em D3D12 (20/12/2026, 06:50 UTC).** O supervisor registrou cinco transições consecutivas entre processos verificados. Dashboard → Motocross Madness → dashboard → A World of Keflings → dashboard → Skate 3. A sessão de Skate 3 foi cancelada após 109,7 s. O retorno desse jogo e a jogabilidade durante o ciclo continuam sem confirmação.

## Linux x64 / WSLg

29/10: Iruka AOT ELF abriu janela SDL/X11 e apresentou golfinho animado, fundo e
textos por 40 s, com Xenos/Vulkan e **llvmpipe (CPU)**. Encerramento pelo prazo
do supervisor, sem erros/stubs nos logs. GPU física, áudio/controles, frontend
Linux, dashboard/retorno e pacote permanecem sem aceite. Os resultados Windows
acima mantêm seus próprios limites.
[Evidências locais e alcance](reports/linux-wslg-iruka-2026-10-29.md).

## Consultas Xenos D3D12/Vulkan

`occlusion_query=strict` é o padrão: relatórios aguardam amostras reais.
`fast` e `fast-alt` são opções explícitas com escrita especulativa até o resolve;
`fake` também exige seleção explícita. Falhas de recursos ou fechamento são
erros de execução, e tempo decorrido não conclui relatórios pendentes.
Os probes sintéticos exercitam contadores e VIZ nos caminhos ROV/FSI; não
certificam pixels, jogos, desempenho ou o caminho de render targets do host.

`edram_tile_count=standard` mantém os 10 MiB do hardware; `extended` habilita
explicitamente 40 MiB e exige reinicialização. Xenos e Native usam a mesma
capacidade para registradores, shaders, aliases, resolve e clear. Probes em GPU
real cobrem bases altas, wrap e persistência em D3D12/ROV e Vulkan/FSI; isso não
certifica jogos nem equivalência completa com o Canary.

O endereçamento MSAA usa a disposição canônica em blocos 4×4 do Canary `4f04bc7`,
com transferências entre views 1×/2×/4×, dumps e resolves correspondentes. As
posições programáveis das amostras e as otimizações locais são preservadas.
Capturas Native usam a versão 4: a EDRAM bruta de versões anteriores exige nova
captura; os arquivos antigos permanecem intactos.

## Amostragem de texturas Xenos/Native

As conversões de formatos fixos/inteiros e o arredondamento Q16 seguem o Canary
`4f04bc7`. O experimento local `dxbc_unorm8_fixed16` continua disponível, mas
desativado por padrão; valores já salvos não são alterados. `texture_point_snap`
também é opt-in, exige reinicialização e pode afetar outros títulos. Os probes
verificam valores GPU, canais de larguras diferentes, trocas do modo numérico
com texels residentes, swizzles constantes e texturas 1D largas; isso não
certifica jogos nem ganho de FPS. A precisão de alguns formatos pequenos ainda
é uma hipótese upstream; os testes verificam o modelo da revisão fixada.

`depth_bias_shader_offset=false` preserva o padrão do Canary. A opção aplica o
offset de decals no shader dos caminhos host RTV/FBO, com profundidade float24
ou UNORM, quando há cor e teste LE/GE, sem stencil, alpha-to-mask ou oDepth do
jogo. O caminho Vulkan mantém seu viés absoluto anterior quando a opção está
desligada. O porte deriva de `cde5d85` (bomabomabomaboma), incluído na referência
`4f04bc7`; não altera os caminhos ROV/FSI nem certifica efeitos ou desempenho em
jogos.

## Paridade Xenos com o Canary

Revisão de 09/12 dos 24 commits gráficos do Canary depois de `4f04bc7` até
`47c5fe5`, topo do `canary_experimental` em 10/12. Commits mais antigos não
foram auditados de novo.

| Canary | Classificação |
|---|---|
| `28c265e` CFL como fence SHD | Incorporado (0351), também no guarda Native |
| `fc87e02` vfetch no pixel shader residente | Incorporado (0351) e no Native; a prova de fetch inativo continua só para o VS |
| `57c6578` MEMEXPORT nos pontos de sincronização | Incorporado (0352); localmente, `WAIT_REG_MEM`/`COND_WRITE` em memória também publicam |
| `f9431eb` esperar pipelines assíncronos em alvos pequenos | Local superior: D3D12/Vulkan sempre esperam (0158/0350), sem pular draws |
| `a671574` barreiras antes do readback Vulkan | Já implementado |
| `cfd00b4` corrida no cache de pipelines Vulkan | Equivalente: versão em data e cache de driver com vida do cache, threads unidas antes |
| `f60fa20` patches por canto na tesselação Vulkan | Já implementado (3/4 pontos para CP-indexed) |
| `7247cf8` depth bias em shader para unorm24 sobre float32 | Incorporado (0354); só altera GPUs sem D24 (AMD) |
| `6aba857` resolve `full` nos pontos de sincronização | Incorporado (0355); sessões Xenos usam `full` por padrão desde 21/12/2026 |
| `47c5fe5` resolve `full` no primeiro acesso da CPU | Incorporado (0353/0356/0358) por página; localmente, leituras de índices, escritas da CP por span e MEMEXPORT também entregam, e chaves sem resolve há 60 quadros são copiadas. Como no Canary, todo draw descarrega o readback pendente que lê; localmente a faixa é copiada (spans não disparam watches), e escritas da GPU invalidam índices convertidos |
| `43b0957`, `d6dbd93` encerramento e volta ao dashboard | Desnecessário: título em processo próprio no supervisor; reset do anel já é seguro |
| `e6b1dbd`, `9197b02`, `4c5f250` FPS e diálogo de perda do dispositivo | Desnecessário: contadores e erros próprios do runtime |
| `0f9f29d`, `f52e711`, `38a13aa`, `5330a03`, `84c5231`, `8db8b2e`, `4df1b7d`, `b85977e`, `9993c68` | Estilo/infra do Canary, sem efeito gráfico |
| `886f7ec` fim de loop XMA no cabeçalho, `5168adc` pacote de conteúdo no HDD | Fora do gráfico: o XMA já é equivalente; `XamContentResolve` ainda é stub no SDK |

O probe MEMEXPORT padrão do Native ainda falha com `--xenos` em D3D12 e Vulkan,
também com a DLL anterior ao 0350. O Native desenha os draws VS-only como
pontos e executa o VS até nos vértices de triângulos incompletos. O Xenos
descarta esses vértices, então o poll espera um export que nunca acontece.
Pesquisa de 09/12: nenhuma fonte pública (Xenia/Canary, documentação AMD
R6xx acessível, Mesa) descreve o comportamento do console. A regra do Native
(`8c5b37d`) também não cita evidência. O Xenos fica como está até um teste em
hardware real decidir. Slides da ATI (Doggett, 2005), a palestra Microsoft
"Next-Generation Graphics Programming on Xbox 360", o artigo Beyond3D e as
referências de registradores AMD R6xx/Evergreen/SI também não tratam do caso.
Nas capturas Native de Forza, Skate, Dashboard, FH2 e Minecraft, nenhum dos
16.656 draws tem primitiva incompleta.

## Native D3D12/Vulkan

Backend experimental separado, retomado na G3 de 22–23/10. Retail 17559 em
boot direto → Castle trial → retorno demonstrado em [N3](reports/graphics/native-renderer-n3.md).
Forza passou do bloqueio PointList; [N4.1](reports/graphics/native-renderer-n4-1.md) corrigiu cores
e [N4.2](reports/graphics/native-renderer-n4-2.md) chegou à condução, com entrada confirmada.
Desempenho de gameplay não aprovado. Os probes sintéticos de oclusão e
publicação em aliases guest passam em D3D12/Vulkan. As falhas de MEMEXPORT
registradas na G3 (triângulos incompletos, aliases e conversões inteiras Vulkan)
não foram reavaliadas por esses probes.
[N-PERF-01](../tests/native/PERF-01.md) mede writebacks Vulkan em cenários
sintéticos, sem certificar FPS ou gameplay. Compatibilidade Xenos não é herdada.

## HUD original 17559

Revalidação de 04/12: o carregador tentava realocar o XAM já carregado quando
recebia um alias VFS, colidindo com a imagem existente e retornando `80004005`
ao editor de avatar. O patch 0344 resolve a identidade antes da busca e do
marcador de carregamento, preservando as chaves AOT e a contagem de referências.
O controle negativo reproduziu a falha; passaram 1.111 asserções em 97 casos de
recursos/imports, módulos e chamadas entre módulos. Dashboard, editor e Castle
foram recompilados em Release com o mesmo runtime. Na sessão real, o editor
inicializou e salvou com retorno zero e voltou à Home; o mantenedor confirmou as
miniaturas e a saída sem aviso. A dashboard retornada foi encerrada pelo prazo
de 300 s do supervisor, sem crash capturado. Permanecem mensagens XLIVEBASE não
implementadas e avisos de handles/heap e de pacote GPU no encerramento, cuja
origem não foi isolada; fidelidade das roupas, Guide e jogos não foram
recertificados nesta rodada.

`XamShowMessageBoxUI` usa o HUD/XUI original da versão selecionada (0213/0214),
com conclusão assíncrona no contexto do solicitante. A confirmou o índice 1,
B cancelou com 1627/1223 e ambos retornaram ao Minecraft; B também retornou
à abertura do Forza Horizon 2. Navegação entre botões ainda sem aceite.
[Evidências e limites](reports/original-message-box-2026-10-27.md).

## Importação, perfis e armazenamento

ISO/GDFX, CON/LIVE/PIRS e pastas extraídas podem entrar no catálogo sem perfil
manual. A preparação genérica tenta codegen/build com o SDK pinado; apenas
artefatos verificados entram na My Games. Versões e inventários permanecem
isolados. [Biblioteca universal](guides/universal-library.md).

C7 demonstrou criação, seleção, troca, Sign-out e persistência de dois perfis
locais, um ativo no slot 0. C8 demonstrou saves por XUID/Title ID, flush e
recuperação entre processos via XAM/VFS. São contratos testados, **não aceite
de save/load comercial**. [C7](dashboard.md), [C8](save-storage.md).

## Referências de validação

Auditoria atual: [builds incrementais, integridade e contratos sem jogos](reports/audit-closure-2026-10-18.md).
Os resultados abaixo conservam suas datas; não foram reexecutadas suítes completas.

As observações históricas usam o SDK `f5337cdc` e o conjunto de patches indicado
em cada relatório; não representar resultados antigos como execução do lock atual.
Integração da main: [22 testes focados e build Debug](reports/maintenance/integration-2026-10-15.md).
Suíte completa de 13/10: 1.802/1.807 aprovados, quatro skips e uma falha conhecida,
sem reexecução nesta consolidação. [Auditoria E11](reports/maintenance/PROJECT_AUDIT.md#e11-c9c12--ambiente-dos-testes-e-sessões-contínuas--13102026).

Testes PPC sintéticos do SDK e do projeto verificam tradução/execução de
instruções, não compatibilidade de jogos, XEX ou serviços de sistema. Os hashes,
comandos e resultados de cada campanha ficam nos relatórios correspondentes.
