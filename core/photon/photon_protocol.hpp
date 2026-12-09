#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace sf::photon {

enum class ProtocolVersion : uint8_t {
    V16 = 16,
    V18 = 18,
};

enum class ValueKind : uint8_t {
    Null = 0,
    Bool,
    Byte,
    Int16,
    Int32,
    Int64,
    Float,
    Double,
    String,
    ByteArray,
    BoolArray,
    Int16Array,
    Int32Array,
    Int64Array,
    FloatArray,
    DoubleArray,
    StringArray,
    ObjectArray,
    Hashtable,
    Dictionary,
    CustomType,
    CustomTypeArray,
    HashtableArray,
    DictionaryArray,
    NestedArray,
};

struct PhotonValue {
    ValueKind kind = ValueKind::Null;

    bool        bVal   = false;
    uint8_t     u8Val  = 0;
    int16_t     i16Val = 0;
    int32_t     i32Val = 0;
    int64_t     i64Val = 0;
    float       fVal   = 0.0f;
    double      dVal   = 0.0;
    std::string strVal;

    std::vector<uint8_t>     bytes;
    std::vector<bool>        boolArr;
    std::vector<int16_t>     i16Arr;
    std::vector<int32_t>     i32Arr;
    std::vector<int64_t>     i64Arr;
    std::vector<float>       fArr;
    std::vector<double>      dArr;
    std::vector<std::string> strArr;
    std::vector<PhotonValue> objArr;

    // Entradas de Hashtable / Dictionary (preserva a ordem, aceita qualquer tipo de chave PhotonValue!)
    uint8_t                                        dictKeyType = 0;
    uint8_t                                        dictValType = 0;
    uint8_t                                        p16ElemType = 0;  // Tipo dos elementos de um NestedArray lido no protocolo 16
    std::vector<std::pair<PhotonValue, PhotonValue>> entries;

    // CustomType / CustomTypeArray opacos (repasse sem perdas de qualquer tipo customizado Unity/PUN!)
    uint8_t                           customCode = 0;
    std::vector<std::vector<uint8_t>> customItems;

    // HashtableArray / DictionaryArray
    std::vector<std::vector<std::pair<PhotonValue, PhotonValue>>> tableArray;

    static PhotonValue make_null() { return {}; }
    static PhotonValue make_bool(bool v) { PhotonValue x; x.kind = ValueKind::Bool; x.bVal = v; return x; }
    static PhotonValue make_byte(uint8_t v) { PhotonValue x; x.kind = ValueKind::Byte; x.u8Val = v; return x; }
    static PhotonValue make_i16(int16_t v) { PhotonValue x; x.kind = ValueKind::Int16; x.i16Val = v; return x; }
    static PhotonValue make_i32(int32_t v) { PhotonValue x; x.kind = ValueKind::Int32; x.i32Val = v; return x; }
    static PhotonValue make_i64(int64_t v) { PhotonValue x; x.kind = ValueKind::Int64; x.i64Val = v; return x; }
    static PhotonValue make_float(float v) { PhotonValue x; x.kind = ValueKind::Float; x.fVal = v; return x; }
    static PhotonValue make_double(double v) { PhotonValue x; x.kind = ValueKind::Double; x.dVal = v; return x; }
    static PhotonValue make_string(std::string s) { PhotonValue x; x.kind = ValueKind::String; x.strVal = std::move(s); return x; }
    static PhotonValue make_bytes(std::vector<uint8_t> b) { PhotonValue x; x.kind = ValueKind::ByteArray; x.bytes = std::move(b); return x; }
    static PhotonValue make_i32_array(std::vector<int32_t> a) { PhotonValue x; x.kind = ValueKind::Int32Array; x.i32Arr = std::move(a); return x; }
    static PhotonValue make_str_array(std::vector<std::string> a) { PhotonValue x; x.kind = ValueKind::StringArray; x.strArr = std::move(a); return x; }
    static PhotonValue make_hashtable(std::vector<std::pair<PhotonValue, PhotonValue>> e = {}) {
        PhotonValue x; x.kind = ValueKind::Hashtable; x.entries = std::move(e); return x;
    }
    static PhotonValue make_custom(uint8_t code, std::vector<uint8_t> raw) {
        PhotonValue x; x.kind = ValueKind::CustomType; x.customCode = code; x.bytes = std::move(raw); return x;
    }

    bool equals_key(const PhotonValue& o) const;
    int32_t as_int(int32_t def = 0) const;
    std::string as_string(const std::string& def = {}) const;
    bool as_bool(bool def = false) const;
};

using ParamMap = std::map<uint8_t, PhotonValue>;

struct InitInfo {
    ProtocolVersion version = ProtocolVersion::V18;
    std::string     appId;
    bool            isV3 = false;
};

struct OperationRequest {
    uint8_t  opCode = 0;
    ParamMap params;
};

struct OperationResponse {
    uint8_t     opCode     = 0;
    int16_t     returnCode = 0;
    std::string debugMessage;
    ParamMap    params;
};

struct EventData {
    uint8_t  code = 0;
    ParamMap params;
};

// Faz o parse do payload da mensagem Init padrão (0xF3 0x00 ...) ou InitV3 (0xF5 ...)
bool parse_init_message(const uint8_t* data, size_t len, InitInfo& out);

// Serializa o InitResponse ([0xF3, 0x01, 0x00])
std::vector<uint8_t> build_init_response();

// Faz o parse do corpo DEPOIS de [0xF3, msgType] (já descriptografado se msgType & 0x80 estava ligado)
bool deserialize_operation_request(ProtocolVersion ver, const uint8_t* data, size_t len, OperationRequest& out);

// Serializa o corpo DEPOIS de [0xF3, msgType] (quem chama põe [0xF3, msgType] na frente e criptografa o corpo se quiser)
std::vector<uint8_t> serialize_operation_response(ProtocolVersion ver, const OperationResponse& resp);
std::vector<uint8_t> serialize_event_data(ProtocolVersion ver, const EventData& ev);

// Helpers para testes unitários
bool deserialize_operation_response(ProtocolVersion ver, const uint8_t* data, size_t len, OperationResponse& out);
bool deserialize_event_data(ProtocolVersion ver, const uint8_t* data, size_t len, EventData& out);
std::vector<uint8_t> serialize_operation_request(ProtocolVersion ver, const OperationRequest& req);

// Helpers de Hashtable (upsert e merge seguindo as regras de propriedades de sala/ator do Photon; null remove a chave)
void hashtable_set(PhotonValue& ht, const PhotonValue& key, const PhotonValue& val);
const PhotonValue* hashtable_find(const PhotonValue& ht, const PhotonValue& key);
void hashtable_merge(PhotonValue& dst, const PhotonValue& patch, bool removeOnNull = true);

}  // namespace sf::photon
