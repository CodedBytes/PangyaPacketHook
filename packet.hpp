#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

// Packet / PacketReader
// ----------------------------------------------------------------------------
// Esta camada NAO conhece ProjectG, MinHook, socket ou crypto.
// Ela apenas monta/le um payload em memoria.
//
// O opcode fica separado do payload de proposito. No ProjectG o opcode e
// entregue ao construtor nativo de WSendPacket, portanto NAO escreva o opcode
// novamente com writeU16().
constexpr size_t PACKET_MAX_PAYLOAD = 8192;
enum class PacketBuildError : uint8_t {
    None = 0,
    PayloadTooLarge,
    StringTooLong,
    NullData
};

// Classe que monta um payload de bytes em memoria. O opcode e mantido separado.
class Packet {
public:
    // Cria um pacote vazio sem atribuir um opcode.
    Packet() : opcode_(0), size_(0), error_(PacketBuildError::None) {
        std::memset(payload_, 0, sizeof(payload_));
    }

    // Cria um payload vazio associado ao opcode informado.
    explicit Packet(uint16_t opcode) : opcode_(opcode), size_(0), error_(PacketBuildError::None) {
        std::memset(payload_, 0, sizeof(payload_));
    }

    // Retorna o opcode, mantido separadamente do payload serializado.
    uint16_t opcode() const { return opcode_; }
    // Retorna o inicio dos bytes escritos no payload.
    const uint8_t* data() const { return payload_; }
    // Retorna quantos bytes foram escritos no payload.
    size_t size() const { return size_; }
    // Informa se o payload ainda nao possui bytes.
    bool empty() const { return size_ == 0; }
    // Informa se alguma operacao de escrita falhou.
    bool valid() const { return error_ == PacketBuildError::None; }
    // Retorna o primeiro erro registrado durante a montagem.
    PacketBuildError error() const { return error_; }

    // Converte o erro de montagem armazenado em uma mensagem de diagnostico.
    const char* errorText() const {
        switch (error_) {
            case PacketBuildError::None:            return "sem erro";
            case PacketBuildError::PayloadTooLarge: return "payload maior que PACKET_MAX_PAYLOAD";
            case PacketBuildError::StringTooLong:   return "PangyaString maior que 65535 bytes";
            case PacketBuildError::NullData:        return "ponteiro de dados nulo";
            default:                                return "erro desconhecido";
        }
    }

    // Acrescenta um byte sem sinal ao payload.
    Packet& writeU8(uint8_t value) {
        append(&value, sizeof(value));
        return *this;
    }

    // Acrescenta um inteiro de 16 bits em ordem little-endian.
    Packet& writeU16(uint16_t value) {
        uint8_t bytes[2] = {
            static_cast<uint8_t>(value & 0xFFu),
            static_cast<uint8_t>((value >> 8) & 0xFFu)
        };
        append(bytes, sizeof(bytes));
        return *this;
    }

    // Acrescenta um inteiro de 32 bits em ordem little-endian.
    Packet& writeU32(uint32_t value) {
        uint8_t bytes[4] = {
            static_cast<uint8_t>(value & 0xFFu),
            static_cast<uint8_t>((value >> 8) & 0xFFu),
            static_cast<uint8_t>((value >> 16) & 0xFFu),
            static_cast<uint8_t>((value >> 24) & 0xFFu)
        };
        append(bytes, sizeof(bytes));
        return *this;
    }

    // Acrescenta um inteiro de 64 bits em ordem little-endian.
    Packet& writeU64(uint64_t value) {
        uint8_t bytes[8] = {
            static_cast<uint8_t>(value & 0xFFull),
            static_cast<uint8_t>((value >> 8) & 0xFFull),
            static_cast<uint8_t>((value >> 16) & 0xFFull),
            static_cast<uint8_t>((value >> 24) & 0xFFull),
            static_cast<uint8_t>((value >> 32) & 0xFFull),
            static_cast<uint8_t>((value >> 40) & 0xFFull),
            static_cast<uint8_t>((value >> 48) & 0xFFull),
            static_cast<uint8_t>((value >> 56) & 0xFFull)
        };
        append(bytes, sizeof(bytes));
        return *this;
    }

    // Acrescenta a representacao binaria de um float de 32 bits.
    Packet& writeFloat(float value) {
        static_assert(sizeof(float) == sizeof(uint32_t), "float precisa ter 4 bytes");
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return writeU32(bits);
    }

    // Acrescenta uma faixa de bytes e registra erro se a origem for nula.
    Packet& writeBytes(const void* data, size_t length) {
        if (!data && length != 0) {
            setError(PacketBuildError::NullData);
            return *this;
        }
        append(data, length);
        return *this;
    }

    // Formato PangYa usado no projeto:
    //   uint16 length
    //   byte[length]
    // sem '\0'.
    Packet& writePangyaString(const char* text) {
        if (!valid()) return *this;

        if (!text) return writeU16(0);

        const size_t length = std::strlen(text);
        if (length > 0xFFFFu) {
            setError(PacketBuildError::StringTooLong);
            return *this;
        }

        writeU16(static_cast<uint16_t>(length));
        if (!valid()) return *this;

        return writeBytes(text, length);
    }

private:
    // Acrescenta bytes se houver capacidade e preserva o primeiro erro.
    bool append(const void* data, size_t length) {
        if (!valid()) return false;
        if (length == 0) return true;

        if (!data) {
            setError(PacketBuildError::NullData);
            return false;
        }

        if (length > sizeof(payload_) - size_) {
            setError(PacketBuildError::PayloadTooLarge);
            return false;
        }

        std::memcpy(payload_ + size_, data, length);
        size_ += length;
        return true;
    }

    // Armazena o erro apenas se o pacote ainda nao tiver falhado.
    void setError(PacketBuildError error) {
        if (error_ == PacketBuildError::None) error_ = error;
    }

    uint16_t opcode_;
    size_t size_;
    PacketBuildError error_;
    uint8_t payload_[PACKET_MAX_PAYLOAD];
};

// Classe que le um payload de bytes em memoria. O opcode e mantido separado.
class PacketReader {
public:
    // Inicializa um leitor limitado ao payload decodificado informado.
    PacketReader(uint16_t opcode, const uint8_t* data, size_t length): opcode_(opcode), data_(data), length_(length), position_(0) {}

    // Retorna o opcode associado ao payload lido.
    uint16_t opcode() const { return opcode_; }
    // Retorna o tamanho total do payload.
    size_t size() const { return length_; }
    // Retorna a posicao atual de leitura.
    size_t position() const { return position_; }
    // Retorna os bytes restantes sem permitir underflow.
    size_t remaining() const { return position_ > length_ ? 0 : length_ - position_; }
    // Retorna o inicio do payload.
    const uint8_t* data() const { return data_; }

    // Le um byte e avanca o cursor somente se houver dados.
    bool readU8(uint8_t& value) {
        if (remaining() < 1) return false;
        value = data_[position_++];
        return true;
    }

    // Le um inteiro de 16 bits em ordem little-endian.
    bool readU16(uint16_t& value) {
        if (remaining() < 2) return false;
        value = static_cast<uint16_t>(data_[position_]) | static_cast<uint16_t>(data_[position_ + 1] << 8);
        position_ += 2;
        return true;
    }

    // Le um inteiro de 32 bits em ordem little-endian.
    bool readU32(uint32_t& value) {
        if (remaining() < 4) return false;
        value = static_cast<uint32_t>(data_[position_]) |
            (static_cast<uint32_t>(data_[position_ + 1]) << 8) |
            (static_cast<uint32_t>(data_[position_ + 2]) << 16) |
            (static_cast<uint32_t>(data_[position_ + 3]) << 24);

        position_ += 4;
        return true;
    }

    // Le um inteiro de 64 bits usando duas leituras de 32 bits.
    bool readU64(uint64_t& value) {
        if (remaining() < 8) return false;

        uint32_t low = 0;
        uint32_t high = 0;
        if (!readU32(low) || !readU32(high)) return false;

        value = static_cast<uint64_t>(low) | (static_cast<uint64_t>(high) << 32);
        return true;
    }

    // Le 32 bits e copia sua representacao para um float.
    bool readFloat(float& value) {
        uint32_t bits = 0;
        if (!readU32(bits)) return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }

    // Copia uma faixa limitada de bytes para o buffer do chamador.
    bool readBytes(void* destination, size_t byteCount) {
        if ((!destination && byteCount != 0) || remaining() < byteCount) return false;
        if (byteCount != 0) std::memcpy(destination, data_ + position_, byteCount);

        position_ += byteCount;
        return true;
    }

    // Le uint16 length + bytes. Se o destino for menor, o texto e truncado
    // com '\0', mas o cursor sempre avanca o tamanho REAL da string.
    // Le uma string prefixada por tamanho; trunca apenas a copia no destino.
    bool readPangyaString(char* destination, size_t destinationSize) {
        if (!destination || destinationSize == 0) return false;
        destination[0] = '\0';

        uint16_t stringLength = 0;
        if (!readU16(stringLength)) return false;
        if (remaining() < stringLength) return false;

        const size_t copyLength =
            (stringLength >= destinationSize) ? destinationSize - 1 : stringLength;

        if (copyLength != 0) std::memcpy(destination, data_ + position_, copyLength);

        destination[copyLength] = '\0';
        position_ += stringLength;
        return true;
    }

private:
    uint16_t opcode_;
    const uint8_t* data_;
    size_t length_;
    size_t position_;
};
