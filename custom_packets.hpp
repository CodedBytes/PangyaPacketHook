#pragma once

#include <cstddef>
#include "custom_api.hpp"

// Registro dos packets custom que a engine deve reconhecer.
// Informa a tabela de handlers de resposta configurada no modulo custom.
const IncomingPacketHandler* GetCustomIncomingPacketHandlers(size_t& count);

// Registro dos botoes XML custom que a engine deve reconhecer.
// Informa a tabela de controles XML associados aos callbacks customizados.
const CustomButtonBinding* GetCustomButtonBindings(size_t& count);

// Mantem o diagnostico F8 do projeto atual.
// Executa o callback de envio demonstrativo acionado pela tecla F8.
void RunCustomPacketHotkeyTest();
