# x360-native

[English](README.md) · [Tutorial](https://fabegalo.github.io/native-projects/pt-br/tutorials/#x360-native) · [Downloads](https://github.com/fabegalo/x360-native/releases) · [Resultados](STATUS.md)

Execute a dashboard original do Xbox 360 e jogos selecionados no PC. O x360-native recompila o código PowerPC antes da execução com o ReXGlue.

<p align="center">
  <img src="docs/assets/screenshots/forza-horizon-driving.jpg" alt="Forza Horizon em uma estrada de montanha" width="49%" />
  <img src="docs/assets/screenshots/minecraft-tutorial-world.jpg" alt="Mundo do tutorial de Minecraft" width="49%" />
</p>

<p align="center">
  <img src="docs/assets/screenshots/keflings-gameplay.png" alt="Construção no gelo em A World of Keflings" width="49%" />
  <img src="docs/assets/screenshots/most-wanted.png" alt="Carro verde em Need for Speed Most Wanted" width="49%" />
</p>

*Acima, Forza Horizon e Minecraft. Abaixo, A World of Keflings e Need for Speed Most Wanted em 19 e 20 de dezembro de 2026.*

## Estado atual

No Windows x64 com Direct3D 12, já foi possível abrir um jogo pela dashboard 17559 e voltar a ela. Outras plataformas têm testes de compilação. A compatibilidade varia conforme o título e a revisão.

## Primeiros passos

1. Baixe o pacote para seu sistema e processador. Confira o SHA-256 na página da versão e extraia tudo em uma pasta vazia.
2. Abra `x360-native.exe` no Windows ou execute `./x360-native` pelo terminal no Linux ou macOS. Mantenha `data/` ao lado do aplicativo.
3. Importe a dashboard 17559, as duas fontes do console e seu jogo. Prepare a dashboard e o título no PC e inicie a dashboard. A primeira preparação pode baixar ferramentas de compilação com sua autorização.

Para instalar complementos, selecione a dashboard e abra **Biblioteca → jogo → DLCs e atualizações**. Escolha **Instalar DLC** para um pacote original do Marketplace do Xbox 360 ou **Instalar pasta de DLCs** para vários. O launcher confere o identificador do jogo e ignora os arquivos de outros títulos. Inicie o jogo por essa dashboard. Algumas DLCs exigem uma atualização específica do jogo ou uma licença.

Para atualizar o jogo, escolha **Instalar Title Update**, selecione o pacote original correspondente à sua edição e clique em **Preparar** novamente. O launcher mantém o jogo original e os saves. O suporte inicial cobre jogos de preparação automática com um único executável e pacotes que contêm apenas `default.xexp`.

**Máscara de licença** define o `license_mask` do runtime para o jogo selecionado: os bits de licença informados quando o jogo consulta suas licenças. Use somente para licenças que você possui. O padrão do runtime é `0`; **Usar padrão** remove o valor escolhido. O pacote do jogo nunca é alterado, e a mudança vale a partir da próxima sessão.

Use somente arquivos que você tem autorização para usar. O projeto não inclui jogos, firmware do console ou chaves.

[Compatibilidade](docs/compatibility.md) · [Dashboard](docs/dashboard.md) · [Saves](docs/save-storage.md) · [Desempenho](docs/performance.md) · [Documentação](docs/README.md) · [Contribuir](CONTRIBUTING.md)

O código do projeto usa a licença [BSD-3-Clause](LICENSE). As dependências mantêm suas próprias licenças; veja os [avisos de terceiros](THIRD_PARTY_NOTICES.md) e a [auditoria de licenças](docs/reports/maintenance/LICENSE_AUDIT.md). O x360-native é independente e não é afiliado nem endossado pela Microsoft. Nomes e marcas Xbox pertencem aos respectivos donos. Recompilar não concede direito de redistribuir software ou recursos originais.

Agradecimentos ao [projeto ReXGlue](https://github.com/rexglue/rexglue-sdk) e seus colaboradores, e ao trabalho do Xenia, no qual o runtime de compatibilidade do ReXGlue se baseia.
