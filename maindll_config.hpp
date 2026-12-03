#pragma once

#include <Windows.h>
#include <cstdint>
#include <cstdlib>
#include <cstddef>
#include "MinHook.h"

// LIMITES GERAIS DA ENGINE
constexpr uint32_t MAX_REASONABLE_PACKET_SIZE = 0x10000;
constexpr uint32_t MAX_PACKET_DUMP_BYTES = 512;
constexpr size_t CUSTOM_TEXT_MAX = 512;
constexpr size_t CUSTOM_UI_CONTROL_NAME_MAX = 96;
constexpr size_t CUSTOM_SEND_QUEUE_CAPACITY = 64;
constexpr size_t CUSTOM_UI_QUEUE_CAPACITY = 64;
constexpr size_t MAX_UI_EVENTS_PER_FRAME = 8;
constexpr size_t MAX_CUSTOM_BUTTON_BINDINGS = 32;
constexpr DWORD CUSTOM_TRANSACTION_TIMEOUT_MS = 15000;

// Lifecycle do lobby/UI.
// O cliente destroi e recria a arvore de UI ao deslogar/relogar sem encerrar
// o processo. O allocator pode reutilizar exatamente o mesmo endereco do lobby,
// portanto comparar somente ponteiros nao e suficiente para detectar nova sessao.
constexpr DWORD CUSTOM_LOBBY_SESSION_GAP_MS = 2000;

// Revalida periodicamente os ponteiros dos BUTTONs XML. Isso evita manter
// ponteiros para controles destruidos quando a arvore visual e recriada.
constexpr DWORD CUSTOM_UI_CACHE_REVALIDATE_MS = 250;

// RVAs do ProjectG.exe USA GB852.00 (ImageBase original: 0x00400000).
// O executavel unpacked pode estar renomeado para ProjectG.exe; as RVAs nao
// mudam por causa do nome do arquivo. Elas dependem do binario exato da versao.


// SEND / WSendPacket
constexpr uintptr_t RVA_SEND_CORE = 0x00093060;
constexpr uintptr_t RVA_PACKET_CTOR = 0x0063BE80;
constexpr uintptr_t RVA_PACKET_DTOR = 0x0063BC70;
constexpr uintptr_t RVA_WRITE_RAW = 0x0063B5F0;
constexpr uintptr_t RVA_PACKET_DISPATCH = 0x0063B2E0;

// RECEIVE
constexpr uintptr_t RVA_RECV_DECODE_WRAPPER = 0x0063B760;
constexpr uintptr_t RVA_RECV_DECODE_IMPL = 0x001AAB60;

// UI / Lobby
constexpr uintptr_t RVA_LOBBY_UPDATE = 0x001FDAB0;
constexpr uintptr_t RVA_UI_FIND_CHILD = 0x00008430;
constexpr uintptr_t RVA_UI_LABEL_SET_TEXT = 0x00022420;
constexpr uintptr_t RVA_GAME_WSTRING_CTOR_Z = 0x0000AFF0;
constexpr uintptr_t RVA_GAME_WSTRING_DTOR = 0x0000B050;
constexpr uintptr_t RVA_RT_DYNAMIC_CAST = 0x00826798;
constexpr uintptr_t RVA_RTTI_RFWND = 0x00A0F324;
constexpr uintptr_t RVA_RTTI_RFLABEL = 0x00A0F550;

// UI - janelas nativas
constexpr uintptr_t RVA_UI_ENABLE_WINDOW = 0x00008B50;
constexpr uintptr_t RVA_UI_IS_WINDOW_VISIBLE = 0x00009920;
constexpr uintptr_t RVA_UI_SHOW_WINDOW = 0x00009970;
constexpr uintptr_t RVA_UI_SHOW_MODAL = 0x00009C00;
constexpr uintptr_t RVA_UI_BUTTON_LBUTTON_UP = 0x00024130;


// NOMES DOS CONTROLES XML ATUAIS
// ----------------------------------------------------------------------------
// Estes nomes podem continuar aqui. O arquivo custom_packets.cpp apenas os usa.
static constexpr wchar_t UI_NAME_CUSTOM_WAIT[] = L"wnd_custom_wait";
static constexpr wchar_t UI_NAME_CUSTOM_WAIT_TITLE[] = L"label_custom_wait_title";
static constexpr wchar_t UI_NAME_CUSTOM_WAIT_MESSAGE[] = L"label_custom_wait_message";
static constexpr wchar_t UI_NAME_CUSTOM_WAIT_CANCEL[] = L"btn_custom_wait_cancel";

static constexpr wchar_t UI_NAME_CUSTOM_PANEL[] = L"wnd_custom_panel";
static constexpr wchar_t UI_NAME_CUSTOM_TITLE[] = L"label_custom_title";
static constexpr wchar_t UI_NAME_CUSTOM_RESPONSE[] = L"label_custom_response";

static constexpr wchar_t UI_NAME_CUSTOM_OPEN_BUTTON[] = L"btn_custom_open";
static constexpr wchar_t UI_NAME_CUSTOM_SEND_BUTTON[] = L"btn_custom_send";
static constexpr wchar_t UI_NAME_CUSTOM_CLOSE_BUTTON[] = L"btn_custom_close";


// WReceivedPacket OFFSETS
constexpr uintptr_t RECV_WRAPPER_IMPL_OFFSET = 0x04;
constexpr uintptr_t RECV_IMPL_BUFFER_OFFSET = 0x04;
constexpr uintptr_t RECV_IMPL_CURSOR_OFFSET = 0x0C;
constexpr uintptr_t RECV_IMPL_LENGTH_OFFSET = 0x18;
constexpr uint32_t EXPECTED_RECV_CURSOR = 1;


// API NATIVA DE WSendPacket
using PacketCtorFn = void* (__thiscall*)(void* packet, uint32_t opcode);
using PacketDtorFn = void(__thiscall*)(void* packet);
using PacketWriteRawFn = void(__thiscall*)(void* packet, const void* data, uint32_t length);
using PacketDispatchFn = void(__thiscall*)(void* packet, uint32_t networkType);


// VIEWS DE REDE
struct OutgoingPacketView {
    uint8_t* buffer;
    uint32_t length;
    uint16_t opcode;
};

struct IncomingPacketView {
    void* packet;
    uintptr_t impl;
    const uint8_t* buffer;
    uint32_t cursor;
    uint32_t length;
    bool decodedLayout;
    uint16_t opcode;
    const uint8_t* payload;
    uint32_t payloadLength;
};


// UI NATIVA DO PROJECTG
struct GameWString {
    union {
        wchar_t localBuffer[8];
        wchar_t* heapPointer;
    } storage;

    uint32_t size;
    uint32_t capacity;
};
static_assert(sizeof(GameWString) == 0x18, "GameWString precisa ter 0x18 bytes");

using GameWStringCtorZFn = GameWString * (__thiscall*)(GameWString*, const wchar_t*);
using GameWStringDtorFn = void(__thiscall*)(GameWString*);
using UiFindChildFn = void* (__thiscall*)(void*, const GameWString*);
using RuntimeDynamicCastFn = void* (__cdecl*)(void*, long, void*, void*, int);
using UiLabelSetTextFn = void(__thiscall*)(void*, const GameWString*);
using UiEnableWindowFn = void(__thiscall*)(void*, bool);
using UiIsWindowVisibleFn = bool(__thiscall*)(void*, bool);
using UiShowWindowFn = void(__thiscall*)(void*, bool);
using UiShowModalFn = void(__thiscall*)(void*);
