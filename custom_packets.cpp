#include "pch.h"
#include "maindll_config.hpp"
#include "custom_packets.hpp"

#include <cstdio>
#include <cstring>

// ESTE E O ARQUIVO QUE VOCE NORMALMENTE EDITA PARA CRIAR NOVOS PACOTES.
//
// Regra:
//   1) declare o opcode;
//   2) crie uma funcao Build...() para montar o request;
//   3) se houver resposta do servidor, crie Handle...();
//   4) registre o opcode recebido em kIncomingHandlers;
//   5) se um botao XML iniciar a acao, registre-o em kButtonBindings.
//
// A engine (dllmain.cpp) continua igual. Ela cuida de:
//   - WSendPacket nativo;
//   - PacketDispatch;
//   - crypto/framing original;
//   - hook de receive;
//   - dispatch por opcode;
//   - thread da UI;
//   - wait/timeout da transacao.
namespace CustomOpcodes {
    constexpr uint16_t C2S_TEST = 0x7F01;
    constexpr uint16_t S2C_TEST = 0x7F02;
}

// HELPERS LOCAIS
// Copia uma mensagem de erro para o buffer do handler, truncando se necessario.
static bool SetHandlerError(char* destination, size_t destinationSize, const char* text) {
    if (!destination || destinationSize == 0) return false;

    destination[0] = '\0';
    if (!text) return true;

    strncpy_s(destination, destinationSize, text, _TRUNCATE);
    return true;
}


// CONSTRUCAO DOS PACOTES C2S
// ----------------------------------------------------------------------------
// Observe que o opcode entra no construtor:
//
//     Packet p(CustomOpcodes::C2S_TEST);
//
// e NAO em p.writeU16(opcode). Isso espelha o WSendPacket nativo do ProjectG,
// cujo construtor recebe o opcode separadamente do payload.
//
// Monta um pacote de teste com campos de exemplo usando a classe Packet.
static Packet BuildC2STestPacket() {
    Packet p(CustomOpcodes::C2S_TEST);

    p.writeU8(0x01)
     .writeU16(0x1234)
     .writeU32(0x11223344)
     .writePangyaString("hello server");

    return p;
}

// Exemplo de um segundo packet. Para usar, basta definir um opcode real e
// registrar seu handler/callback como nos exemplos abaixo.
//
// static Packet BuildAnotherPacket(uint32_t uid, const char* message) {
//     Packet p(0x7F03);
//     p.writeU32(uid)
//      .writePangyaString(message);
//     return p;
// }


// HANDLERS DOS PACOTES S2C
// ----------------------------------------------------------------------------
// Estes handlers executam no RECEIVE/NETWORK THREAD.
// Portanto:
//   - PODEM ler o PacketReader;
//   - PODEM chamar QueueUi...();
//   - PODEM chamar QueuePacket() se precisarem responder;
//   - NAO devem chamar a UI nativa diretamente;
//   - NAO devem chamar SendPacket() diretamente.
// 
// Le os campos esperados do exemplo e agenda a atualizacao do painel da UI.
static bool HandleS2CTest(PacketReader& packet, char* errorText, size_t errorTextSize) {
    uint8_t command = 0;
    uint16_t value16 = 0;
    uint32_t value32 = 0;
    char text[CUSTOM_TEXT_MAX]{};

    if (!packet.readU8(command)) {
        SetHandlerError(errorText, errorTextSize,
            "Resposta 0x7F02 invalida: falta command.");
        return false;
    }

    if (!packet.readU16(value16)) {
        SetHandlerError(errorText, errorTextSize,
            "Resposta 0x7F02 invalida: falta value16.");
        return false;
    }

    if (!packet.readU32(value32)) {
        SetHandlerError(errorText, errorTextSize,
            "Resposta 0x7F02 invalida: falta value32.");
        return false;
    }

    if (!packet.readPangyaString(text, sizeof(text))) {
        SetHandlerError(errorText, errorTextSize,
            "Resposta 0x7F02 invalida: PangyaString incorreta.");
        return false;
    }

    EngineLog(
        "[CUSTOM PACKET] 0x%04X command=%u value16=0x%04X value32=0x%08X text=\"%s\"\n",
        packet.opcode(),
        static_cast<unsigned>(command),
        static_cast<unsigned>(value16),
        static_cast<unsigned>(value32),
        text
    );

    // Nao toca na UI aqui. Apenas agenda a alteracao para o LobbyUpdate.
    QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, text);
    QueueUiShowWindow(UI_NAME_CUSTOM_PANEL);

    return true;
}


// CALLBACKS DOS BOTOES XML
// ----------------------------------------------------------------------------
// Estes callbacks sao chamados pelo hook generico de RFButton::OnLButtonUp.
// Eles executam no contexto da UI.
// 
// Abre o painel custom e apresenta o texto inicial.
static void OnCustomOpenClicked(void* /*lobby*/) {
    QueueUiShowWindow(UI_NAME_CUSTOM_PANEL);
    QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, "Ready. Press Send to test.");
}

// Fecha o painel custom sem alterar a arvore XML.
static void OnCustomCloseClicked(void* /*lobby*/) {
    QueueUiHideWindow(UI_NAME_CUSTOM_PANEL);
}

// Constroi o pacote demonstrativo e inicia o ciclo request/resposta.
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

// REGISTRO DE OPCODES RECEBIDOS
// ----------------------------------------------------------------------------
// Para um novo S2C voce adiciona UMA linha aqui.
// A engine procura automaticamente o handler pelo opcode.
static const IncomingPacketHandler kIncomingHandlers[] = {
    {
        CustomOpcodes::S2C_TEST,
        "S2C_TEST",
        &HandleS2CTest
    }
};

// Retorna a tabela de handlers de resposta e sua quantidade de entradas.
const IncomingPacketHandler* GetCustomIncomingPacketHandlers(size_t& count) {
    count = sizeof(kIncomingHandlers) / sizeof(kIncomingHandlers[0]);
    return kIncomingHandlers;
}

// REGISTRO DE BOTOES XML
// ----------------------------------------------------------------------------
// Para um novo BUTTON XML voce adiciona UMA linha aqui.
// Nao precisa alterar HookButtonLButtonUp nem criar outro hook.
static const CustomButtonBinding kButtonBindings[] = {
    {
        UI_NAME_CUSTOM_OPEN_BUTTON,
        "btn_custom_open",
        &OnCustomOpenClicked
    },
    {
        UI_NAME_CUSTOM_SEND_BUTTON,
        "btn_custom_send",
        &OnCustomSendClicked
    },
    {
        UI_NAME_CUSTOM_CLOSE_BUTTON,
        "btn_custom_close",
        &OnCustomCloseClicked
    }
};

// Retorna os botoes XML vinculados aos callbacks deste modulo.
const CustomButtonBinding* GetCustomButtonBindings(size_t& count) {
    count = sizeof(kButtonBindings) / sizeof(kButtonBindings[0]);
    return kButtonBindings;
}

// Dispara o mesmo callback de envio usado pelo botao de teste.
void RunCustomPacketHotkeyTest() {
    OnCustomSendClicked(nullptr);
}
