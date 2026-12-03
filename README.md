# PangYa Packet Hook

Eu criei esta DLL como base de instrumentacao e extensao de interface para o meu cliente PangYa USA e para os testes do meu proprio servidor. Com ela, registro os diagnosticos de pacotes, conecto controles da interface a callbacks C++ e monto/leio payloads customizados.
Isso aqui nasceu com a minha vontade de ter uma forma de modificar os pacotes do PangYa e continuar implementando o meu antigo servidor.
Como estou sem tempo, espero que alguem faça bom uso da dll por mim.

> **Versao que eu uso:** cliente USA GB852.00, baseado no executavel `ProjectG5161.exe`, unpacked  baixado na ragezone e renomeado para `ProjectG.exe` no meu ambiente de execucao. O nome do arquivo pode mudar de acordo com seu cliete, ams deve ser um PG unpacked. Outras regioes, revisoes ou builds podem usar offsets e protocolo diferentes, por isso nao considero essas versoes compativeis sem uma verificacao propria.

Eu uso o projeto somente na minha instalacao de teste e em servidores/ambientes que administro ou tenho autorizacao para modificar. Este repositorio nao inclui os arquivos `.PAK` nem a implementacao do servidor.

## O que o projeto faz

- Cria uma DLL Win32/x86 que resolve rotinas internas do cliente por RVA.
- Instala hooks para observar envios, processar pacotes recebidos e acompanhar eventos da UI.
- Registra dumps hexadecimais limitados e mensagens de diagnostico em `pangya_packets.log`.
- Expoe builders/readers de payloads e tabelas de handlers para exemplos de pacotes customizados.
- Enfileira operacoes de rede e de UI para executa-las nos contextos de thread esperados.
- Mantem estado de transacoes request/response, com janela de espera e timeout.
- Associa callbacks C++ a nomes de controles XML declarados no cliente.

### Criptografia e framing

Na implementacao atual, eu nao implementei uma rotina propria de criptografia ou descriptografia. Para enviar, `SendPacketNative()` chama as funcoes nativas do cliente, incluindo o despacho de `WSendPacket`; o proprio cliente continua responsavel pelo framing, criptografia e transporte. O receive hook observa o objeto que o cliente ja decodificou. Portanto, a criptografia pertence ao cliente suportado e nao e uma API independente fornecida por esta DLL.

## Estrutura dos arquivos

| Arquivo | Responsabilidade |
| --- | --- |
| `dllmain.cpp` | Inicializacao da DLL, logging, hooks, filas, transacoes, lifecycle da UI e diagnosticos. |
| `maindll_config.hpp` | RVAs, offsets, limites e nomes dos controles XML para a build alvo. |
| `packet.hpp` | Classes `Packet` e `PacketReader` para serializar e ler payloads limitados. |
| `custom_api.hpp` | Tipos e funcoes disponibilizados ao modulo de pacotes customizados. |
| `custom_packets.cpp` | Exemplo de builder, handler de resposta e callbacks dos botoes. |
| `custom_packets.hpp` | Declaracoes dos registros consumidos pela engine. |
| `MinHook.h`, `MinHook.x86.lib` | Interface e biblioteca Win32 do MinHook usadas pelo projeto. |
| `PangyaPacketHook.vcxproj` | Configuracoes de compilacao do Visual C++. |
| `pch.h`, `pch.cpp`, `framework.h` | Cabecalhos pre-compilados e inclusoes comuns do Windows. |

## Requisitos

- Windows e Visual Studio com a carga de trabalho **Desenvolvimento para desktop com C++**.
- SDK do Windows compativel com o instalado no Visual Studio.
- Toolset **v145**, como solicitado pelo `.vcxproj`; se ele nao estiver instalado, instale-o ou ajuste o toolset conscientemente no projeto. Aqui se você quiser atualizar o toolset tudo bem, mas na epoca que fiz isso era este.
- Plataforma **Win32 (x86)**. Embora o arquivo de projeto liste configuracoes x64, `dllmain.cpp` interrompe a compilacao fora de `_M_IX86`, e a biblioteca incluida é `MinHook.x86.lib`.

## Compilar no Visual Studio

1. Abra o `PangyaPacketHook.slnx` no Visual Studio. Se a versao nao reconhecer `.slnx`, abra `PangyaPacketHook.vcxproj`.
2. Aguarda a carga do projeto e confirma que o toolset v145 e o Windows SDK solicitados estao disponiveis.
3. Na barra de ferramentas, selecione `Release` (ou `Debug`) e `Win32`. **Nao selecione x64.**
4. Escolha **Build > Build Solution** (ou pressione `Ctrl+Shift+B`).
5. Confira a janela **Output**. A DLL resultante deve aparecer na pasta de saida da configuracao, normalmente `Release\PangyaPacketHook.dll` ou `Debug\PangyaPacketHook.dll`.

Quando usar terminal o terminal, compile pelo Developer Command Prompt do Visual Studio ou powershell na pasta do projeto:

```powershell
msbuild .\PangyaPacketHook.vcxproj /m /p:Configuration=Release /p:Platform=Win32
```

O caminho acima e relativo a pasta raiz deste repositorio. Para uma build de depuracao, troque `Release` por `Debug`.

## Instalacao e verificacao

1. Mantenha uma copia separada do cliente USA GB852.00 unpacked para desenvolvimento. Confirme que o cliente tem o ProjectG unpacked do USA na versao 824 (acho que é essa versao do PG).
2. Compile a DLL em `Release|Win32`, localize `PangyaPacketHook.dll` e **injete essa DLL no `ProjectG.exe` usando um programa de injecao de DLLs**. Faça isso somente no seu cliente de teste. O repositorio nao inclui esse programa de injecao nem instrucoes para contornar protecoes do cliente.
3. Para a demonstracao de UI, garanta que os controles referenciados em `maindll_config.hpp` existam na arvore XML carregada pelo cliente. A DLL nao modifica nem empacota arquivos `.PAK`.
4. Para a demonstracao de rede, configure mseu servidor de teste para reconhecer e responder aos opcodes de exemplo definidos em `custom_packets.cpp`. `0x7F01` e `0x7F02` sao valores demonstrativos, nao uma funcionalidade pronta em um servidor generico.
Pacote 0x7F01:
```c++
case 0x7F01: {
    std::cout << "[Game::0x7F01] Custom test packet received" << std::endl;

    Packet p;
    p.writeU16(0x7F02);
    p.writeU8(0X01);
    p.writeU16(0x1234);
    p.writeU32(0x11223344);
    p.writePangyaString("Hello from server!");
    sendPacket(p);
    break;
}
```

Pacote vindo do interceptador do cliente:
```c++
static Packet BuildC2STestPacket() {
    Packet p(CustomOpcodes::C2S_TEST);

    p.writeU8(0x01)
     .writeU16(0x1234)
     .writeU32(0x11223344)
     .writePangyaString("hello server");

    return p;
}
```

Pacote que o interceptador vai retornar pro cliente (envio e espera pela resposta):
```c++
// Aqui tem o envio para o server e espera a resposta, enquanto ela nao chega, 
// uma janela custon para esperar a resposta do server aparece.
static void OnCustomSendClicked(void* /*lobby*/) {
    Packet packet = BuildC2STestPacket();

    if (!packet.valid()) {
        EngineLog("[CUSTOM PACKET] Falha montando 0x%04X: %s\n", packet.opcode(), packet.errorText());
        QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, "Failed to build custom packet.");
        return;
    }

    // A engine abre o Wait, envia o packet generico e aguarda 0x7F02.
    if (!BeginPacketTransaction(packet, CustomOpcodes::S2C_TEST, "Wait", "Waiting for server's response.")) {
        QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, "Another custom transaction is already active.");
    }
}
```

5. Inicio o cliente nesse ambiente autorizado e confiro `pangya_packets.log` no diretorio de trabalho do processo.

### Teclas de diagnostico
Essas teclas são disponibilizadas e integradas ao cliente do pangya pela DLL, elas dão o poder de testar algums coisas, como:

| Tecla | Acao |
| --- | --- |
| `F8` | Executa o mesmo envio demonstrativo do botao **Send** e inicia uma transacao request/response. |
| `F9` | Atualiza e exibe localmente o painel custom da UI. |
| `F10` | Alterna o dump detalhado dos pacotes recebidos. |
| `F11` | Alterna o dialogo de espera para diagnostico visual. |
| `F12` | Registra contadores e timestamps dos hooks para diagnosticar o lifecycle. |

São ações que os botões ja fazem mas é um teste para saber que da para por inputs novos no cliente.


## Como o fluxo funciona

1. `DllMain` inicia `MainThread`; nela inicializa as travas, o TLS e o arquivo de log.
2. Resolve as rotinas do cliente como `base do modulo + RVA` e instala os hooks com MinHook.
3. No envio, registra o pacote observado e, quando a API custom solicita, entrega a payload a `WSendPacket` nativo.
4. No receive, o hook adia o processamento ate o retorno da rotina original, identifica o opcode/payload decodificado e procura um handler registrado.
5. Os handlers de rede podem agendar alteracoes de UI; `LobbyUpdate` aplica essas acoes no thread da interface.
6. As transacoes aguardam a resposta esperada, o erro do handler ou o timeout; a geracao de sessao invalida trabalho de um lobby anterior.

## Criar ou adaptar um handler custom

Eu uso `custom_packets.cpp` como ponto de extensao aqui, então:

1. Defino um opcode e um builder que escreve somente o payload usando `Packet`.
2. Se espero uma resposta, implemento um handler com `PacketReader`; valido cada leitura e retorno `false` se o payload estiver incompleto ou invalido.
3. Registro o handler na tabela `kIncomingHandlers`.
4. Para iniciar a acao por botao, associo o nome XML e o callback em `kButtonBindings`.
5. Uso `BeginPacketTransaction()` quando a acao depende de uma resposta e as funcoes `QueueUi...()` para atualizar a interface a partir do handler de rede.

Mantenho o opcode separado dos bytes do payload: nao o escrevo novamente no payload sem que o formato especifico da aplicacao exija isso. Meus exemplos atuais servem apenas para demonstracao; desenvolvo e testo a implementacao correspondente no servidor e os controles XML no meu ambiente.

## Compatibilidade e cuidados

- Eu mantenho os RVAs e offsets alinhados ao executavel USA GB852.00 unpacked; um endereco errado pode causar falha ou comportamento indefinido, muitas das vezes o cliente fecha sozinho jogando uma exception no log do cliente com o trace da memória.
- Se atualizar o cliente ou trocar de regiao/distribuicao, revise as estruturas e chamadas internas antes de usar a DLL.
- Compile o hook para x86 SEMPRE; uma DLL x64 nao e compativel com esse alvo e faz o cliente fechar com exception e o trace de memoria no log.
- Os dumps de rede podem conter dados da sessao, entao mantenha os logs privados e remova-os se for compartilhar alguma coisa.
- Nao envie os opcodes demonstrativos a um servidor que nao esteja configurado para trata-los (Obviamente nao vai dar certo e vai ficar preso na tela de de waiting infinitamente, a menos que você feche com os botões de debug presentes na dll ou, no pior dos casos, travar o cliente todo e fechar sozinho).

## Desenvolvimento
Alguns protocolos, funções de memoria e controle de pacotes eu fiz na mão com o que eu já sabia, funções relacionadas ao ProjectG.exe já com unpack eu usei Claude Code junto do projeto REA(Reverse Engineer Anything) pra agiliziar as coisas.
