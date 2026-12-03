#include "pch.h"
#include "maindll_config.hpp"
#include "custom_api.hpp"
#include "custom_packets.hpp"
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#pragma comment(lib, "./MinHook.x86.lib")

// BUILD
#if !defined(_M_IX86)
#error Esta DLL foi escrita especificamente para ProjectG x86 / Win32.
#endif

// CORE / BASE ADDRESS
// Retorna o endereco base do executavel principal carregado no processo.
static uintptr_t GameBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
// Converte um RVA conhecido em um ponteiro tipado dentro do cliente.
template <typename T> static T GameFunction(uintptr_t rva) { return reinterpret_cast<T>(GameBase() + rva); }

// GLOBALS DA ENGINE
static FILE *g_log = nullptr;
static CRITICAL_SECTION g_logLock;
static bool g_logLockInitialized = false;
static volatile LONG g_verboseIncomingLog = 0;
static volatile LONG g_uiThreadId = 0;
static volatile LONG g_uiProcessing = 0;
static volatile LONG g_customWaitDiagnosticToggleRequested = 0;
static volatile LONG g_buttonHookInstalled = 0;
static volatile LONG g_customPacketInProgress = 0;

// Geração lógica da sessao. MinHook continua instalado durante toda a vida do
// processo; o que muda no relog sao os OBJETOS runtime (lobby, botoes, rede).
// Cada nova geração invalida trabalhos enfileirados da sessão anterior.
static volatile LONG g_sessionGeneration = 1;

// Diagnostico: prova se os hooks de codigo continuam sendo chamados depois de
// um logout/login sem fechar o processo.
static volatile LONG g_sendHookHitCount = 0;
static volatile LONG g_recvHookHitCount = 0;
static volatile LONG g_lastSendHookTick = 0;
static volatile LONG g_lastRecvHookTick = 0;

// Estado pertencente exclusivamente ao ciclo do lobby/UI.
static void *g_cachedLobby = nullptr;
static DWORD g_lastLobbyUpdateTick = 0;
static DWORD g_lastButtonCacheValidationTick = 0;

// WSendPacket nativo
static PacketCtorFn g_packetCtor = nullptr;
static PacketDtorFn g_packetDtor = nullptr;
static PacketWriteRawFn g_packetWriteRaw = nullptr;
static PacketDispatchFn g_packetDispatch = nullptr;

// UI nativa
static GameWStringCtorZFn g_gameWStringCtorZ = nullptr;
static GameWStringDtorFn g_gameWStringDtor = nullptr;
static UiFindChildFn g_uiFindChild = nullptr;
static RuntimeDynamicCastFn g_runtimeDynamicCast = nullptr;
static UiLabelSetTextFn g_uiLabelSetText = nullptr;
static UiEnableWindowFn g_uiEnableWindow = nullptr;
static UiIsWindowVisibleFn g_uiIsWindowVisible = nullptr;
static UiShowWindowFn g_uiShowWindow = nullptr;
static UiShowModalFn g_uiShowModal = nullptr;
static void *g_rttiRFWnd = nullptr;
static void *g_rttiRFLabel = nullptr;

// LOGGER
// Serializa uma mensagem formatada no arquivo de log compartilhado.
static void LogV(const char *format, va_list args) {
    if (!g_log || !format) return;

    if (g_logLockInitialized) EnterCriticalSection(&g_logLock);
    vfprintf(g_log, format, args);
    fflush(g_log);
    if (g_logLockInitialized) LeaveCriticalSection(&g_logLock);
}

// Prepara uma lista variadica e a encaminha para LogV.
static void Log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    LogV(format, args);
    va_end(args);
}

// Disponibiliza o logger da engine para os modulos custom.
void EngineLog(const char *format, ...) {
    va_list args;
    va_start(args, format);
    LogV(format, args);
    va_end(args);
}

// STRING / MEMORY UTILS
// Copia texto estreito sem ultrapassar o destino e sempre o termina em NUL.
static bool CopyCustomText(char *destination, size_t destinationSize, const char *source) {
    if (!destination || destinationSize == 0) return false;
    destination[0] = '\0';
    if (!source) return true;

    const size_t length = std::strlen(source);
    if (length >= destinationSize) return false;

    if (length != 0) std::memcpy(destination, source, length);
    destination[length] = '\0';
    return true;
}

// Copia texto wide com limite de caracteres e terminacao explicita.
static bool CopyWideText(wchar_t *destination, size_t destinationCount, const wchar_t *source) {
    if (!destination || destinationCount == 0) return false;
    destination[0] = L'\0';
    if (!source) return true;

    const size_t length = std::wcslen(source);
    if (length >= destinationCount) return false;

    if (length != 0) std::memcpy(destination, source, length * sizeof(wchar_t));
    destination[length] = L'\0';
    return true;
}

// Converte UTF-8 para wide e tenta a pagina de codigo local como fallback.
static bool ConvertCustomTextToWide(const char *source, wchar_t *destination, int destinationCount) {
    if (!destination || destinationCount <= 0) return false;
    destination[0] = L'\0';
    if (!source) return true;

    int converted = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source, -1, destination, destinationCount);
    if (converted > 0) return true;

    destination[0] = L'\0';
    converted = MultiByteToWideChar(CP_ACP, 0, source, -1, destination, destinationCount);

    return converted > 0;
}

// Confere, via VirtualQuery, se toda a faixa esta comprometida e acessivel.
static bool IsReadableMemory(const void *address, size_t size) {
    if (!address || size == 0) return false;

    uintptr_t begin = reinterpret_cast<uintptr_t>(address);
    uintptr_t end = begin + size;
    if (end < begin) return false;

    uintptr_t current = begin;
    while (current < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void *>(current), &mbi, sizeof(mbi)) == 0) return false;

        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_NOACCESS) || (mbi.Protect & PAGE_GUARD)) { return false; }

        uintptr_t regionBegin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        uintptr_t regionEnd = regionBegin + mbi.RegionSize;

        if (regionEnd < regionBegin || regionEnd <= current) return false;
        current = regionEnd;
    }

    return true;
}

// WSendPacket - RESOLUCAO DA API NATIVA
// Resolve os enderecos das rotinas nativas usadas para construir e despachar.
static bool ResolvePacketFunctions() {
    g_packetCtor = GameFunction<PacketCtorFn>(RVA_PACKET_CTOR);
    g_packetDtor = GameFunction<PacketDtorFn>(RVA_PACKET_DTOR);
    g_packetWriteRaw = GameFunction<PacketWriteRawFn>(RVA_WRITE_RAW);
    g_packetDispatch = GameFunction<PacketDispatchFn>(RVA_PACKET_DISPATCH);

    if (!g_packetCtor || !g_packetDtor || !g_packetWriteRaw || !g_packetDispatch) {
        Log("[ERROR] Falha resolvendo API de WSendPacket.\n");
        return false;
    }

    Log("[INFO] WSendPacket API generica resolvida.\n");
    return true;
}

// Struct de tamanho fixo para alocacao local de WSendPacket. O tamanho real
// do objeto nativo e maior, mas o suficiente para a construcao e envio.
struct alignas(16) LocalWSendPacket {
    uint8_t data[0x20];
};

// DUMP DE SEND
// Extrai buffer, tamanho e opcode do wrapper de pacote de saida do cliente.
static bool GetOutgoingPacketView(void *packet, OutgoingPacketView &view) {
    if (!packet || !IsReadableMemory(packet, 0x0C)) return false;

    uintptr_t wrapper = reinterpret_cast<uintptr_t>(packet);
    uintptr_t impl = 0;
    std::memcpy(&impl, reinterpret_cast<void *>(wrapper + 0x04), sizeof(impl));

    if (!impl || !IsReadableMemory(reinterpret_cast<void *>(impl), 0x10)) return false;

    uint8_t *buffer = nullptr;
    uint32_t length = 0;

    std::memcpy(&buffer, reinterpret_cast<void *>(impl + 0x04), sizeof(buffer));
    std::memcpy(&length, reinterpret_cast<void *>(impl + 0x0C), sizeof(length));

    if (!buffer || length < 7 || length > MAX_REASONABLE_PACKET_SIZE || !IsReadableMemory(buffer, length)) return false;

    uint16_t opcode = 0;
    std::memcpy(&opcode, buffer + 5, sizeof(opcode));

    view.buffer = buffer;
    view.length = length;
    view.opcode = opcode;
    return true;
}

// Escreve no log os bytes do pacote de saida, limitando o dump configurado.
static void DumpOutgoing(void *packet) {
    OutgoingPacketView view{};
    if (!GetOutgoingPacketView(packet, view)) return;

    const uint32_t dumpLength = view.length > MAX_PACKET_DUMP_BYTES ? MAX_PACKET_DUMP_BYTES : view.length;

    if (g_logLockInitialized) EnterCriticalSection(&g_logLock);
    if (g_log) {
        fprintf(g_log, "\n[SEND] opcode=%04X length=%u\n", view.opcode, view.length);

        for (uint32_t i = 0; i < dumpLength; ++i) {
            fprintf(g_log, "%02X ", view.buffer[i]);
            if (((i + 1) % 16) == 0) fprintf(g_log, "\n");
        }

        if (dumpLength < view.length) fprintf(g_log, "\n... SEND dump truncado ...");
        fprintf(g_log, "\n");
        fflush(g_log);
    }

    if (g_logLockInitialized) LeaveCriticalSection(&g_logLock);
}

// SEND GENERICO
// ----------------------------------------------------------------------------
// A unica funcao que conhece WSendPacket e esta.
// Packet contem somente opcode + payload proprio da DLL.
// Aqui o payload e copiado para um WSendPacket nativo e o ProjectG faz todo o
// restante: framing, crypto e socket.
//
// Entrega um payload valido a API nativa, que cuida do restante do envio.
static bool SendPacketNative(const Packet &packet, NetworkType network) {
    if (!g_packetCtor || !g_packetDtor || !g_packetWriteRaw || !g_packetDispatch) {
        Log("[PACKET ENGINE] API de WSendPacket nao inicializada.\n");
        return false;
    }

    if (!packet.valid()) {
        Log("[PACKET ENGINE] Packet 0x%04X invalido: %s\n", packet.opcode(), packet.errorText());
        return false;
    }

    if (packet.size() > 0xFFFFu) {
        Log("[PACKET ENGINE] Payload de 0x%04X excede 65535 bytes.\n", packet.opcode());
        return false;
    }

    LocalWSendPacket nativePacket{};

    Log("\n[PACKET ENGINE] Enviando opcode=0x%04X payload=%u\n", packet.opcode(), static_cast<unsigned>(packet.size()));

    if (!g_packetCtor(&nativePacket, packet.opcode())) {
        Log("[PACKET ENGINE] PacketCtor retornou NULL.\n");
        return false;
    }

    if (packet.size() != 0) { g_packetWriteRaw(&nativePacket, packet.data(), static_cast<uint32_t>(packet.size())); }

    g_packetDispatch(&nativePacket, static_cast<uint32_t>(network));

    g_packetDtor(&nativePacket);

    Log("[PACKET ENGINE] Opcode 0x%04X enviado.\n", packet.opcode());
    return true;
}

// Impede envios custom simultaneos e libera a trava apos a chamada.
static bool SendPacketGuarded(const Packet &packet, NetworkType network) {
    if (InterlockedCompareExchange(&g_customPacketInProgress, 1, 0) != 0) {
        Log("[PACKET ENGINE] Outro SEND custom ja esta em andamento. opcode=0x%04X\n", packet.opcode());
        return false;
    }

    const bool ok = SendPacketNative(packet, network);
    InterlockedExchange(&g_customPacketInProgress, 0);
    return ok;
}

// Envia diretamente apenas quando a chamada ocorre na thread de UI registrada.
bool SendPacket(const Packet &packet, NetworkType network) {
    const LONG uiThreadId = InterlockedCompareExchange(&g_uiThreadId, 0, 0);

    if (uiThreadId != 0 && static_cast<DWORD>(uiThreadId) != GetCurrentThreadId()) {
        Log("[PACKET ENGINE] SendPacket(0x%04X) chamado fora da UI thread. "
            "Use QueuePacket() nesse contexto.\n",
            packet.opcode());
        return false;
    }

    return SendPacketGuarded(packet, network);
}

// FILA GENERICA DE SEND
struct SendQueueItem {
    Packet packet;
    NetworkType network = NetworkType::Game;
    uint32_t transactionId = 0;
    LONG sessionGeneration = 0;
};

static SendQueueItem g_sendQueue[CUSTOM_SEND_QUEUE_CAPACITY];
static size_t g_sendQueueHead = 0;
static size_t g_sendQueueTail = 0;
static size_t g_sendQueueCount = 0;
static CRITICAL_SECTION g_sendQueueLock;
static bool g_sendQueueLockInitialized = false;
static volatile LONG g_droppedSendRequests = 0;

// Valida e registra um pacote na fila circular, associando-o a sessao atual.
static bool QueuePacketInternal(const Packet &packet, NetworkType network, uint32_t transactionId) {
    if (!g_sendQueueLockInitialized || !packet.valid()) return false;

    SendQueueItem item{};
    item.packet = packet;
    item.network = network;
    item.transactionId = transactionId;
    item.sessionGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

    bool queued = false;

    EnterCriticalSection(&g_sendQueueLock);

    if (g_sendQueueCount < CUSTOM_SEND_QUEUE_CAPACITY) {
        g_sendQueue[g_sendQueueTail] = item;
        g_sendQueueTail = (g_sendQueueTail + 1) % CUSTOM_SEND_QUEUE_CAPACITY;
        ++g_sendQueueCount;
        queued = true;
    }

    LeaveCriticalSection(&g_sendQueueLock);

    if (!queued) {
        InterlockedIncrement(&g_droppedSendRequests);
        Log("[PACKET QUEUE] Fila cheia. 0x%04X descartado.\n", packet.opcode());
        return false;
    }

    Log("[PACKET QUEUE] 0x%04X agendado.\n", packet.opcode());
    return true;
}

// Agenda um pacote sem associar uma transacao request/response.
bool QueuePacket(const Packet &packet, NetworkType network) { return QueuePacketInternal(packet, network, 0); }

// Retira o proximo item da fila de forma sincronizada.
static bool TryPopQueuedPacket(SendQueueItem &item) {
    if (!g_sendQueueLockInitialized) return false;

    bool found = false;
    EnterCriticalSection(&g_sendQueueLock);

    if (g_sendQueueCount != 0) {
        item = g_sendQueue[g_sendQueueHead];
        g_sendQueueHead = (g_sendQueueHead + 1) % CUSTOM_SEND_QUEUE_CAPACITY;
        --g_sendQueueCount;
        found = true;
    }

    LeaveCriticalSection(&g_sendQueueLock);
    return found;
}

// TRANSACAO GENERICA
// ----------------------------------------------------------------------------
// Nao existe mais CustomPacketData com command/value16/value32/text.
// A transacao armazena um Packet pronto, independente do layout dele.
enum class CustomTransactionPhase : uint8_t {
    Idle = 0,
    NeedShowWait,
    WaitingForSend,
    InFlight,
    NeedCloseSuccess,
    NeedCloseFailure
};

struct CustomTransactionContext {
    CustomTransactionPhase phase = CustomTransactionPhase::Idle;
    uint32_t id = 0;
    uint16_t expectedResponseOpcode = 0;
    LONG sessionGeneration = 0;
    Packet request;
    NetworkType network = NetworkType::Game;
    DWORD beginTick = 0;
    DWORD sentTick = 0;
    char waitTitle[64]{};
    char waitMessage[256]{};
    char failureText[CUSTOM_TEXT_MAX]{};
};

static CustomTransactionContext g_customTransaction{};
static CRITICAL_SECTION g_customTransactionLock;
static bool g_customTransactionLockInitialized = false;
static volatile LONG g_nextCustomTransactionId = 0;

// Consulta sob trava se existe uma transacao custom nao finalizada.
static bool IsCustomTransactionActive() {
    if (!g_customTransactionLockInitialized) return false;

    bool active = false;
    EnterCriticalSection(&g_customTransactionLock);
    active = g_customTransaction.phase != CustomTransactionPhase::Idle;
    LeaveCriticalSection(&g_customTransactionLock);
    return active;
}

// Registra uma solicitacao exclusiva e os dados da resposta/espera esperada.
bool BeginPacketTransaction(const Packet &request, uint16_t expectedResponseOpcode, const char *waitTitle, const char *waitMessage, NetworkType network) {
    if (!g_customTransactionLockInitialized) return false;

    if (!request.valid()) {
        Log("[TRANSACTION] Request 0x%04X invalido: %s\n", request.opcode(), request.errorText());
        return false;
    }

    LONG generatedId = InterlockedIncrement(&g_nextCustomTransactionId);
    if (generatedId == 0) { generatedId = InterlockedIncrement(&g_nextCustomTransactionId); }

    CustomTransactionContext next{};
    next.phase = CustomTransactionPhase::NeedShowWait;
    next.id = static_cast<uint32_t>(generatedId);
    next.expectedResponseOpcode = expectedResponseOpcode;
    next.sessionGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);
    next.request = request;
    next.network = network;
    next.beginTick = GetTickCount();

    if (!CopyCustomText(next.waitTitle, sizeof(next.waitTitle), waitTitle ? waitTitle : "Wait")) { strcpy_s(next.waitTitle, sizeof(next.waitTitle), "Wait"); }

    if (!CopyCustomText(next.waitMessage, sizeof(next.waitMessage), waitMessage ? waitMessage : "Waiting for server's response.")) {
        strcpy_s(next.waitMessage, sizeof(next.waitMessage), "Waiting for server's response.");
    }

    bool started = false;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.phase == CustomTransactionPhase::Idle) {
        g_customTransaction = next;
        started = true;
    }

    LeaveCriticalSection(&g_customTransactionLock);

    if (!started) {
        Log("[TRANSACTION] Ja existe uma transacao. request=0x%04X ignorado.\n", request.opcode());
        return false;
    }

    Log("\n[TRANSACTION] #%u request=0x%04X expected=0x%04X\n", next.id, request.opcode(), expectedResponseOpcode);
    return true;
}

// Copia o estado atual para leitura sem manter a trava durante o processamento.
static bool GetCustomTransactionSnapshot(CustomTransactionContext &snapshot) {
    if (!g_customTransactionLockInitialized) return false;

    EnterCriticalSection(&g_customTransactionLock);
    snapshot = g_customTransaction;
    LeaveCriticalSection(&g_customTransactionLock);

    return snapshot.phase != CustomTransactionPhase::Idle;
}

// Altera a fase apenas se id e fase atual ainda corresponderem.
static bool TransitionCustomTransactionPhase(uint32_t transactionId, CustomTransactionPhase expected, CustomTransactionPhase next) {
    if (!g_customTransactionLockInitialized) return false;

    bool changed = false;
    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.id == transactionId && g_customTransaction.phase == expected) {
        g_customTransaction.phase = next;
        changed = true;
    }

    LeaveCriticalSection(&g_customTransactionLock);
    return changed;
}

// Marca a transacao como enviada e inicia a contagem do timeout da resposta.
static void MarkCustomTransactionSent(uint32_t transactionId) {
    if (transactionId == 0 || !g_customTransactionLockInitialized) return;

    bool changed = false;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.id == transactionId && g_customTransaction.phase == CustomTransactionPhase::WaitingForSend) {
        g_customTransaction.phase = CustomTransactionPhase::InFlight;
        g_customTransaction.sentTick = GetTickCount();
        changed = true;
    }

    LeaveCriticalSection(&g_customTransactionLock);

    if (changed) { Log("[TRANSACTION] #%u enviada.\n", transactionId); }
}

// Agenda o encerramento com erro e guarda uma mensagem para a UI.
static void FailCustomTransaction(uint32_t transactionId, const char *reason) {
    if (!g_customTransactionLockInitialized) return;

    bool changed = false;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.id == transactionId && g_customTransaction.phase != CustomTransactionPhase::Idle) {
        g_customTransaction.phase = CustomTransactionPhase::NeedCloseFailure;

        if (!CopyCustomText(g_customTransaction.failureText, sizeof(g_customTransaction.failureText), reason ? reason : "Custom transaction failed")) {
            strcpy_s(g_customTransaction.failureText, sizeof(g_customTransaction.failureText), "Custom transaction failed");
        }

        changed = true;
    }

    LeaveCriticalSection(&g_customTransactionLock);

    if (changed) { Log("[TRANSACTION] #%u falhou: %s\n", transactionId, reason ? reason : "erro desconhecido"); }
}

// Falha a transacao ativa somente quando o opcode de resposta coincide.
static bool FailCustomTransactionForResponseOpcode(uint16_t responseOpcode, const char *reason) {
    if (!g_customTransactionLockInitialized) return false;

    uint32_t transactionId = 0;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.phase != CustomTransactionPhase::Idle && g_customTransaction.expectedResponseOpcode == responseOpcode) { transactionId = g_customTransaction.id; }

    LeaveCriticalSection(&g_customTransactionLock);

    if (transactionId == 0) return false;
    FailCustomTransaction(transactionId, reason);
    return true;
}

// Marca sucesso quando chega o opcode esperado pela transacao ativa.
static bool MarkCustomTransactionResponseReceived(uint16_t responseOpcode) {
    if (!g_customTransactionLockInitialized) return false;

    bool matched = false;
    uint32_t transactionId = 0;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.phase != CustomTransactionPhase::Idle && g_customTransaction.expectedResponseOpcode == responseOpcode) {
        transactionId = g_customTransaction.id;
        g_customTransaction.phase = CustomTransactionPhase::NeedCloseSuccess;
        matched = true;
    }

    LeaveCriticalSection(&g_customTransactionLock);

    if (matched) { Log("[TRANSACTION] #%u recebeu 0x%04X.\n", transactionId, responseOpcode); }

    return matched;
}

// Limpa o contexto apenas se ainda pertencer ao id informado.
static void ResetCustomTransaction(uint32_t transactionId) {
    if (!g_customTransactionLockInitialized) return;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.id == transactionId) { g_customTransaction = CustomTransactionContext{}; }

    LeaveCriticalSection(&g_customTransactionLock);
}

// RECEIVE - VIEW GENERICA
// Interpreta com limites o wrapper recebido e identifica o layout decodificado.
static bool GetIncomingPacketView(void *packet, IncomingPacketView &view) {
    if (!packet || !IsReadableMemory(packet, 0x08)) return false;

    uintptr_t wrapper = reinterpret_cast<uintptr_t>(packet);
    uintptr_t impl = 0;
    std::memcpy(&impl, reinterpret_cast<void *>(wrapper + RECV_WRAPPER_IMPL_OFFSET), sizeof(impl));

    if (!impl || !IsReadableMemory(reinterpret_cast<void *>(impl), 0x1C)) { return false; }

    const uint8_t *buffer = nullptr;
    uint32_t cursor = 0;
    uint32_t length = 0;

    std::memcpy(&buffer, reinterpret_cast<void *>(impl + RECV_IMPL_BUFFER_OFFSET), sizeof(buffer));

    std::memcpy(&cursor, reinterpret_cast<void *>(impl + RECV_IMPL_CURSOR_OFFSET), sizeof(cursor));

    std::memcpy(&length, reinterpret_cast<void *>(impl + RECV_IMPL_LENGTH_OFFSET), sizeof(length));

    if (!buffer || length == 0 || length > MAX_REASONABLE_PACKET_SIZE || !IsReadableMemory(buffer, length)) { return false; }

    view.packet = packet;
    view.impl = impl;
    view.buffer = buffer;
    view.cursor = cursor;
    view.length = length;
    view.decodedLayout = false;
    view.opcode = 0;
    view.payload = nullptr;
    view.payloadLength = 0;

    if (cursor != EXPECTED_RECV_CURSOR || cursor + sizeof(uint16_t) > length) { return true; }

    uint16_t opcode = 0;
    std::memcpy(&opcode, buffer + cursor, sizeof(opcode));

    const uint32_t payloadOffset = cursor + sizeof(uint16_t);
    if (payloadOffset > length) return true;

    view.decodedLayout = true;
    view.opcode = opcode;
    view.payload = buffer + payloadOffset;
    view.payloadLength = length - payloadOffset;
    return true;
}

// Registra metadados e bytes do pacote recebido para diagnostico.
static void DumpIncoming(const IncomingPacketView &view) {
    const uint32_t dumpLength = view.length > MAX_PACKET_DUMP_BYTES ? MAX_PACKET_DUMP_BYTES : view.length;

    if (g_logLockInitialized) EnterCriticalSection(&g_logLock);

    if (g_log) {
        if (view.decodedLayout) {
            fprintf(g_log, "\n[RECV] packet=%p impl=%p cursor=%u length=%u opcode=%04X payload=%u\n", view.packet, reinterpret_cast<void *>(view.impl), view.cursor, view.length,
                    view.opcode, view.payloadLength);
        } else {
            fprintf(g_log, "\n[RECV STATE] packet=%p impl=%p cursor=%u length=%u (opcode ignorado)\n", view.packet, reinterpret_cast<void *>(view.impl), view.cursor, view.length);
        }

        for (uint32_t i = 0; i < dumpLength; ++i) {
            if (i == view.cursor) fprintf(g_log, "| ");
            fprintf(g_log, "%02X ", view.buffer[i]);
            if (((i + 1) % 16) == 0) fprintf(g_log, "\n");
        }

        if (dumpLength < view.length) { fprintf(g_log, "\n... RECV dump truncado ..."); }

        fprintf(g_log, "\n");
        fflush(g_log);
    }

    if (g_logLockInitialized) LeaveCriticalSection(&g_logLock);
}

// Procura na tabela custom o handler registrado para um opcode.
static const IncomingPacketHandler *FindCustomIncomingHandler(uint16_t opcode) {
    size_t count = 0;
    const IncomingPacketHandler *handlers = GetCustomIncomingPacketHandlers(count);

    if (!handlers) return nullptr;

    for (size_t i = 0; i < count; ++i) {
        if (handlers[i].opcode == opcode) return &handlers[i];
    }

    return nullptr;
}

// RECEIVE - DISPATCH GENERICO POR OPCODE
// ----------------------------------------------------------------------------
// O hook nao conhece 0x7F02, 0x7F04 etc. Ele apenas procura o opcode na tabela
// de custom_packets.cpp e chama o handler registrado.
// Cria um leitor limitado, chama o handler correspondente e atualiza a transacao.
static bool ProcessDecodedIncomingPacket(void *packet) {
    IncomingPacketView view{};
    if (!GetIncomingPacketView(packet, view)) return false;

    const bool verbose = InterlockedCompareExchange(&g_verboseIncomingLog, 0, 0) != 0;

    if (!view.decodedLayout) {
        if (verbose) DumpIncoming(view);
        return true;
    }

    const IncomingPacketHandler *handler = FindCustomIncomingHandler(view.opcode);

    if (!handler) {
        if (verbose) DumpIncoming(view);
        return true;
    }

    DumpIncoming(view);

    PacketReader reader(view.opcode, view.payload, view.payloadLength);

    char errorText[CUSTOM_TEXT_MAX]{};

    const bool handledOk = handler->handler && handler->handler(reader, errorText, sizeof(errorText));

    if (!handledOk) {
        const char *reason = errorText[0] ? errorText : "Handler custom rejeitou o payload recebido.";

        Log("[PACKET DISPATCH] Handler %s (0x%04X) falhou: %s\n", handler->debugName ? handler->debugName : "<sem nome>", view.opcode, reason);

        FailCustomTransactionForResponseOpcode(view.opcode, reason);
        return true;
    }

    Log("[PACKET DISPATCH] 0x%04X -> %s processado.\n", view.opcode, handler->debugName ? handler->debugName : "<sem nome>");

    MarkCustomTransactionResponseReceived(view.opcode);
    return true;
}

// HOOK SEND
using SendCoreOriginalFn = int(__thiscall *)(void *network, void *packet, int arg2);

static SendCoreOriginalFn g_originalSendCore = nullptr;

// Observa o envio original e processa no maximo um item custom enfileirado.
static int __fastcall HookSendCore(void *network, void * /*edx*/, void *packet, int arg2) {
    InterlockedIncrement(&g_sendHookHitCount);
    InterlockedExchange(&g_lastSendHookTick, static_cast<LONG>(GetTickCount()));

    DumpOutgoing(packet);

    const int result = g_originalSendCore(network, packet, arg2);

    // QueuePacket() usa este caminho para contextos em que nao queremos chamar
    // PacketDispatch imediatamente. O guard evita recursao quando o packet
    // custom volta a passar pelo proprio SendCore.
    if (InterlockedCompareExchange(&g_customPacketInProgress, 0, 0) == 0) {
        SendQueueItem item{};

        if (TryPopQueuedPacket(item)) {
            const LONG currentGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

            if (item.sessionGeneration != currentGeneration) {
                Log("[PACKET QUEUE] Packet antigo 0x%04X descartado. itemGen=%ld currentGen=%ld\n", item.packet.opcode(), item.sessionGeneration, currentGeneration);
                return result;
            }

            Log("[PACKET QUEUE] Processando 0x%04X no fluxo de rede.\n", item.packet.opcode());

            const bool ok = SendPacketGuarded(item.packet, item.network);

            if (ok) {
                MarkCustomTransactionSent(item.transactionId);
            } else if (item.transactionId != 0) {
                FailCustomTransaction(item.transactionId, "Falha enviando packet enfileirado.");
            }
        }
    }

    return result;
}

// HOOK RECEIVE - TLS / POST-RETURN
constexpr uint32_t RECV_TLS_MAX_DEPTH = 16;

struct RecvHookFrame {
    void *packet;
    void *originalReturn;
    LONG sessionGeneration;
};

struct RecvTlsContext {
    LONG sessionGeneration;
    uint32_t depth;
    RecvHookFrame frames[RECV_TLS_MAX_DEPTH];
};

static DWORD g_recvTlsIndex = TLS_OUT_OF_INDEXES;

extern "C" {
void *g_recvDecodeTrampoline = nullptr;
}

// Obtem o contexto TLS da thread ou aloca um contexto vazio para ela.
static RecvTlsContext *GetOrCreateRecvTlsContext() {
    if (g_recvTlsIndex == TLS_OUT_OF_INDEXES) return nullptr;

    RecvTlsContext *context = reinterpret_cast<RecvTlsContext *>(TlsGetValue(g_recvTlsIndex));

    if (context) return context;

    context = reinterpret_cast<RecvTlsContext *>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(RecvTlsContext)));

    if (!context) return nullptr;

    if (!TlsSetValue(g_recvTlsIndex, context)) {
        HeapFree(GetProcessHeap(), 0, context);
        return nullptr;
    }

    return context;
}

// Salva packet, retorno e geracao de sessao no frame TLS da thread de rede.
extern "C" __declspec(noinline) int __cdecl RecvHookEnter(void *packet, void *originalReturn) {
    RecvTlsContext *context = GetOrCreateRecvTlsContext();

    if (!context) return 0;

    InterlockedIncrement(&g_recvHookHitCount);
    InterlockedExchange(&g_lastRecvHookTick, static_cast<LONG>(GetTickCount()));

    const LONG currentGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

    // A thread de rede pode ser mantida ou recriada pelo cliente. Se a mesma
    // TLS sobreviver a uma troca de sessao, descartamos qualquer frame antigo.
    if (context->sessionGeneration != currentGeneration) {
        context->depth = 0;
        context->sessionGeneration = currentGeneration;
    }

    if (context->depth >= RECV_TLS_MAX_DEPTH) return 0;

    RecvHookFrame &frame = context->frames[context->depth++];
    frame.packet = packet;
    frame.originalReturn = originalReturn;
    frame.sessionGeneration = currentGeneration;
    return 1;
}

// Processa o pacote apos o decoder original e devolve o endereco de retorno.
extern "C" __declspec(noinline) void *__cdecl RecvHookExitAndProcess() {
    RecvTlsContext *context = nullptr;

    if (g_recvTlsIndex != TLS_OUT_OF_INDEXES) { context = reinterpret_cast<RecvTlsContext *>(TlsGetValue(g_recvTlsIndex)); }

    if (!context || context->depth == 0) return nullptr;

    RecvHookFrame frame = context->frames[--context->depth];

    const LONG currentGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

    // Se o logout/relogin ocorreu enquanto um receive antigo estava em voo,
    // nunca deixe esse packet da sessao velha alimentar a nova UI/transacao.
    if (frame.sessionGeneration == currentGeneration) {
        ProcessDecodedIncomingPacket(frame.packet);
    } else {
        Log("[RECV] Packet de sessao antiga ignorado. frameGen=%ld currentGen=%ld\n", frame.sessionGeneration, currentGeneration);
    }

    return frame.originalReturn;
}

// Stub x86 chamado no retorno do decoder para concluir o processamento adiado.
extern "C" __declspec(naked) void RecvAfterOriginal() {
    __asm {
        sub esp, 4
        pushfd
        pushad
        call RecvHookExitAndProcess
        mov dword ptr[esp + 36], eax
        popad
        popfd
        ret
    }
}

// Preserva o estado da CPU, registra o frame TLS e salta para o trampoline.
extern "C" __declspec(naked) void HookRecvDecode() {
    __asm {
        pushfd
        pushad
        mov eax, dword ptr[esp + 36]
        push eax
        push ecx
        call RecvHookEnter
        add esp, 8
        test eax, eax
        jz no_post_return
        mov dword ptr[esp + 36], offset RecvAfterOriginal
    no_post_return:
        popad
        popfd
        jmp dword ptr[g_recvDecodeTrampoline]
    }
}

// UI NATIVA DO PROJECTG
// Resolve as funcoes de janela/texto e os tipos RTTI usados pela ponte de UI.
static bool ResolveUiFunctions() {
    g_gameWStringCtorZ = GameFunction<GameWStringCtorZFn>(RVA_GAME_WSTRING_CTOR_Z);
    g_gameWStringDtor = GameFunction<GameWStringDtorFn>(RVA_GAME_WSTRING_DTOR);
    g_uiFindChild = GameFunction<UiFindChildFn>(RVA_UI_FIND_CHILD);
    g_runtimeDynamicCast = GameFunction<RuntimeDynamicCastFn>(RVA_RT_DYNAMIC_CAST);
    g_uiLabelSetText = GameFunction<UiLabelSetTextFn>(RVA_UI_LABEL_SET_TEXT);
    g_uiEnableWindow = GameFunction<UiEnableWindowFn>(RVA_UI_ENABLE_WINDOW);
    g_uiIsWindowVisible = GameFunction<UiIsWindowVisibleFn>(RVA_UI_IS_WINDOW_VISIBLE);
    g_uiShowWindow = GameFunction<UiShowWindowFn>(RVA_UI_SHOW_WINDOW);
    g_uiShowModal = GameFunction<UiShowModalFn>(RVA_UI_SHOW_MODAL);

    g_rttiRFWnd = reinterpret_cast<void *>(GameBase() + RVA_RTTI_RFWND);
    g_rttiRFLabel = reinterpret_cast<void *>(GameBase() + RVA_RTTI_RFLABEL);

    if (!g_gameWStringCtorZ || !g_gameWStringDtor || !g_uiFindChild || !g_runtimeDynamicCast || !g_uiLabelSetText || !g_uiEnableWindow || !g_uiIsWindowVisible || !g_uiShowWindow ||
        !g_uiShowModal || !g_rttiRFWnd || !g_rttiRFLabel) {
        return false;
    }

    Log("[INFO] UI API resolvida com sucesso.\n");
    return true;
}

// Procura um controle filho pelo nome XML usando o tipo de string do cliente.
static void *FindRFWndByName(void *rootWnd, const wchar_t *name) {
    if (!rootWnd || !name || !g_gameWStringCtorZ || !g_gameWStringDtor || !g_uiFindChild) { return nullptr; }

    GameWString gameName{};
    g_gameWStringCtorZ(&gameName, name);
    void *child = g_uiFindChild(rootWnd, &gameName);
    g_gameWStringDtor(&gameName);
    return child;
}

// Localiza um controle e confirma via RTTI que ele e um RFLabel.
static void *FindRfLabelByName(void *rootWnd, const wchar_t *name) {
    if (!g_runtimeDynamicCast || !g_rttiRFWnd || !g_rttiRFLabel) { return nullptr; }

    void *child = FindRFWndByName(rootWnd, name);
    if (!child) return nullptr;

    return g_runtimeDynamicCast(child, 0, g_rttiRFWnd, g_rttiRFLabel, 0);
}

// Cria a string wide nativa, aplica o texto e libera a string temporaria.
static bool SetRfLabelText(void *label, const wchar_t *text) {
    if (!label || !text || !g_gameWStringCtorZ || !g_gameWStringDtor || !g_uiLabelSetText) { return false; }

    GameWString gameText{};
    g_gameWStringCtorZ(&gameText, text);
    g_uiLabelSetText(label, &gameText);
    g_gameWStringDtor(&gameText);
    return true;
}

// Converte UTF-8 e atualiza o label encontrado pelo nome XML.
static bool SetNamedLabelTextUtf8(void *rootWnd, const wchar_t *labelName, const char *text) {
    if (!rootWnd || !labelName || !text) return false;

    wchar_t wideText[CUSTOM_TEXT_MAX]{};

    if (!ConvertCustomTextToWide(text, wideText, static_cast<int>(_countof(wideText)))) { return false; }

    void *label = FindRfLabelByName(rootWnd, labelName);
    return label ? SetRfLabelText(label, wideText) : false;
}

// Mostra ou oculta imediatamente uma janela localizada na arvore do lobby.
static bool ShowNamedWindowNow(void *lobby, const wchar_t *controlName, bool visible) {
    if (!lobby || !controlName || !g_uiShowWindow) return false;

    void *wnd = FindRFWndByName(lobby, controlName);
    if (!wnd) return false;

    g_uiShowWindow(wnd, visible);
    return true;
}

// Habilita ou desabilita imediatamente uma janela localizada pelo nome.
static bool EnableNamedWindowNow(void *lobby, const wchar_t *controlName, bool enabled) {
    if (!lobby || !controlName || !g_uiEnableWindow) return false;

    void *wnd = FindRFWndByName(lobby, controlName);
    if (!wnd) return false;

    g_uiEnableWindow(wnd, enabled);
    return true;
}

// Abre como modal a janela localizada na arvore do lobby.
static bool ShowNamedModalNow(void *lobby, const wchar_t *controlName) {
    if (!lobby || !controlName || !g_uiShowModal) return false;

    void *wnd = FindRFWndByName(lobby, controlName);
    if (!wnd) return false;

    g_uiShowModal(wnd);
    return true;
}

// FILA GENERICA DE UI
enum class UiActionType : uint8_t {
    None = 0,
    SetLabelText,
    ShowWindow,
    HideWindow,
    EnableWindow,
    ShowModal
};

struct UiAction {
    UiActionType type = UiActionType::None;
    LONG sessionGeneration = 0;
    wchar_t controlName[CUSTOM_UI_CONTROL_NAME_MAX]{};
    char text[CUSTOM_TEXT_MAX]{};
    bool enabled = false;
};

static UiAction g_uiQueue[CUSTOM_UI_QUEUE_CAPACITY];
static size_t g_uiQueueHead = 0;
static size_t g_uiQueueTail = 0;
static size_t g_uiQueueCount = 0;
static CRITICAL_SECTION g_uiQueueLock;
static bool g_uiQueueLockInitialized = false;
static volatile LONG g_droppedUiEvents = 0;

// Insere uma acao na fila circular protegida por critical section.
static bool EnqueueUiAction(const UiAction &action) {
    if (!g_uiQueueLockInitialized) return false;

    bool queued = false;
    EnterCriticalSection(&g_uiQueueLock);

    if (g_uiQueueCount < CUSTOM_UI_QUEUE_CAPACITY) {
        g_uiQueue[g_uiQueueTail] = action;
        g_uiQueueTail = (g_uiQueueTail + 1) % CUSTOM_UI_QUEUE_CAPACITY;
        ++g_uiQueueCount;
        queued = true;
    }

    LeaveCriticalSection(&g_uiQueueLock);

    if (!queued) {
        InterlockedIncrement(&g_droppedUiEvents);
        Log("[UI QUEUE] Fila cheia. Acao descartada.\n");
    }

    return queued;
}

// Retira uma acao pendente da fila de forma sincronizada.
static bool TryPopUiAction(UiAction &action) {
    if (!g_uiQueueLockInitialized) return false;

    bool found = false;
    EnterCriticalSection(&g_uiQueueLock);

    if (g_uiQueueCount != 0) {
        action = g_uiQueue[g_uiQueueHead];
        g_uiQueueHead = (g_uiQueueHead + 1) % CUSTOM_UI_QUEUE_CAPACITY;
        --g_uiQueueCount;
        found = true;
    }

    LeaveCriticalSection(&g_uiQueueLock);
    return found;
}

// Inicializa uma acao e associa nome do controle e geracao atual da sessao.
static bool BuildUiAction(UiAction &action, UiActionType type, const wchar_t *controlName) {
    action = UiAction{};
    action.type = type;
    action.sessionGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

    if (!CopyWideText(action.controlName, _countof(action.controlName), controlName)) {
        Log("[UI QUEUE] Nome de controle invalido/grande demais.\n");
        return false;
    }

    return true;
}

// Agenda a alteracao de texto de um controle na thread correta da interface.
bool QueueUiSetLabelText(const wchar_t *controlName, const char *utf8Text) {
    UiAction action{};

    if (!BuildUiAction(action, UiActionType::SetLabelText, controlName)) { return false; }

    if (!CopyCustomText(action.text, sizeof(action.text), utf8Text ? utf8Text : "")) {
        Log("[UI QUEUE] Texto grande demais.\n");
        return false;
    }

    return EnqueueUiAction(action);
}

// Agenda a exibicao de um controle XML.
bool QueueUiShowWindow(const wchar_t *controlName) {
    UiAction action{};
    if (!BuildUiAction(action, UiActionType::ShowWindow, controlName)) { return false; }
    return EnqueueUiAction(action);
}

// Agenda o ocultamento de um controle XML.
bool QueueUiHideWindow(const wchar_t *controlName) {
    UiAction action{};
    if (!BuildUiAction(action, UiActionType::HideWindow, controlName)) { return false; }
    return EnqueueUiAction(action);
}

// Agenda a alteracao do estado habilitado de um controle XML.
bool QueueUiEnableWindow(const wchar_t *controlName, bool enabled) {
    UiAction action{};
    if (!BuildUiAction(action, UiActionType::EnableWindow, controlName)) { return false; }

    action.enabled = enabled;
    return EnqueueUiAction(action);
}

// Agenda a abertura modal de um controle XML.
bool QueueUiShowModal(const wchar_t *controlName) {
    UiAction action{};
    if (!BuildUiAction(action, UiActionType::ShowModal, controlName)) { return false; }
    return EnqueueUiAction(action);
}

// Aplica um lote limitado de acoes pendentes no thread do lobby.
static void ProcessPendingUiActionsOnGameUiThread(void *lobby) {
    if (!lobby || InterlockedCompareExchange(&g_uiProcessing, 1, 0) != 0) { return; }

    for (size_t processed = 0; processed < MAX_UI_EVENTS_PER_FRAME; ++processed) {
        UiAction action{};
        if (!TryPopUiAction(action)) break;

        const LONG currentGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

        if (action.sessionGeneration != currentGeneration) {
            Log("[UI QUEUE] Acao antiga descartada. actionGen=%ld currentGen=%ld\n", action.sessionGeneration, currentGeneration);
            continue;
        }

        bool ok = false;

        switch (action.type) {
            case UiActionType::SetLabelText:
                ok = SetNamedLabelTextUtf8(lobby, action.controlName, action.text);
                break;

            case UiActionType::ShowWindow:
                ok = ShowNamedWindowNow(lobby, action.controlName, true);
                break;

            case UiActionType::HideWindow:
                ok = ShowNamedWindowNow(lobby, action.controlName, false);
                break;

            case UiActionType::EnableWindow:
                ok = EnableNamedWindowNow(lobby, action.controlName, action.enabled);
                break;

            case UiActionType::ShowModal:
                ok = ShowNamedModalNow(lobby, action.controlName);
                break;

            default:
                ok = true;
                break;
        }

        if (!ok) { Log("[UI QUEUE] Falha aplicando acao %u no controle XML.\n", static_cast<unsigned>(action.type)); }
    }

    InterlockedExchange(&g_uiProcessing, 0);
}

// WAIT / TRANSACOES NA UI THREAD
enum class CustomWaitShowResult : uint8_t {
    Shown = 0,
    AlreadyVisible,
    MissingFromXml,
    ApiUnavailable
};

// Atualiza os labels e abre o dialogo de espera, informando o resultado.
static CustomWaitShowResult ShowCustomWaitDialog(void *lobby, const char *title, const char *message) {
    if (!lobby || !g_uiShowModal || !g_uiShowWindow || !g_uiIsWindowVisible || !g_uiEnableWindow) { return CustomWaitShowResult::ApiUnavailable; }

    void *waitWnd = FindRFWndByName(lobby, UI_NAME_CUSTOM_WAIT);
    if (!waitWnd) return CustomWaitShowResult::MissingFromXml;

    SetNamedLabelTextUtf8(waitWnd, UI_NAME_CUSTOM_WAIT_TITLE, title ? title : "Wait");

    SetNamedLabelTextUtf8(waitWnd, UI_NAME_CUSTOM_WAIT_MESSAGE, message ? message : "Waiting for server's response.");

    void *cancelButton = FindRFWndByName(waitWnd, UI_NAME_CUSTOM_WAIT_CANCEL);

    if (cancelButton) g_uiEnableWindow(cancelButton, false);

    if (g_uiIsWindowVisible(waitWnd, false)) { return CustomWaitShowResult::AlreadyVisible; }

    g_uiShowModal(waitWnd);

    Log("[CUSTOM WAIT] Modal XML aberto. wnd=%p thread=%lu\n", waitWnd, GetCurrentThreadId());

    return CustomWaitShowResult::Shown;
}

// Oculta o dialogo de espera, se existir na arvore atual.
static bool HideCustomWaitDialog(void *lobby) {
    if (!lobby || !g_uiShowWindow) return false;

    void *waitWnd = FindRFWndByName(lobby, UI_NAME_CUSTOM_WAIT);
    if (!waitWnd) return true;

    g_uiShowWindow(waitWnd, false);
    return true;
}

// Transiciona a transacao e envia sua solicitacao na thread de UI.
static bool SendCustomTransactionNowOnUiThread(uint32_t transactionId) {
    CustomTransactionContext snapshot{};

    if (!GetCustomTransactionSnapshot(snapshot) || snapshot.id != transactionId || snapshot.phase != CustomTransactionPhase::NeedShowWait) { return false; }

    if (!TransitionCustomTransactionPhase(transactionId, CustomTransactionPhase::NeedShowWait, CustomTransactionPhase::WaitingForSend)) { return false; }

    const bool ok = SendPacketGuarded(snapshot.request, snapshot.network);

    if (ok) {
        MarkCustomTransactionSent(transactionId);
    } else {
        FailCustomTransaction(transactionId, "Falha construindo/enviando o packet custom.");
    }

    return ok;
}

// Processa timeout, envio ou fechamento do dialogo da transacao ativa.
static void ProcessCustomTransactionOnUiThread(void *lobby) {
    for (int pass = 0; pass < 3; ++pass) {
        CustomTransactionContext snapshot{};
        if (!GetCustomTransactionSnapshot(snapshot)) return;

        const LONG currentGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

        if (snapshot.sessionGeneration != currentGeneration) {
            Log("[TRANSACTION] Transacao #%u pertence a sessao antiga. txGen=%ld currentGen=%ld\n", snapshot.id, snapshot.sessionGeneration, currentGeneration);
            ResetCustomTransaction(snapshot.id);
            return;
        }

        const DWORD elapsed = GetTickCount() - snapshot.beginTick;

        if (snapshot.phase != CustomTransactionPhase::NeedCloseSuccess && snapshot.phase != CustomTransactionPhase::NeedCloseFailure && elapsed >= CUSTOM_TRANSACTION_TIMEOUT_MS) {
            FailCustomTransaction(snapshot.id, "Timeout aguardando resposta do servidor.");
            continue;
        }

        switch (snapshot.phase) {
            case CustomTransactionPhase::NeedShowWait:
                ShowCustomWaitDialog(lobby, snapshot.waitTitle, snapshot.waitMessage);
                SendCustomTransactionNowOnUiThread(snapshot.id);
                continue;

            case CustomTransactionPhase::NeedCloseSuccess:
                HideCustomWaitDialog(lobby);
                ResetCustomTransaction(snapshot.id);
                return;

            case CustomTransactionPhase::NeedCloseFailure:
                HideCustomWaitDialog(lobby);
                QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, snapshot.failureText);
                QueueUiShowWindow(UI_NAME_CUSTOM_PANEL);
                ResetCustomTransaction(snapshot.id);
                return;

            default:
                return;
        }
    }
}

// Alterna o dialogo de espera quando solicitado pela tecla de diagnostico.
static void ProcessCustomWaitDiagnosticOnUiThread(void *lobby) {
    if (InterlockedCompareExchange(&g_customWaitDiagnosticToggleRequested, 0, 1) != 1) { return; }

    if (IsCustomTransactionActive()) return;

    void *waitWnd = FindRFWndByName(lobby, UI_NAME_CUSTOM_WAIT);
    if (!waitWnd) return;

    if (g_uiIsWindowVisible && g_uiIsWindowVisible(waitWnd, false)) {
        HideCustomWaitDialog(lobby);
    } else {
        ShowCustomWaitDialog(lobby, "Wait", "Waiting for server's response.");
    }
}

// BOTOES XML + LIFECYCLE DE SESSAO
// ----------------------------------------------------------------------------
// O ProjectG NAO encerra o processo quando o jogador faz logout. Ele destroi
// objetos do lobby e depois cria outros no novo login. O allocator pode usar
// exatamente os mesmos enderecos novamente.
//
// Consequencia: "g_cachedLobby != lobby" sozinho NAO prova que a UI continua
// sendo a mesma. Por isso esta engine:
//   1) detecta um intervalo sem LobbyUpdate;
//   2) detecta troca do ponteiro raiz;
//   3) revalida periodicamente os ponteiros dos BUTTONs XML;
//   4) ao detectar arvore recriada, limpa estado transitorio da sessao velha.
struct ResolvedButtonBinding {
    const CustomButtonBinding *definition = nullptr;
    void *button = nullptr;
};

static ResolvedButtonBinding g_resolvedButtons[MAX_CUSTOM_BUTTON_BINDINGS]{};
static size_t g_resolvedButtonCount = 0;

// Esvazia a fila de envio ao invalidar os objetos da sessao anterior.
static void ClearSendQueueForSessionReset() {
    if (!g_sendQueueLockInitialized) return;

    EnterCriticalSection(&g_sendQueueLock);
    g_sendQueueHead = 0;
    g_sendQueueTail = 0;
    g_sendQueueCount = 0;
    LeaveCriticalSection(&g_sendQueueLock);
}

// Esvazia a fila de UI para impedir operacoes em controles descartados.
static void ClearUiQueueForSessionReset() {
    if (!g_uiQueueLockInitialized) return;

    EnterCriticalSection(&g_uiQueueLock);
    g_uiQueueHead = 0;
    g_uiQueueTail = 0;
    g_uiQueueCount = 0;
    LeaveCriticalSection(&g_uiQueueLock);
}

// Descarta a transacao e registra se havia uma operacao pendente.
static void ClearTransactionForSessionReset() {
    if (!g_customTransactionLockInitialized) return;

    uint32_t oldId = 0;
    uint16_t oldResponseOpcode = 0;
    bool hadTransaction = false;

    EnterCriticalSection(&g_customTransactionLock);

    if (g_customTransaction.phase != CustomTransactionPhase::Idle) {
        hadTransaction = true;
        oldId = g_customTransaction.id;
        oldResponseOpcode = g_customTransaction.expectedResponseOpcode;
    }

    g_customTransaction = CustomTransactionContext{};
    LeaveCriticalSection(&g_customTransactionLock);

    if (hadTransaction) { Log("[LIFECYCLE] Transacao antiga descartada. id=%u expected=0x%04X\n", oldId, oldResponseOpcode); }
}

// Limpa e recria o cache de botoes usando os bindings declarados pelo modulo.
static void ResetCustomButtonCache(void *lobby) {
    g_cachedLobby = lobby;
    g_resolvedButtonCount = 0;
    g_lastButtonCacheValidationTick = 0;

    for (size_t i = 0; i < MAX_CUSTOM_BUTTON_BINDINGS; ++i) { g_resolvedButtons[i] = ResolvedButtonBinding{}; }

    size_t definitionCount = 0;
    const CustomButtonBinding *definitions = GetCustomButtonBindings(definitionCount);

    if (!definitions) return;

    g_resolvedButtonCount = definitionCount > MAX_CUSTOM_BUTTON_BINDINGS ? MAX_CUSTOM_BUTTON_BINDINGS : definitionCount;

    for (size_t i = 0; i < g_resolvedButtonCount; ++i) { g_resolvedButtons[i].definition = &definitions[i]; }

    if (definitionCount > MAX_CUSTOM_BUTTON_BINDINGS) {
        Log("[UI BUTTON] %u bindings declarados; limite atual=%u.\n", static_cast<unsigned>(definitionCount), static_cast<unsigned>(MAX_CUSTOM_BUTTON_BINDINGS));
    }
}

// Invalida trabalho antigo, reinicia caches e incrementa a geracao runtime.
static void StartNewRuntimeSession(void *lobby, const char *reason) {
    const LONG oldGeneration = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);

    // Tudo abaixo pertence a objetos/acoes da sessao anterior e nao deve
    // atravessar um logout/login.
    ClearSendQueueForSessionReset();
    ClearUiQueueForSessionReset();
    ClearTransactionForSessionReset();

    InterlockedExchange(&g_customPacketInProgress, 0);
    InterlockedExchange(&g_uiProcessing, 0);
    InterlockedExchange(&g_customWaitDiagnosticToggleRequested, 0);

    ResetCustomButtonCache(lobby);

    LONG newGeneration = InterlockedIncrement(&g_sessionGeneration);
    if (newGeneration == 0) {
        // Extremamente improvavel (wrap de LONG), mas 0 fica reservado como
        // valor "nao inicializado" em alguns diagnosticos.
        newGeneration = InterlockedIncrement(&g_sessionGeneration);
    }

    Log("\n[LIFECYCLE] Nova sessao runtime. gen=%ld -> %ld lobby=%p reason=%s\n", oldGeneration, newGeneration, lobby, reason ? reason : "desconhecido");
}

// Retorna true quando um ponteiro que JA estava resolvido mudou/desapareceu.
// Isso e uma evidencia forte de que a arvore visual foi destruida/recriada,
// mesmo se o endereco do lobby raiz tiver sido reutilizado.
// Revalida periodicamente os ponteiros de botoes e detecta troca da arvore XML.
static bool RefreshCustomUiControlCache(void *lobby, bool forceValidation) {
    if (!lobby) return false;

    if (g_cachedLobby != lobby) {
        ResetCustomButtonCache(lobby);
        forceValidation = true;
    }

    const DWORD now = GetTickCount();

    if (!forceValidation && g_lastButtonCacheValidationTick != 0) {
        const DWORD elapsed = now - g_lastButtonCacheValidationTick;
        if (elapsed < CUSTOM_UI_CACHE_REVALIDATE_MS) { return false; }
    }

    g_lastButtonCacheValidationTick = now;

    bool previouslyResolvedPointerChanged = false;
    size_t resolvedNow = 0;

    for (size_t i = 0; i < g_resolvedButtonCount; ++i) {
        ResolvedButtonBinding &resolved = g_resolvedButtons[i];

        if (!resolved.definition || !resolved.definition->xmlControlName) { continue; }

        void *currentButton = FindRFWndByName(lobby, resolved.definition->xmlControlName);

        if (currentButton != resolved.button) {
            // null -> ponteiro e apenas a resolucao inicial da nova arvore.
            // ponteiro -> outro/null significa que um objeto que conheciamos
            // deixou de ser o mesmo.
            if (resolved.button != nullptr) { previouslyResolvedPointerChanged = true; }

            Log("[UI CACHE] %s: %p -> %p\n", resolved.definition->debugName ? resolved.definition->debugName : "<sem nome>", resolved.button, currentButton);

            resolved.button = currentButton;
        }

        if (resolved.button) ++resolvedNow;
    }

    (void)resolvedNow;
    return previouslyResolvedPointerChanged;
}

// Detecta logout/relogin e invalida estado ligado a uma arvore antiga do lobby.
static void HandleLobbyLifecycle(void *lobby) {
    if (!lobby) return;

    const DWORD now = GetTickCount();
    const bool firstLobbyTick = (g_lastLobbyUpdateTick == 0);
    const bool rootPointerChanged = (g_cachedLobby != nullptr && g_cachedLobby != lobby);

    bool longGapDetected = false;
    if (!firstLobbyTick) {
        const DWORD gap = now - g_lastLobbyUpdateTick;
        longGapDetected = gap >= CUSTOM_LOBBY_SESSION_GAP_MS;
    }

    bool startedNewSession = false;

    if (firstLobbyTick) {
        ResetCustomButtonCache(lobby);
        Log("[LIFECYCLE] Primeira sessao do lobby. gen=%ld lobby=%p\n", InterlockedCompareExchange(&g_sessionGeneration, 0, 0), lobby);
    } else if (rootPointerChanged) {
        StartNewRuntimeSession(lobby, "ponteiro do lobby mudou");
        startedNewSession = true;
    } else if (longGapDetected) {
        // Este e o caso importante quando o allocator reutiliza o MESMO
        // endereco do lobby depois do relog.
        StartNewRuntimeSession(lobby, "LobbyUpdate ficou ausente durante logout/relogin");
        startedNewSession = true;
    }

    g_lastLobbyUpdateTick = now;

    const bool cachedObjectChanged = RefreshCustomUiControlCache(lobby, firstLobbyTick || startedNewSession);

    if (cachedObjectChanged && !startedNewSession) {
        // A raiz pode ter o mesmo endereco, mas pelo menos um filho conhecido
        // foi destruido/substituido. Trate isso como nova geracao da UI.
        StartNewRuntimeSession(lobby, "arvore de controles XML foi recriada");
        RefreshCustomUiControlCache(lobby, true);
    }
}

using ButtonLButtonUpOriginalFn = void(__thiscall *)(void *button, void *mouseEventArgs);

static ButtonLButtonUpOriginalFn g_originalButtonLButtonUp = nullptr;

// Chama o handler original do botao e depois o callback custom associado.
static void __fastcall HookButtonLButtonUp(void *button, void * /*edx*/, void *mouseEventArgs) {
    CustomButtonCallbackFn callback = nullptr;
    const char *debugName = nullptr;

    if (button) {
        for (size_t i = 0; i < g_resolvedButtonCount; ++i) {
            const ResolvedButtonBinding &resolved = g_resolvedButtons[i];

            if (resolved.button == button && resolved.definition) {
                callback = resolved.definition->callback;
                debugName = resolved.definition->debugName;
                break;
            }
        }
    }

    g_originalButtonLButtonUp(button, mouseEventArgs);

    if (callback) {
        Log("[UI BUTTON] %s clicado.\n", debugName ? debugName : "<sem nome>");
        callback(g_cachedLobby);
    }
}

// LOBBY UPDATE
using LobbyUpdateOriginalFn = void(__thiscall *)(void *lobby, float deltaTime);
static LobbyUpdateOriginalFn g_originalLobbyUpdate = nullptr;

// Mantem o update original e executa tarefas pendentes no thread da UI.
static void __fastcall HookLobbyUpdate(void *lobby, void * /*edx*/, float deltaTime) {
    g_originalLobbyUpdate(lobby, deltaTime);

    InterlockedExchange(&g_uiThreadId, static_cast<LONG>(GetCurrentThreadId()));

    HandleLobbyLifecycle(lobby);
    ProcessCustomWaitDiagnosticOnUiThread(lobby);
    ProcessCustomTransactionOnUiThread(lobby);
    ProcessPendingUiActionsOnGameUiThread(lobby);
}

// DIAGNOSTICO DE LIFECYCLE / HOOKS
// Registra contadores e timestamps para confirmar atividade dos hooks.
static void LogRuntimeDiagnostics() {
    const LONG generation = InterlockedCompareExchange(&g_sessionGeneration, 0, 0);
    const LONG uiThreadId = InterlockedCompareExchange(&g_uiThreadId, 0, 0);
    const LONG sendHits = InterlockedCompareExchange(&g_sendHookHitCount, 0, 0);
    const LONG recvHits = InterlockedCompareExchange(&g_recvHookHitCount, 0, 0);
    const LONG lastSend = InterlockedCompareExchange(&g_lastSendHookTick, 0, 0);
    const LONG lastRecv = InterlockedCompareExchange(&g_lastRecvHookTick, 0, 0);

    Log("\n[DIAG] generation=%ld uiThread=%ld sendHookHits=%ld recvHookHits=%ld "
        "lastSendTick=%lu lastRecvTick=%lu\n",
        generation, uiThreadId, sendHits, recvHits, static_cast<unsigned long>(static_cast<DWORD>(lastSend)), static_cast<unsigned long>(static_cast<DWORD>(lastRecv)));
}

// INSTALACAO DOS HOOKS
// Instala o hook que observa os envios da rotina nativa principal.
static bool InstallSendHook() {
    void *target = reinterpret_cast<void *>(GameBase() + RVA_SEND_CORE);

    if (MH_CreateHook(target, &HookSendCore, reinterpret_cast<void **>(&g_originalSendCore)) != MH_OK) { return false; }

    if (MH_EnableHook(target) != MH_OK) return false;

    Log("[SUCCESS] SEND hook instalado.\n");
    return true;
}

// Instala o hook de receive com processamento post-return associado ao TLS.
static bool InstallReceiveHook() {
    void *target = reinterpret_cast<void *>(GameBase() + RVA_RECV_DECODE_WRAPPER);

    if (MH_CreateHook(target, reinterpret_cast<void *>(&HookRecvDecode), reinterpret_cast<void **>(&g_recvDecodeTrampoline)) != MH_OK) { return false; }

    if (MH_EnableHook(target) != MH_OK) return false;

    Log("[SUCCESS] RECEIVE hook instalado.\n");
    return true;
}

// Resolve a API de UI e instala hooks do lobby e dos botoes.
static bool InstallUiHooks() {
    if (!ResolveUiFunctions()) return false;

    void *lobbyTarget = reinterpret_cast<void *>(GameBase() + RVA_LOBBY_UPDATE);

    if (MH_CreateHook(lobbyTarget, &HookLobbyUpdate, reinterpret_cast<void **>(&g_originalLobbyUpdate)) != MH_OK) { return false; }

    if (MH_EnableHook(lobbyTarget) != MH_OK) return false;

    void *buttonTarget = reinterpret_cast<void *>(GameBase() + RVA_UI_BUTTON_LBUTTON_UP);

    if (MH_CreateHook(buttonTarget, &HookButtonLButtonUp, reinterpret_cast<void **>(&g_originalButtonLButtonUp)) == MH_OK && MH_EnableHook(buttonTarget) == MH_OK) {
        InterlockedExchange(&g_buttonHookInstalled, 1);
    } else {
        Log("[ERROR] Falha instalando hook de RFButton::OnLButtonUp.\n");
        return false;
    }

    Log("[SUCCESS] UI hooks instalados.\n");
    return true;
}

// THREAD PRINCIPAL / DLL MAIN
// Inicializa sincronizacao/logs, resolve APIs, instala hooks e atende hotkeys.
DWORD WINAPI MainThread(LPVOID) {
    InitializeCriticalSection(&g_logLock);
    g_logLockInitialized = true;

    InitializeCriticalSection(&g_sendQueueLock);
    g_sendQueueLockInitialized = true;

    InitializeCriticalSection(&g_uiQueueLock);
    g_uiQueueLockInitialized = true;

    InitializeCriticalSection(&g_customTransactionLock);
    g_customTransactionLockInitialized = true;

    g_recvTlsIndex = TlsAlloc();

    fopen_s(&g_log, "pangya_packets.log", "a");

    Log("\n============================================================\n");
    Log("Pangya Packet Engine - generic packet architecture\n");
    Log("============================================================\n");

    if (!ResolvePacketFunctions()) return 0;

    if (MH_Initialize() != MH_OK) {
        Log("[ERROR] MH_Initialize falhou.\n");
        return 0;
    }

    if (!InstallSendHook()) { Log("[ERROR] SEND hook nao instalado.\n"); }

    if (g_recvTlsIndex != TLS_OUT_OF_INDEXES) {
        if (!InstallReceiveHook()) { Log("[ERROR] RECEIVE hook nao instalado.\n"); }
    } else {
        Log("[ERROR] TlsAlloc falhou; RECEIVE hook ignorado.\n");
    }

    if (!InstallUiHooks()) { Log("[ERROR] UI hooks nao instalados.\n"); }

    Log("[READY] Engine generica instalada.\n");

    while (true) {
        // F8: mesmo teste request/response usado pelo botao Send.
        if (GetAsyncKeyState(VK_F8) & 1) { RunCustomPacketHotkeyTest(); }

        // F9: diagnostico puramente local da ponte UI.
        if (GetAsyncKeyState(VK_F9) & 1) {
            QueueUiSetLabelText(UI_NAME_CUSTOM_RESPONSE, "UI bridge local OK");
            QueueUiShowWindow(UI_NAME_CUSTOM_PANEL);
        }

        // F10: log detalhado de todos os incoming packets.
        if (GetAsyncKeyState(VK_F10) & 1) {
            const LONG current = InterlockedCompareExchange(&g_verboseIncomingLog, 0, 0);
            InterlockedExchange(&g_verboseIncomingLog, current ? 0 : 1);
        }

        // F11: abre/fecha o Wait para diagnostico visual.
        if (GetAsyncKeyState(VK_F11) & 1) { InterlockedExchange(&g_customWaitDiagnosticToggleRequested, 1); }

        // F12: grava no log o estado dos hooks. Use antes e depois de relogar.
        if (GetAsyncKeyState(VK_F12) & 1) { LogRuntimeDiagnostics(); }

        Sleep(50);
    }
}

// O executavel modificado depende desta exportacao. Nao remover.
// Simbolo exportado mantido para satisfazer a dependencia do executavel.
extern "C" __declspec(dllexport) void __cdecl DummyExport() {}

// Inicia a thread de inicializacao ao anexar a DLL ao processo.
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);

        if (HANDLE thread = CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr)) { CloseHandle(thread); }
    }

    return TRUE;
}
