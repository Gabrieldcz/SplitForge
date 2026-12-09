#include "core/photon/photon_protocol.hpp"

#include <algorithm>
#include <cstring>

namespace sf::photon {

bool PhotonValue::equals_key(const PhotonValue& o) const {
    if (kind == o.kind) {
        switch (kind) {
            case ValueKind::Null:   return true;
            case ValueKind::Bool:   return bVal == o.bVal;
            case ValueKind::Byte:   return u8Val == o.u8Val;
            case ValueKind::Int16:  return i16Val == o.i16Val;
            case ValueKind::Int32:  return i32Val == o.i32Val;
            case ValueKind::Int64:  return i64Val == o.i64Val;
            case ValueKind::String: return strVal == o.strVal;
            default:                return false;
        }
    }
    // Igualdade entre tipos diferentes para chaves numéricas (ex.: Byte 255 vs Int32 255)
    auto is_num = [](ValueKind k) {
        return k == ValueKind::Byte || k == ValueKind::Int16 || k == ValueKind::Int32 || k == ValueKind::Int64;
    };
    if (is_num(kind) && is_num(o.kind)) {
        // Compara em 64 bits: truncar para 32 fazia a chave Int64 2^32+1 virar a chave 1
        auto wide = [](const PhotonValue& v) -> int64_t {
            return v.kind == ValueKind::Int64 ? v.i64Val : static_cast<int64_t>(v.as_int());
        };
        return wide(*this) == wide(o);
    }
    return false;
}

int32_t PhotonValue::as_int(int32_t def) const {
    switch (kind) {
        case ValueKind::Byte:  return static_cast<int32_t>(u8Val);
        case ValueKind::Int16: return static_cast<int32_t>(i16Val);
        case ValueKind::Int32: return i32Val;
        case ValueKind::Int64: return static_cast<int32_t>(i64Val);
        case ValueKind::Bool:  return bVal ? 1 : 0;
        default:               return def;
    }
}

std::string PhotonValue::as_string(const std::string& def) const {
    return (kind == ValueKind::String) ? strVal : def;
}

bool PhotonValue::as_bool(bool def) const {
    if (kind == ValueKind::Bool) return bVal;
    if (kind == ValueKind::Byte) return u8Val != 0;
    if (kind == ValueKind::Int32) return i32Val != 0;
    return def;
}

void hashtable_set(PhotonValue& ht, const PhotonValue& key, const PhotonValue& val) {
    if (ht.kind != ValueKind::Hashtable) {
        ht.kind = ValueKind::Hashtable;
        ht.entries.clear();
    }
    for (auto& [k, v] : ht.entries) {
        if (k.equals_key(key)) {
            v = val;
            return;
        }
    }
    ht.entries.emplace_back(key, val);
}

const PhotonValue* hashtable_find(const PhotonValue& ht, const PhotonValue& key) {
    if (ht.kind != ValueKind::Hashtable && ht.kind != ValueKind::Dictionary) return nullptr;
    for (const auto& [k, v] : ht.entries) {
        if (k.equals_key(key)) return &v;
    }
    return nullptr;
}

void hashtable_merge(PhotonValue& dst, const PhotonValue& patch, bool removeOnNull) {
    if (dst.kind != ValueKind::Hashtable) {
        dst.kind = ValueKind::Hashtable;
        dst.entries.clear();
    }
    if (patch.kind != ValueKind::Hashtable && patch.kind != ValueKind::Dictionary) return;
    for (const auto& [k, v] : patch.entries) {
        if (removeOnNull && v.kind == ValueKind::Null) {
            dst.entries.erase(
                std::remove_if(dst.entries.begin(), dst.entries.end(),
                               [&](const auto& pair) { return pair.first.equals_key(k); }),
                dst.entries.end());
        } else {
            hashtable_set(dst, k, v);
        }
    }
}

namespace {

constexpr int kMaxRecursionDepth = 32;
constexpr uint32_t kMaxCollectionCount = 65536;
// Teto de valores por mensagem: vários tipos (Null, BooleanTrue, ByteZero...) não gastam nenhum byte do
// pacote, então só o tamanho do pacote não limita quanta memória um datagrama pequeno pode pedir.
constexpr uint32_t kMaxValuesPerMessage = 16384;

struct ByteReader {
    const uint8_t* ptr = nullptr;
    size_t         len = 0;
    size_t         pos = 0;

    uint32_t valuesLeft = kMaxValuesPerMessage;

    size_t remaining() const { return (pos <= len) ? (len - pos) : 0; }
    // Reserva espaço para 'n' valores antes de alocar a coleção; falha se a mensagem passar do teto.
    bool take_values(size_t n) {
        if (n > valuesLeft) return false;
        valuesLeft -= static_cast<uint32_t>(n);
        return true;
    }

    bool read_u8(uint8_t& out) {
        if (remaining() < 1) return false;
        out = ptr[pos++];
        return true;
    }
    bool read_bytes(uint8_t* dst, size_t n) {
        if (remaining() < n) return false;
        if (n > 0) std::memcpy(dst, ptr + pos, n);
        pos += n;
        return true;
    }
    bool read_u16_le(uint16_t& out) {
        if (remaining() < 2) return false;
        out = static_cast<uint16_t>(ptr[pos] | (static_cast<uint16_t>(ptr[pos + 1]) << 8));
        pos += 2;
        return true;
    }
    bool read_u16_be(uint16_t& out) {
        if (remaining() < 2) return false;
        out = static_cast<uint16_t>((static_cast<uint16_t>(ptr[pos]) << 8) | ptr[pos + 1]);
        pos += 2;
        return true;
    }
    bool read_u32_be(uint32_t& out) {
        if (remaining() < 4) return false;
        out = (static_cast<uint32_t>(ptr[pos]) << 24) |
              (static_cast<uint32_t>(ptr[pos + 1]) << 16) |
              (static_cast<uint32_t>(ptr[pos + 2]) << 8) |
              static_cast<uint32_t>(ptr[pos + 3]);
        pos += 4;
        return true;
    }
    bool read_u64_be(uint64_t& out) {
        uint32_t hi = 0, lo = 0;
        if (!read_u32_be(hi) || !read_u32_be(lo)) return false;
        out = (static_cast<uint64_t>(hi) << 32) | lo;
        return true;
    }
    bool read_f32_le(float& out) {
        uint8_t b[4]{};
        if (!read_bytes(b, 4)) return false;
        std::memcpy(&out, b, 4);
        return true;
    }
    bool read_f64_le(double& out) {
        uint8_t b[8]{};
        if (!read_bytes(b, 8)) return false;
        std::memcpy(&out, b, 8);
        return true;
    }
    bool read_f32_be(float& out) {
        uint32_t u = 0;
        if (!read_u32_be(u)) return false;
        std::memcpy(&out, &u, 4);
        return true;
    }
    bool read_f64_be(double& out) {
        uint64_t u = 0;
        if (!read_u64_be(u)) return false;
        std::memcpy(&out, &u, 8);
        return true;
    }
    bool read_var_u32(uint32_t& out) {
        out = 0;
        int shift = 0;
        while (shift <= 28) {
            uint8_t b = 0;
            if (!read_u8(b)) return false;
            out |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return true;
            shift += 7;
        }
        return false;
    }
    bool read_var_u64(uint64_t& out) {
        out = 0;
        int shift = 0;
        while (shift <= 63) {
            uint8_t b = 0;
            if (!read_u8(b)) return false;
            out |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return true;
            shift += 7;
        }
        return false;
    }
    bool read_zigzag_i32(int32_t& out) {
        uint32_t u = 0;
        if (!read_var_u32(u)) return false;
        out = static_cast<int32_t>((u >> 1) ^ (~(u & 1u) + 1u));
        return true;
    }
    bool read_zigzag_i64(int64_t& out) {
        uint64_t u = 0;
        if (!read_var_u64(u)) return false;
        out = static_cast<int64_t>((u >> 1) ^ (~(u & 1ULL) + 1ULL));
        return true;
    }
};

struct ByteWriter {
    std::vector<uint8_t> buf;

    void write_u8(uint8_t v) { buf.push_back(v); }
    void write_bytes(const void* src, size_t n) {
        if (n == 0) return;
        const auto* p = reinterpret_cast<const uint8_t*>(src);
        buf.insert(buf.end(), p, p + n);
    }
    void write_u16_le(uint16_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    }
    void write_u16_be(uint16_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void write_u32_be(uint32_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void write_u64_be(uint64_t v) {
        write_u32_be(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
        write_u32_be(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    }
    void write_f32_le(float v) {
        uint8_t b[4]{};
        std::memcpy(b, &v, 4);
        write_bytes(b, 4);
    }
    void write_f64_le(double v) {
        uint8_t b[8]{};
        std::memcpy(b, &v, 8);
        write_bytes(b, 8);
    }
    void write_f32_be(float v) {
        uint32_t u = 0;
        std::memcpy(&u, &v, 4);
        write_u32_be(u);
    }
    void write_f64_be(double v) {
        uint64_t u = 0;
        std::memcpy(&u, &v, 8);
        write_u64_be(u);
    }
    void write_var_u32(uint32_t v) {
        while (v >= 0x80u) {
            buf.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
            v >>= 7;
        }
        buf.push_back(static_cast<uint8_t>(v));
    }
    void write_var_u64(uint64_t v) {
        while (v >= 0x80ULL) {
            buf.push_back(static_cast<uint8_t>((v & 0x7FULL) | 0x80ULL));
            v >>= 7;
        }
        buf.push_back(static_cast<uint8_t>(v));
    }
    void write_zigzag_i32(int32_t v) {
        const uint32_t u = (static_cast<uint32_t>(v) << 1) ^ static_cast<uint32_t>(v >> 31);
        write_var_u32(u);
    }
    void write_zigzag_i64(int64_t v) {
        const uint64_t u = (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
        write_var_u64(u);
    }
};

// =========================================================================
// Protocol 18 (GpBinaryV18) — conferido direto no Photon3Unity3D.dll
// =========================================================================
namespace p18 {

enum GpType18 : uint8_t {
    Unknown            = 0,
    Boolean            = 2,
    Byte               = 3,
    Short              = 4,
    Float              = 5,
    Double             = 6,
    String             = 7,
    Null               = 8,
    CompressedInt      = 9,
    CompressedLong     = 10,
    Int1               = 11,
    Int1_              = 12,
    Int2               = 13,
    Int2_              = 14,
    L1                 = 15,
    L1_                = 16,
    L2                 = 17,
    L2_                = 18,
    Custom             = 19,
    Dictionary         = 20,
    Hashtable          = 21,
    ObjectArray        = 23,
    OperationRequest   = 24,
    OperationResponse  = 25,
    EventData          = 26,
    BooleanFalse       = 27,
    BooleanTrue        = 28,
    ShortZero          = 29,
    IntZero            = 30,
    LongZero           = 31,
    FloatZero          = 32,
    DoubleZero         = 33,
    ByteZero           = 34,
    Array              = 64,
    BooleanArray       = 66,
    ByteArray          = 67,
    ShortArray         = 68,
    FloatArray         = 69,
    DoubleArray        = 70,
    StringArray        = 71,
    CompressedIntArray = 73,
    CompressedLongArray= 74,
    CustomTypeArray    = 83,
    DictionaryArray    = 84,
    HashtableArray     = 85,
    CustomTypeSlim     = 128,
};

bool read_value(ByteReader& r, uint8_t gpType, PhotonValue& out, int depth);
void write_value(ByteWriter& w, const PhotonValue& val, bool writeType);

bool read_string_body(ByteReader& r, std::string& out) {
    uint32_t len = 0;
    if (!r.read_var_u32(len) || len > r.remaining()) return false;
    out.resize(len);
    if (len > 0 && !r.read_bytes(reinterpret_cast<uint8_t*>(out.data()), len)) return false;
    return true;
}

void write_string_body(ByteWriter& w, const std::string& s) {
    w.write_var_u32(static_cast<uint32_t>(s.size()));
    w.write_bytes(s.data(), s.size());
}

bool read_hashtable_body(ByteReader& r, std::vector<std::pair<PhotonValue, PhotonValue>>& out, int depth) {
    uint32_t cnt = 0;
    if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || static_cast<size_t>(cnt) * 2u > r.remaining() ||
        !r.take_values(static_cast<size_t>(cnt) * 2u)) return false;
    out.clear();
    out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        uint8_t kt = 0, vt = 0;
        PhotonValue k, v;
        if (!r.read_u8(kt) || !read_value(r, kt, k, depth + 1)) return false;
        if (!r.read_u8(vt) || !read_value(r, vt, v, depth + 1)) return false;
        out.emplace_back(std::move(k), std::move(v));
    }
    return true;
}

bool read_dict_elements(ByteReader& r, uint8_t keyType, uint8_t valType,
                        std::vector<std::pair<PhotonValue, PhotonValue>>& out, int depth) {
    uint32_t cnt = 0;
    if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || static_cast<size_t>(cnt) * 2u > r.remaining() ||
        !r.take_values(static_cast<size_t>(cnt) * 2u)) return false;
    out.clear();
    out.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        uint8_t kt = keyType;
        if (kt == 0 && !r.read_u8(kt)) return false;
        PhotonValue k;
        if (!read_value(r, kt, k, depth + 1)) return false;

        uint8_t vt = valType;
        if (vt == 0 && !r.read_u8(vt)) return false;
        PhotonValue v;
        if (!read_value(r, vt, v, depth + 1)) return false;

        out.emplace_back(std::move(k), std::move(v));
    }
    return true;
}

bool read_value(ByteReader& r, uint8_t gpType, PhotonValue& out, int depth) {
    if (depth > kMaxRecursionDepth) return false;
    out = PhotonValue{};

    if (gpType >= CustomTypeSlim) {
        uint32_t len = 0;
        if (!r.read_var_u32(len) || len > r.remaining()) return false;
        out.kind       = ValueKind::CustomType;
        out.customCode = static_cast<uint8_t>(gpType - CustomTypeSlim);
        out.bytes.resize(len);
        return r.read_bytes(out.bytes.data(), len);
    }

    switch (gpType) {
        case Unknown:
        case Null:
            out.kind = ValueKind::Null;
            return true;
        case BooleanFalse:
            out.kind = ValueKind::Bool; out.bVal = false; return true;
        case BooleanTrue:
            out.kind = ValueKind::Bool; out.bVal = true; return true;
        case Boolean: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Bool; out.bVal = (b != 0); return true;
        }
        case ByteZero:
            out.kind = ValueKind::Byte; out.u8Val = 0; return true;
        case Byte:
            out.kind = ValueKind::Byte; return r.read_u8(out.u8Val);
        case ShortZero:
            out.kind = ValueKind::Int16; out.i16Val = 0; return true;
        case Short: {
            uint16_t u = 0;
            if (!r.read_u16_le(u)) return false;
            out.kind = ValueKind::Int16; out.i16Val = static_cast<int16_t>(u); return true;
        }
        case IntZero:
            out.kind = ValueKind::Int32; out.i32Val = 0; return true;
        case Int1: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Int32; out.i32Val = static_cast<int32_t>(b); return true;
        }
        case Int1_: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Int32; out.i32Val = -static_cast<int32_t>(b); return true;
        }
        case Int2: {
            uint16_t u = 0;
            if (!r.read_u16_le(u)) return false;
            out.kind = ValueKind::Int32; out.i32Val = static_cast<int32_t>(u); return true;
        }
        case Int2_: {
            uint16_t u = 0;
            if (!r.read_u16_le(u)) return false;
            out.kind = ValueKind::Int32; out.i32Val = -static_cast<int32_t>(u); return true;
        }
        case CompressedInt:
            out.kind = ValueKind::Int32; return r.read_zigzag_i32(out.i32Val);
        case LongZero:
            out.kind = ValueKind::Int64; out.i64Val = 0; return true;
        case L1: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Int64; out.i64Val = static_cast<int64_t>(b); return true;
        }
        case L1_: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Int64; out.i64Val = -static_cast<int64_t>(b); return true;
        }
        case L2: {
            uint16_t u = 0;
            if (!r.read_u16_le(u)) return false;
            out.kind = ValueKind::Int64; out.i64Val = static_cast<int64_t>(u); return true;
        }
        case L2_: {
            uint16_t u = 0;
            if (!r.read_u16_le(u)) return false;
            out.kind = ValueKind::Int64; out.i64Val = -static_cast<int64_t>(u); return true;
        }
        case CompressedLong:
            out.kind = ValueKind::Int64; return r.read_zigzag_i64(out.i64Val);
        case FloatZero:
            out.kind = ValueKind::Float; out.fVal = 0.0f; return true;
        case Float:
            out.kind = ValueKind::Float; return r.read_f32_le(out.fVal);
        case DoubleZero:
            out.kind = ValueKind::Double; out.dVal = 0.0; return true;
        case Double:
            out.kind = ValueKind::Double; return r.read_f64_le(out.dVal);
        case String:
            out.kind = ValueKind::String; return read_string_body(r, out.strVal);
        case Custom: {
            uint8_t code = 0;
            uint32_t len = 0;
            if (!r.read_u8(code) || !r.read_var_u32(len) || len > r.remaining()) return false;
            out.kind = ValueKind::CustomType;
            out.customCode = code;
            out.bytes.resize(len);
            return r.read_bytes(out.bytes.data(), len);
        }
        case Hashtable:
            out.kind = ValueKind::Hashtable;
            return read_hashtable_body(r, out.entries, depth + 1);
        case Dictionary:
            out.kind = ValueKind::Dictionary;
            if (!r.read_u8(out.dictKeyType) || !r.read_u8(out.dictValType)) return false;
            return read_dict_elements(r, out.dictKeyType, out.dictValType, out.entries, depth + 1);
        case ObjectArray:
        case Array: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || cnt > r.remaining()) return false;
            out.kind = (gpType == ObjectArray) ? ValueKind::ObjectArray : ValueKind::NestedArray;
            if (!r.take_values(cnt)) return false;
            out.objArr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                uint8_t et = 0;
                if (!r.read_u8(et) || !read_value(r, et, out.objArr[i], depth + 1)) return false;
            }
            return true;
        }
        case BooleanArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount) return false;
            const uint32_t numBytes = (cnt + 7) / 8;
            if (numBytes > r.remaining()) return false;
            out.kind = ValueKind::BoolArray;
            out.boolArr.resize(cnt, false);
            for (uint32_t bIdx = 0; bIdx < numBytes; ++bIdx) {
                uint8_t byteVal = 0;
                if (!r.read_u8(byteVal)) return false;
                for (uint32_t bit = 0; bit < 8 && (bIdx * 8 + bit) < cnt; ++bit) {
                    out.boolArr[bIdx * 8 + bit] = ((byteVal >> bit) & 1u) != 0;
                }
            }
            return true;
        }
        case ByteArray: {
            uint32_t len = 0;
            if (!r.read_var_u32(len) || len > r.remaining()) return false;
            out.kind = ValueKind::ByteArray;
            out.bytes.resize(len);
            return r.read_bytes(out.bytes.data(), len);
        }
        case ShortArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
            out.kind = ValueKind::Int16Array;
            out.i16Arr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                uint16_t u = 0;
                if (!r.read_u16_le(u)) return false;
                out.i16Arr[i] = static_cast<int16_t>(u);
            }
            return true;
        }
        case FloatArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || static_cast<size_t>(cnt) * 4u > r.remaining()) return false;
            out.kind = ValueKind::FloatArray;
            out.fArr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!r.read_f32_le(out.fArr[i])) return false;
            }
            return true;
        }
        case DoubleArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || static_cast<size_t>(cnt) * 8u > r.remaining()) return false;
            out.kind = ValueKind::DoubleArray;
            out.dArr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!r.read_f64_le(out.dArr[i])) return false;
            }
            return true;
        }
        case StringArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || cnt > r.remaining()) return false;
            out.kind = ValueKind::StringArray;
            out.strArr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!read_string_body(r, out.strArr[i])) return false;
            }
            return true;
        }
        case CompressedIntArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || cnt > r.remaining()) return false;
            out.kind = ValueKind::Int32Array;
            out.i32Arr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!r.read_zigzag_i32(out.i32Arr[i])) return false;
            }
            return true;
        }
        case CompressedLongArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || cnt > r.remaining()) return false;
            out.kind = ValueKind::Int64Array;
            out.i64Arr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!r.read_zigzag_i64(out.i64Arr[i])) return false;
            }
            return true;
        }
        case CustomTypeArray: {
            uint32_t cnt = 0;
            uint8_t code = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount || !r.read_u8(code) || cnt > r.remaining()) return false;
            out.kind = ValueKind::CustomTypeArray;
            out.customCode = code;
            out.customItems.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t blen = 0;
                if (!r.read_var_u32(blen) || blen > r.remaining()) return false;
                out.customItems[i].resize(blen);
                if (!r.read_bytes(out.customItems[i].data(), blen)) return false;
            }
            return true;
        }
        case HashtableArray: {
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount) return false;
            out.kind = ValueKind::HashtableArray;
            if (!r.take_values(cnt)) return false;
            out.tableArray.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!read_hashtable_body(r, out.tableArray[i], depth + 1)) return false;
            }
            return true;
        }
        case DictionaryArray: {
            if (!r.read_u8(out.dictKeyType) || !r.read_u8(out.dictValType)) return false;
            uint32_t cnt = 0;
            if (!r.read_var_u32(cnt) || cnt > kMaxCollectionCount) return false;
            out.kind = ValueKind::DictionaryArray;
            if (!r.take_values(cnt)) return false;
            out.tableArray.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (!read_dict_elements(r, out.dictKeyType, out.dictValType, out.tableArray[i], depth + 1)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

void write_hashtable_body(ByteWriter& w, const std::vector<std::pair<PhotonValue, PhotonValue>>& entries) {
    w.write_var_u32(static_cast<uint32_t>(entries.size()));
    for (const auto& [k, v] : entries) {
        write_value(w, k, true);
        write_value(w, v, true);
    }
}

void write_dict_elements(ByteWriter& w, uint8_t keyType, uint8_t valType,
                         const std::vector<std::pair<PhotonValue, PhotonValue>>& entries) {
    w.write_var_u32(static_cast<uint32_t>(entries.size()));
    for (const auto& [k, v] : entries) {
        write_value(w, k, keyType == 0);
        write_value(w, v, valType == 0);
    }
}

void write_value(ByteWriter& w, const PhotonValue& val, bool writeType) {
    switch (val.kind) {
        case ValueKind::Null:
            if (writeType) w.write_u8(Null);
            break;
        case ValueKind::Bool:
            if (writeType) {
                w.write_u8(val.bVal ? BooleanTrue : BooleanFalse);
            } else {
                w.write_u8(val.bVal ? 1 : 0);
            }
            break;
        case ValueKind::Byte:
            if (writeType && val.u8Val == 0) {
                w.write_u8(ByteZero);
            } else {
                if (writeType) w.write_u8(Byte);
                w.write_u8(val.u8Val);
            }
            break;
        case ValueKind::Int16:
            if (writeType && val.i16Val == 0) {
                w.write_u8(ShortZero);
            } else {
                if (writeType) w.write_u8(Short);
                w.write_u16_le(static_cast<uint16_t>(val.i16Val));
            }
            break;
        case ValueKind::Int32:
            if (writeType) {
                if (val.i32Val == 0) {
                    w.write_u8(IntZero);
                } else if (val.i32Val > 0 && val.i32Val <= 255) {
                    w.write_u8(Int1);
                    w.write_u8(static_cast<uint8_t>(val.i32Val));
                } else if (val.i32Val < 0 && val.i32Val >= -255) {
                    w.write_u8(Int1_);
                    w.write_u8(static_cast<uint8_t>(-val.i32Val));
                } else if (val.i32Val > 0 && val.i32Val <= 65535) {
                    w.write_u8(Int2);
                    w.write_u16_le(static_cast<uint16_t>(val.i32Val));
                } else if (val.i32Val < 0 && val.i32Val >= -65535) {
                    w.write_u8(Int2_);
                    w.write_u16_le(static_cast<uint16_t>(-val.i32Val));
                } else {
                    w.write_u8(CompressedInt);
                    w.write_zigzag_i32(val.i32Val);
                }
            } else {
                w.write_zigzag_i32(val.i32Val);
            }
            break;
        case ValueKind::Int64:
            if (writeType && val.i64Val == 0) {
                w.write_u8(LongZero);
            } else {
                if (writeType) w.write_u8(CompressedLong);
                w.write_zigzag_i64(val.i64Val);
            }
            break;
        case ValueKind::Float:
            if (writeType && val.fVal == 0.0f) {
                w.write_u8(FloatZero);
            } else {
                if (writeType) w.write_u8(Float);
                w.write_f32_le(val.fVal);
            }
            break;
        case ValueKind::Double:
            if (writeType && val.dVal == 0.0) {
                w.write_u8(DoubleZero);
            } else {
                if (writeType) w.write_u8(Double);
                w.write_f64_le(val.dVal);
            }
            break;
        case ValueKind::String:
            if (writeType) w.write_u8(String);
            write_string_body(w, val.strVal);
            break;
        case ValueKind::ByteArray:
            if (writeType) w.write_u8(ByteArray);
            w.write_var_u32(static_cast<uint32_t>(val.bytes.size()));
            w.write_bytes(val.bytes.data(), val.bytes.size());
            break;
        case ValueKind::BoolArray: {
            if (writeType) w.write_u8(BooleanArray);
            const uint32_t cnt = static_cast<uint32_t>(val.boolArr.size());
            w.write_var_u32(cnt);
            const uint32_t numBytes = (cnt + 7) / 8;
            for (uint32_t bIdx = 0; bIdx < numBytes; ++bIdx) {
                uint8_t byteVal = 0;
                for (uint32_t bit = 0; bit < 8 && (bIdx * 8 + bit) < cnt; ++bit) {
                    if (val.boolArr[bIdx * 8 + bit]) byteVal |= static_cast<uint8_t>(1u << bit);
                }
                w.write_u8(byteVal);
            }
            break;
        }
        case ValueKind::Int16Array:
            if (writeType) w.write_u8(ShortArray);
            w.write_var_u32(static_cast<uint32_t>(val.i16Arr.size()));
            for (int16_t x : val.i16Arr) w.write_u16_le(static_cast<uint16_t>(x));
            break;
        case ValueKind::Int32Array:
            if (writeType) w.write_u8(CompressedIntArray);
            w.write_var_u32(static_cast<uint32_t>(val.i32Arr.size()));
            for (int32_t x : val.i32Arr) w.write_zigzag_i32(x);
            break;
        case ValueKind::Int64Array:
            if (writeType) w.write_u8(CompressedLongArray);
            w.write_var_u32(static_cast<uint32_t>(val.i64Arr.size()));
            for (int64_t x : val.i64Arr) w.write_zigzag_i64(x);
            break;
        case ValueKind::FloatArray:
            if (writeType) w.write_u8(FloatArray);
            w.write_var_u32(static_cast<uint32_t>(val.fArr.size()));
            for (float x : val.fArr) w.write_f32_le(x);
            break;
        case ValueKind::DoubleArray:
            if (writeType) w.write_u8(DoubleArray);
            w.write_var_u32(static_cast<uint32_t>(val.dArr.size()));
            for (double x : val.dArr) w.write_f64_le(x);
            break;
        case ValueKind::StringArray:
            if (writeType) w.write_u8(StringArray);
            w.write_var_u32(static_cast<uint32_t>(val.strArr.size()));
            for (const auto& s : val.strArr) write_string_body(w, s);
            break;
        case ValueKind::ObjectArray:
        case ValueKind::NestedArray:
            if (writeType) w.write_u8(val.kind == ValueKind::ObjectArray ? ObjectArray : Array);
            w.write_var_u32(static_cast<uint32_t>(val.objArr.size()));
            for (const auto& el : val.objArr) write_value(w, el, true);
            break;
        case ValueKind::Hashtable:
            if (writeType) w.write_u8(Hashtable);
            write_hashtable_body(w, val.entries);
            break;
        case ValueKind::Dictionary:
            if (writeType) w.write_u8(Dictionary);
            w.write_u8(val.dictKeyType);
            w.write_u8(val.dictValType);
            write_dict_elements(w, val.dictKeyType, val.dictValType, val.entries);
            break;
        case ValueKind::CustomType:
            if (writeType) {
                if (val.customCode < 100) {
                    w.write_u8(static_cast<uint8_t>(CustomTypeSlim + val.customCode));
                } else {
                    w.write_u8(Custom);
                    w.write_u8(val.customCode);
                }
            }
            w.write_var_u32(static_cast<uint32_t>(val.bytes.size()));
            w.write_bytes(val.bytes.data(), val.bytes.size());
            break;
        case ValueKind::CustomTypeArray:
            if (writeType) w.write_u8(CustomTypeArray);
            w.write_var_u32(static_cast<uint32_t>(val.customItems.size()));
            w.write_u8(val.customCode);
            for (const auto& item : val.customItems) {
                w.write_var_u32(static_cast<uint32_t>(item.size()));
                w.write_bytes(item.data(), item.size());
            }
            break;
        case ValueKind::HashtableArray:
            if (writeType) w.write_u8(HashtableArray);
            w.write_var_u32(static_cast<uint32_t>(val.tableArray.size()));
            for (const auto& tbl : val.tableArray) write_hashtable_body(w, tbl);
            break;
        case ValueKind::DictionaryArray:
            if (writeType) w.write_u8(DictionaryArray);
            w.write_u8(val.dictKeyType);
            w.write_u8(val.dictValType);
            w.write_var_u32(static_cast<uint32_t>(val.tableArray.size()));
            for (const auto& tbl : val.tableArray) {
                write_dict_elements(w, val.dictKeyType, val.dictValType, tbl);
            }
            break;
    }
}

bool read_param_table(ByteReader& r, ParamMap& out) {
    uint8_t cnt = 0;
    if (!r.read_u8(cnt)) return false;
    out.clear();
    for (uint8_t i = 0; i < cnt; ++i) {
        uint8_t key = 0, type = 0;
        if (!r.read_u8(key) || !r.read_u8(type)) return false;
        PhotonValue val;
        if (!read_value(r, type, val, 0)) return false;
        out[key] = std::move(val);
    }
    return true;
}

void write_param_table(ByteWriter& w, const ParamMap& params) {
    w.write_u8(static_cast<uint8_t>(std::min<size_t>(params.size(), 255)));
    size_t written = 0;
    for (const auto& [k, v] : params) {
        if (written >= 255) break;
        w.write_u8(k);
        write_value(w, v, true);
        ++written;
    }
}

}  // namespace p18

// =========================================================================
// Protocol 16 (GpBinaryV16) — formato big-endian para jogos PUN2 / Photon antigos
// =========================================================================
namespace p16 {

enum GpType16 : uint8_t {
    Unknown      = 0,
    Null         = 42,   // '*'
    Dictionary   = 68,   // 'D'
    StringArray  = 97,   // 'a'
    Byte         = 98,   // 'b'
    Custom       = 99,   // 'c'
    Double       = 100,  // 'd'
    EventData    = 101,  // 'e'
    Float        = 102,  // 'f'
    Hashtable    = 104,  // 'h'
    Integer      = 105,  // 'i'
    Short        = 107,  // 'k'
    Long         = 108,  // 'l'
    IntegerArray = 110,  // 'n'
    Boolean      = 111,  // 'o'
    OpResponse   = 112,  // 'p'
    OpRequest    = 113,  // 'q'
    String       = 115,  // 's'
    ByteArray    = 120,  // 'x'
    Array        = 121,  // 'y'
    ObjectArray  = 122,  // 'z'
};

bool read_value(ByteReader& r, uint8_t gpType, PhotonValue& out, int depth);
void write_value(ByteWriter& w, const PhotonValue& val, bool writeType);

bool read_string_body(ByteReader& r, std::string& out) {
    uint16_t len = 0;
    if (!r.read_u16_be(len) || len > r.remaining()) return false;
    out.resize(len);
    return len == 0 || r.read_bytes(reinterpret_cast<uint8_t*>(out.data()), len);
}

void write_string_body(ByteWriter& w, const std::string& s) {
    const uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    w.write_u16_be(len);
    w.write_bytes(s.data(), len);
}

bool read_value(ByteReader& r, uint8_t gpType, PhotonValue& out, int depth) {
    if (depth > kMaxRecursionDepth) return false;
    out = PhotonValue{};
    switch (gpType) {
        case Unknown:
        case Null:
            out.kind = ValueKind::Null; return true;
        case Boolean: {
            uint8_t b = 0;
            if (!r.read_u8(b)) return false;
            out.kind = ValueKind::Bool; out.bVal = (b != 0); return true;
        }
        case Byte:
            out.kind = ValueKind::Byte; return r.read_u8(out.u8Val);
        case Short: {
            uint16_t u = 0;
            if (!r.read_u16_be(u)) return false;
            out.kind = ValueKind::Int16; out.i16Val = static_cast<int16_t>(u); return true;
        }
        case Integer: {
            uint32_t u = 0;
            if (!r.read_u32_be(u)) return false;
            out.kind = ValueKind::Int32; out.i32Val = static_cast<int32_t>(u); return true;
        }
        case Long: {
            uint64_t u = 0;
            if (!r.read_u64_be(u)) return false;
            out.kind = ValueKind::Int64; out.i64Val = static_cast<int64_t>(u); return true;
        }
        case Float:
            out.kind = ValueKind::Float; return r.read_f32_be(out.fVal);
        case Double:
            out.kind = ValueKind::Double; return r.read_f64_be(out.dVal);
        case String:
            out.kind = ValueKind::String; return read_string_body(r, out.strVal);
        case ByteArray: {
            uint32_t len = 0;
            if (!r.read_u32_be(len) || len > r.remaining()) return false;
            out.kind = ValueKind::ByteArray;
            out.bytes.resize(len);
            return r.read_bytes(out.bytes.data(), len);
        }
        case IntegerArray: {
            uint32_t cnt = 0;
            if (!r.read_u32_be(cnt) || cnt > kMaxCollectionCount || cnt * 4 > r.remaining()) return false;
            out.kind = ValueKind::Int32Array;
            out.i32Arr.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t u = 0;
                if (!r.read_u32_be(u)) return false;
                out.i32Arr[i] = static_cast<int32_t>(u);
            }
            return true;
        }
        case StringArray: {
            uint16_t cnt = 0;
            if (!r.read_u16_be(cnt) || static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
            out.kind = ValueKind::StringArray;
            out.strArr.resize(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                if (!read_string_body(r, out.strArr[i])) return false;
            }
            return true;
        }
        case ObjectArray: {
            uint16_t cnt = 0;
            if (!r.read_u16_be(cnt) || cnt > r.remaining()) return false;
            out.kind = ValueKind::ObjectArray;
            if (!r.take_values(cnt)) return false;
            out.objArr.resize(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                uint8_t et = 0;
                if (!r.read_u8(et) || !read_value(r, et, out.objArr[i], depth + 1)) return false;
            }
            return true;
        }
        case Hashtable: {
            uint16_t cnt = 0;
            if (!r.read_u16_be(cnt) || static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
            out.kind = ValueKind::Hashtable;
            if (!r.take_values(static_cast<size_t>(cnt) * 2u)) return false;
            out.entries.reserve(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                uint8_t kt = 0, vt = 0;
                PhotonValue k, v;
                if (!r.read_u8(kt) || !read_value(r, kt, k, depth + 1)) return false;
                if (!r.read_u8(vt) || !read_value(r, vt, v, depth + 1)) return false;
                out.entries.emplace_back(std::move(k), std::move(v));
            }
            return true;
        }
        case Dictionary: {
            uint16_t cnt = 0;
            if (!r.read_u8(out.dictKeyType) || !r.read_u8(out.dictValType) ||
                !r.read_u16_be(cnt) || static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
            out.kind = ValueKind::Dictionary;
            if (!r.take_values(static_cast<size_t>(cnt) * 2u)) return false;
            out.entries.reserve(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                uint8_t kt = out.dictKeyType;
                if ((kt == 0 || kt == Null) && !r.read_u8(kt)) return false;
                PhotonValue k;
                if (!read_value(r, kt, k, depth + 1)) return false;
                uint8_t vt = out.dictValType;
                if ((vt == 0 || vt == Null) && !r.read_u8(vt)) return false;
                PhotonValue v;
                if (!read_value(r, vt, v, depth + 1)) return false;
                out.entries.emplace_back(std::move(k), std::move(v));
            }
            return true;
        }
        case Custom: {
            uint8_t code = 0;
            uint16_t len = 0;
            if (!r.read_u8(code) || !r.read_u16_be(len) || len > r.remaining()) return false;
            out.kind = ValueKind::CustomType;
            out.customCode = code;
            out.bytes.resize(len);
            return r.read_bytes(out.bytes.data(), len);
        }
        case Array: {
            uint16_t cnt = 0;
            uint8_t elemType = 0;
            if (!r.read_u16_be(cnt) || !r.read_u8(elemType)) return false;
            if (elemType == Byte) {
                if (cnt > r.remaining()) return false;
                out.kind = ValueKind::ByteArray;
                out.bytes.resize(cnt);
                return r.read_bytes(out.bytes.data(), cnt);
            }
            if (elemType == Boolean) {
                if (cnt > r.remaining()) return false;
                out.kind = ValueKind::BoolArray;
                out.boolArr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint8_t b = 0;
                    if (!r.read_u8(b)) return false;
                    out.boolArr[i] = (b != 0);
                }
                return true;
            }
            if (elemType == Short) {
                if (static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
                out.kind = ValueKind::Int16Array;
                out.i16Arr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint16_t u = 0;
                    if (!r.read_u16_be(u)) return false;
                    out.i16Arr[i] = static_cast<int16_t>(u);
                }
                return true;
            }
            if (elemType == Integer) {
                if (static_cast<size_t>(cnt) * 4u > r.remaining()) return false;
                out.kind = ValueKind::Int32Array;
                out.i32Arr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint32_t u = 0;
                    if (!r.read_u32_be(u)) return false;
                    out.i32Arr[i] = static_cast<int32_t>(u);
                }
                return true;
            }
            if (elemType == Long) {
                if (static_cast<size_t>(cnt) * 8u > r.remaining()) return false;
                out.kind = ValueKind::Int64Array;
                out.i64Arr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint64_t u = 0;
                    if (!r.read_u64_be(u)) return false;
                    out.i64Arr[i] = static_cast<int64_t>(u);
                }
                return true;
            }
            if (elemType == Float) {
                if (static_cast<size_t>(cnt) * 4u > r.remaining()) return false;
                out.kind = ValueKind::FloatArray;
                out.fArr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    if (!r.read_f32_be(out.fArr[i])) return false;
                }
                return true;
            }
            if (elemType == Double) {
                if (static_cast<size_t>(cnt) * 8u > r.remaining()) return false;
                out.kind = ValueKind::DoubleArray;
                out.dArr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    if (!r.read_f64_be(out.dArr[i])) return false;
                }
                return true;
            }
            if (elemType == String) {
                if (static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
                out.kind = ValueKind::StringArray;
                out.strArr.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    if (!read_string_body(r, out.strArr[i])) return false;
                }
                return true;
            }
            if (elemType == Custom) {
                uint8_t code = 0;
                if (!r.read_u8(code) || static_cast<size_t>(cnt) * 2u > r.remaining()) return false;
                out.kind = ValueKind::CustomTypeArray;
                out.customCode = code;
                out.customItems.resize(cnt);
                for (uint16_t i = 0; i < cnt; ++i) {
                    uint16_t blen = 0;
                    if (!r.read_u16_be(blen) || blen > r.remaining()) return false;
                    out.customItems[i].resize(blen);
                    if (!r.read_bytes(out.customItems[i].data(), blen)) return false;
                }
                return true;
            }
            if (elemType != Null && cnt > r.remaining()) return false;
            out.kind        = ValueKind::NestedArray;
            out.p16ElemType = elemType;  // guardado para reenviar com o mesmo tipo (ex. int[][] continua int[][])
            if (!r.take_values(cnt)) return false;
            out.objArr.resize(cnt);
            for (uint16_t i = 0; i < cnt; ++i) {
                if (!read_value(r, elemType, out.objArr[i], depth + 1)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

void write_value(ByteWriter& w, const PhotonValue& val, bool writeType) {
    switch (val.kind) {
        case ValueKind::Null:
            if (writeType) w.write_u8(Null);
            break;
        case ValueKind::Bool:
            if (writeType) w.write_u8(Boolean);
            w.write_u8(val.bVal ? 1 : 0);
            break;
        case ValueKind::Byte:
            if (writeType) w.write_u8(Byte);
            w.write_u8(val.u8Val);
            break;
        case ValueKind::Int16:
            if (writeType) w.write_u8(Short);
            w.write_u16_be(static_cast<uint16_t>(val.i16Val));
            break;
        case ValueKind::Int32:
            if (writeType) w.write_u8(Integer);
            w.write_u32_be(static_cast<uint32_t>(val.i32Val));
            break;
        case ValueKind::Int64:
            if (writeType) w.write_u8(Long);
            w.write_u64_be(static_cast<uint64_t>(val.i64Val));
            break;
        case ValueKind::Float:
            if (writeType) w.write_u8(Float);
            w.write_f32_be(val.fVal);
            break;
        case ValueKind::Double:
            if (writeType) w.write_u8(Double);
            w.write_f64_be(val.dVal);
            break;
        case ValueKind::String:
            if (writeType) w.write_u8(String);
            write_string_body(w, val.strVal);
            break;
        case ValueKind::ByteArray:
            if (writeType) w.write_u8(ByteArray);
            w.write_u32_be(static_cast<uint32_t>(val.bytes.size()));
            w.write_bytes(val.bytes.data(), val.bytes.size());
            break;
        case ValueKind::BoolArray:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.boolArr.size()));
            w.write_u8(Boolean);
            for (bool b : val.boolArr) w.write_u8(b ? 1 : 0);
            break;
        case ValueKind::Int16Array:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.i16Arr.size()));
            w.write_u8(Short);
            for (int16_t x : val.i16Arr) w.write_u16_be(static_cast<uint16_t>(x));
            break;
        case ValueKind::Int32Array:
            if (writeType) w.write_u8(IntegerArray);
            w.write_u32_be(static_cast<uint32_t>(val.i32Arr.size()));
            for (int32_t x : val.i32Arr) w.write_u32_be(static_cast<uint32_t>(x));
            break;
        case ValueKind::Int64Array:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.i64Arr.size()));
            w.write_u8(Long);
            for (int64_t x : val.i64Arr) w.write_u64_be(static_cast<uint64_t>(x));
            break;
        case ValueKind::FloatArray:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.fArr.size()));
            w.write_u8(Float);
            for (float x : val.fArr) w.write_f32_be(x);
            break;
        case ValueKind::DoubleArray:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.dArr.size()));
            w.write_u8(Double);
            for (double x : val.dArr) w.write_f64_be(x);
            break;
        case ValueKind::StringArray:
            if (writeType) w.write_u8(StringArray);
            w.write_u16_be(static_cast<uint16_t>(val.strArr.size()));
            for (const auto& s : val.strArr) write_string_body(w, s);
            break;
        case ValueKind::NestedArray:
            if (val.p16ElemType != 0) {
                // Array tipado ('y') como chegou: mesmo tipo de elemento, elementos sem o byte de tipo
                if (writeType) w.write_u8(Array);
                w.write_u16_be(static_cast<uint16_t>(val.objArr.size()));
                w.write_u8(val.p16ElemType);
                for (const auto& el : val.objArr) {
                    if (val.p16ElemType != Array) {
                        write_value(w, el, false);
                        continue;
                    }
                    // Elementos 'y': int[], byte[] e string[] têm tipo próprio no topo ('n', 'x', 'a'), mas dentro de
                    // um 'y' precisam do formato de array tipado (contagem de 16 bits + tipo do elemento)
                    if (el.kind == ValueKind::Int32Array) {
                        w.write_u16_be(static_cast<uint16_t>(el.i32Arr.size()));
                        w.write_u8(Integer);
                        for (int32_t x : el.i32Arr) w.write_u32_be(static_cast<uint32_t>(x));
                    } else if (el.kind == ValueKind::ByteArray) {
                        w.write_u16_be(static_cast<uint16_t>(el.bytes.size()));
                        w.write_u8(Byte);
                        w.write_bytes(el.bytes.data(), el.bytes.size());
                    } else if (el.kind == ValueKind::StringArray) {
                        w.write_u16_be(static_cast<uint16_t>(el.strArr.size()));
                        w.write_u8(String);
                        for (const auto& str : el.strArr) write_string_body(w, str);
                    } else {
                        write_value(w, el, false);
                    }
                }
                break;
            }
            [[fallthrough]];
        case ValueKind::ObjectArray:
            if (writeType) w.write_u8(ObjectArray);
            w.write_u16_be(static_cast<uint16_t>(val.objArr.size()));
            for (const auto& el : val.objArr) write_value(w, el, true);
            break;
        case ValueKind::Hashtable:
            if (writeType) w.write_u8(Hashtable);
            w.write_u16_be(static_cast<uint16_t>(val.entries.size()));
            for (const auto& [k, v] : val.entries) {
                write_value(w, k, true);
                write_value(w, v, true);
            }
            break;
        case ValueKind::Dictionary:
            if (writeType) w.write_u8(Dictionary);
            w.write_u8(val.dictKeyType);
            w.write_u8(val.dictValType);
            w.write_u16_be(static_cast<uint16_t>(val.entries.size()));
            for (const auto& [k, v] : val.entries) {
                write_value(w, k, val.dictKeyType == 0 || val.dictKeyType == Null);
                write_value(w, v, val.dictValType == 0 || val.dictValType == Null);
            }
            break;
        case ValueKind::CustomType:
            if (writeType) w.write_u8(Custom);
            w.write_u8(val.customCode);
            w.write_u16_be(static_cast<uint16_t>(val.bytes.size()));
            w.write_bytes(val.bytes.data(), val.bytes.size());
            break;
        case ValueKind::CustomTypeArray:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.customItems.size()));
            w.write_u8(Custom);
            w.write_u8(val.customCode);
            for (const auto& item : val.customItems) {
                w.write_u16_be(static_cast<uint16_t>(item.size()));
                w.write_bytes(item.data(), item.size());
            }
            break;
        case ValueKind::HashtableArray:
            if (writeType) w.write_u8(Array);
            w.write_u16_be(static_cast<uint16_t>(val.tableArray.size()));
            w.write_u8(Hashtable);
            for (const auto& tbl : val.tableArray) {
                w.write_u16_be(static_cast<uint16_t>(tbl.size()));
                for (const auto& [k, v] : tbl) {
                    write_value(w, k, true);
                    write_value(w, v, true);
                }
            }
            break;
        case ValueKind::DictionaryArray:
            if (writeType) w.write_u8(ObjectArray);
            w.write_u16_be(static_cast<uint16_t>(val.tableArray.size()));
            for (const auto& tbl : val.tableArray) {
                PhotonValue d;
                d.kind = ValueKind::Dictionary;
                d.dictKeyType = val.dictKeyType;
                d.dictValType = val.dictValType;
                d.entries = tbl;
                write_value(w, d, true);
            }
            break;
    }
}

bool read_param_table(ByteReader& r, ParamMap& out) {
    uint16_t cnt = 0;
    if (!r.read_u16_be(cnt) || cnt > 255) return false;
    out.clear();
    for (uint16_t i = 0; i < cnt; ++i) {
        uint8_t key = 0, type = 0;
        if (!r.read_u8(key) || !r.read_u8(type)) return false;
        PhotonValue val;
        if (!read_value(r, type, val, 0)) return false;
        out[key] = std::move(val);
    }
    return true;
}

void write_param_table(ByteWriter& w, const ParamMap& params) {
    w.write_u16_be(static_cast<uint16_t>(params.size()));
    for (const auto& [k, v] : params) {
        w.write_u8(k);
        write_value(w, v, true);
    }
}

}  // namespace p16

}  // namespace

bool parse_init_message(const uint8_t* data, size_t len, InitInfo& out) {
    if (!data || len < 4) return false;
    out = InitInfo{};

    // Init padrão do Photon: [0xF3, 0x00, protoMajor(1), protoMinor(6|8), sdkId, ver..., appId(32B)]
    if (data[0] == 0xF3 && data[1] == 0x00) {
        out.isV3    = false;
        out.version = (data[3] == 6) ? ProtocolVersion::V16 : ProtocolVersion::V18;
        if (len >= 10) {
            size_t end = 9;
            while (end < len && end < 41 && data[end] != 0) ++end;
            out.appId.assign(reinterpret_cast<const char*>(data + 9), end - 9);
        }
        return true;
    }

    // Photon InitV3: [0xF5, flagsHi, flagsLo, proto(16|18), clientVer(4B), sdkId, appIdLen, appId...]
    if (data[0] == 0xF5 && len >= 9) {
        out.isV3    = true;
        out.version = (data[3] == 16) ? ProtocolVersion::V16 : ProtocolVersion::V18;
        if (len >= 10) {
            const uint8_t appLen = data[9];
            if (static_cast<size_t>(10 + appLen) <= len) {
                out.appId.assign(reinterpret_cast<const char*>(data + 10), appLen);
            }
        }
        return true;
    }
    return false;
}

std::vector<uint8_t> build_init_response() {
    return {0xF3, 0x01, 0x00};
}

bool deserialize_operation_request(ProtocolVersion ver, const uint8_t* data, size_t len, OperationRequest& out) {
    ByteReader r{data, len, 0};
    out = OperationRequest{};
    if (!r.read_u8(out.opCode)) return false;
    return (ver == ProtocolVersion::V18) ? p18::read_param_table(r, out.params) : p16::read_param_table(r, out.params);
}

std::vector<uint8_t> serialize_operation_request(ProtocolVersion ver, const OperationRequest& req) {
    ByteWriter w;
    w.write_u8(req.opCode);
    if (ver == ProtocolVersion::V18) p18::write_param_table(w, req.params);
    else p16::write_param_table(w, req.params);
    return w.buf;
}

std::vector<uint8_t> serialize_operation_response(ProtocolVersion ver, const OperationResponse& resp) {
    ByteWriter w;
    w.write_u8(resp.opCode);
    if (ver == ProtocolVersion::V18) {
        w.write_u16_le(static_cast<uint16_t>(resp.returnCode));
        if (resp.debugMessage.empty()) {
            w.write_u8(p18::Null);
        } else {
            w.write_u8(p18::String);
            p18::write_string_body(w, resp.debugMessage);
        }
        p18::write_param_table(w, resp.params);
    } else {
        w.write_u16_be(static_cast<uint16_t>(resp.returnCode));
        if (resp.debugMessage.empty()) {
            w.write_u8(p16::Null);
        } else {
            w.write_u8(p16::String);
            p16::write_string_body(w, resp.debugMessage);
        }
        p16::write_param_table(w, resp.params);
    }
    return w.buf;
}

bool deserialize_operation_response(ProtocolVersion ver, const uint8_t* data, size_t len, OperationResponse& out) {
    ByteReader r{data, len, 0};
    out = OperationResponse{};
    if (!r.read_u8(out.opCode)) return false;
    uint16_t rc = 0;
    if (ver == ProtocolVersion::V18) {
        if (!r.read_u16_le(rc)) return false;
        out.returnCode = static_cast<int16_t>(rc);
        uint8_t dbgType = 0;
        if (!r.read_u8(dbgType)) return false;
        if (dbgType == p18::String && !p18::read_string_body(r, out.debugMessage)) return false;
        return p18::read_param_table(r, out.params);
    }
    if (!r.read_u16_be(rc)) return false;
    out.returnCode = static_cast<int16_t>(rc);
    uint8_t dbgType = 0;
    if (!r.read_u8(dbgType)) return false;
    if (dbgType == p16::String && !p16::read_string_body(r, out.debugMessage)) return false;
    return p16::read_param_table(r, out.params);
}

std::vector<uint8_t> serialize_event_data(ProtocolVersion ver, const EventData& ev) {
    ByteWriter w;
    w.write_u8(ev.code);
    if (ver == ProtocolVersion::V18) p18::write_param_table(w, ev.params);
    else p16::write_param_table(w, ev.params);
    return w.buf;
}

bool deserialize_event_data(ProtocolVersion ver, const uint8_t* data, size_t len, EventData& out) {
    ByteReader r{data, len, 0};
    out = EventData{};
    if (!r.read_u8(out.code)) return false;
    return (ver == ProtocolVersion::V18) ? p18::read_param_table(r, out.params) : p16::read_param_table(r, out.params);
}

}  // namespace sf::photon
