#pragma once

#include <cstdint>
#include <cstddef>
#include "packet.hpp"

// API QUE A ENGINE OFERECE PARA OS PACOTES CUSTOM
// ----------------------------------------------------------------------------
// custom_packets.cpp usa apenas esta API. Ele nao precisa saber como MinHook,
// WSendPacket, receive hook, crypto ou a fila de UI funcionam internamente.
enum class NetworkType : uint32_t {
    Game = 0,
    MSN = 1,
    Login = 3,
    Rank = 4
};

// Handler de um opcode recebido.
// Retorne true quando o payload foi lido/processado com sucesso.
// Retorne false quando o pacote estiver malformado e escreva uma mensagem em
// errorText (quando possivel).
using IncomingPacketHandlerFn = bool(*)(
    PacketReader& packet,
    char* errorText,
    size_t errorTextSize
);

struct IncomingPacketHandler {
    uint16_t opcode;
    const char* debugName;
    IncomingPacketHandlerFn handler;
};

// Callback de um BUTTON do XML. O hook generico resolve o controle por nome e
// chama o callback quando o RFButton correspondente recebe OnLButtonUp.
using CustomButtonCallbackFn = void(*)(void* lobby);

struct CustomButtonBinding {
    const wchar_t* xmlControlName;
    const char* debugName;
    CustomButtonCallbackFn callback;
};

// SEND GENERICO
// SendPacket:
//   envia AGORA. Use em callbacks da UI / game thread.
//
// QueuePacket:
//   apenas copia o Packet para uma fila. Pode ser usado quando voce esta em
//   outro thread, inclusive dentro de um handler de RECEIVE.
// ---------------------------------------------------------------------------
// Envia imediatamente se a chamada estiver na thread de UI registrada.
bool SendPacket(const Packet& packet, NetworkType network = NetworkType::Game);
// Agenda o pacote para envio posterior pelo fluxo de rede do cliente.
bool QueuePacket(const Packet& packet, NetworkType network = NetworkType::Game);

// TRANSACAO GENERICA request -> wait -> response
// Isso aqui faz um packet para uma janela de espera customizada, e espera o pacote de resposta com o opcode esperado.
// ---------------------------------------------------------------------------
// Inicia uma transacao exclusiva, exibe a espera e acompanha resposta ou timeout.
bool BeginPacketTransaction(
    const Packet& request,
    uint16_t expectedResponseOpcode,
    const char* waitTitle = "Wait",
    const char* waitMessage = "Waiting for server's response.",
    NetworkType network = NetworkType::Game
);


// FILA GENERICA DE UI
// Estes helpers NAO manipulam a UI no receive thread. Eles copiam a ordem para
// a fila e a engine aplica no LobbyUpdate, que e o thread correto da UI.
// ---------------------------------------------------------------------------
// Agenda a substituicao do texto de um controle de label identificado pelo XML.
bool QueueUiSetLabelText(const wchar_t* controlName, const char* utf8Text);
// Agenda a exibicao do controle XML indicado.
bool QueueUiShowWindow(const wchar_t* controlName);
// Agenda o ocultamento do controle XML indicado.
bool QueueUiHideWindow(const wchar_t* controlName);
// Agenda a alteracao do estado habilitado/desabilitado do controle.
bool QueueUiEnableWindow(const wchar_t* controlName, bool enabled);
// Agenda a exibicao modal do controle XML indicado.
bool QueueUiShowModal(const wchar_t* controlName);

// Log opcional para o modulo custom.
// Encaminha uma mensagem formatada ao logger compartilhado da DLL.
void EngineLog(const char* format, ...);
