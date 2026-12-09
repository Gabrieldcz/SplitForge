#include "core/photon/photon_crypto.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>

namespace sf::photon {

namespace {

// Inteiro sem sinal de precisão arbitrária representado na base 2^32 (limbs little-endian)
struct BigUInt {
    std::vector<uint32_t> limbs;

    void trim() {
        while (!limbs.empty() && limbs.back() == 0) limbs.pop_back();
    }

    bool is_zero() const { return limbs.empty(); }

    static BigUInt from_be(const std::vector<uint8_t>& be) {
        BigUInt r;
        size_t start = 0;
        while (start < be.size() && be[start] == 0) ++start;
        const size_t n = be.size() - start;
        if (n == 0) return r;
        const size_t nLimbs = (n + 3) / 4;
        r.limbs.assign(nLimbs, 0);
        for (size_t i = 0; i < n; ++i) {
            const uint8_t b = be[be.size() - 1 - i];
            r.limbs[i / 4] |= static_cast<uint32_t>(b) << ((i % 4) * 8);
        }
        r.trim();
        return r;
    }

    std::vector<uint8_t> to_be_stripped() const {
        if (limbs.empty()) return {0};
        std::vector<uint8_t> out;
        out.reserve(limbs.size() * 4);
        for (size_t i = limbs.size(); i-- > 0;) {
            const uint32_t w = limbs[i];
            out.push_back(static_cast<uint8_t>((w >> 24) & 0xFF));
            out.push_back(static_cast<uint8_t>((w >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((w >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(w & 0xFF));
        }
        size_t lead = 0;
        while (lead + 1 < out.size() && out[lead] == 0) ++lead;
        if (lead > 0) out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(lead));
        return out;
    }

    static int cmp(const BigUInt& a, const BigUInt& b) {
        if (a.limbs.size() != b.limbs.size()) return (a.limbs.size() < b.limbs.size()) ? -1 : 1;
        for (size_t i = a.limbs.size(); i-- > 0;) {
            if (a.limbs[i] != b.limbs[i]) return (a.limbs[i] < b.limbs[i]) ? -1 : 1;
        }
        return 0;
    }

    static BigUInt sub(const BigUInt& a, const BigUInt& b) {
        BigUInt r;
        r.limbs.resize(a.limbs.size(), 0);
        uint64_t borrow = 0;
        for (size_t i = 0; i < a.limbs.size(); ++i) {
            const uint64_t av = a.limbs[i];
            const uint64_t bv = (i < b.limbs.size()) ? b.limbs[i] : 0;
            const uint64_t diff = av - bv - borrow;
            r.limbs[i] = static_cast<uint32_t>(diff & 0xFFFFFFFFULL);
            borrow = (av < bv + borrow) ? 1ULL : 0ULL;
        }
        r.trim();
        return r;
    }

    static BigUInt mul(const BigUInt& a, const BigUInt& b) {
        if (a.is_zero() || b.is_zero()) return {};
        BigUInt r;
        r.limbs.assign(a.limbs.size() + b.limbs.size(), 0);
        for (size_t i = 0; i < a.limbs.size(); ++i) {
            uint64_t carry = 0;
            const uint64_t ai = a.limbs[i];
            for (size_t j = 0; j < b.limbs.size(); ++j) {
                const uint64_t cur = r.limbs[i + j] + ai * b.limbs[j] + carry;
                r.limbs[i + j] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
                carry = cur >> 32;
            }
            size_t k = i + b.limbs.size();
            while (carry > 0) {
                if (k >= r.limbs.size()) r.limbs.push_back(0);
                const uint64_t cur = r.limbs[k] + carry;
                r.limbs[k] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
                carry = cur >> 32;
                ++k;
            }
        }
        r.trim();
        return r;
    }

    size_t bit_length() const {
        if (limbs.empty()) return 0;
        uint32_t top = limbs.back();
        size_t bits = (limbs.size() - 1) * 32;
        while (top > 0) {
            ++bits;
            top >>= 1;
        }
        return bits;
    }

    bool get_bit(size_t idx) const {
        const size_t w = idx / 32;
        if (w >= limbs.size()) return false;
        return ((limbs[w] >> (idx % 32)) & 1u) != 0;
    }

    void shl1_add_bit(bool bit) {
        uint32_t carry = bit ? 1u : 0u;
        for (size_t i = 0; i < limbs.size(); ++i) {
            const uint32_t nextCarry = limbs[i] >> 31;
            limbs[i] = (limbs[i] << 1) | carry;
            carry = nextCarry;
        }
        if (carry) limbs.push_back(carry);
    }

    static BigUInt mod(const BigUInt& a, const BigUInt& m) {
        if (m.is_zero()) return {};
        if (cmp(a, m) < 0) return a;
        // Divisão longa binária rápida por deslocamento e subtração (expoente de 160 bits * módulo de 768 bits leva < 1,5 ms em Release!)
        BigUInt rem;
        const size_t bits = a.bit_length();
        for (size_t i = bits; i-- > 0;) {
            rem.shl1_add_bit(a.get_bit(i));
            if (cmp(rem, m) >= 0) {
                rem = sub(rem, m);
            }
        }
        return rem;
    }

    static BigUInt mul_mod(const BigUInt& a, const BigUInt& b, const BigUInt& m) {
        return mod(mul(a, b), m);
    }
};

}  // namespace

const std::vector<uint8_t>& oakley_prime_768_be() {
    // Conferido direto no Photon3Unity3D.dll (OakleyGroups.OakleyPrime768, primo de 96 bytes do Grupo 1 da RFC 2409)
    static const std::vector<uint8_t> kPrime = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xC9, 0x0F, 0xDA, 0xA2, 0x21, 0x68, 0xC2, 0x34,
        0xC4, 0xC6, 0x62, 0x8B, 0x80, 0xDC, 0x1C, 0xD1, 0x29, 0x02, 0x4E, 0x08, 0x8A, 0x67, 0xCC, 0x74,
        0x02, 0x0B, 0xBE, 0xA6, 0x3B, 0x13, 0x9B, 0x22, 0x51, 0x4A, 0x08, 0x79, 0x8E, 0x34, 0x04, 0xDD,
        0xEF, 0x95, 0x19, 0xB3, 0xCD, 0x3A, 0x43, 0x1B, 0x30, 0x2B, 0x0A, 0x6D, 0xF2, 0x5F, 0x14, 0x37,
        0x4F, 0xE1, 0x35, 0x6D, 0x6D, 0x51, 0xC2, 0x45, 0xE4, 0x85, 0xB5, 0x76, 0x62, 0x5E, 0x7E, 0xC6,
        0xF4, 0x4C, 0x42, 0xE9, 0xA6, 0x3A, 0x36, 0x20, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    return kPrime;
}

std::vector<uint8_t> bigint_mod_pow_be(const std::vector<uint8_t>& baseBe,
                                       const std::vector<uint8_t>& expBe,
                                       const std::vector<uint8_t>& modBe) {
    const BigUInt m = BigUInt::from_be(modBe);
    if (m.is_zero()) return {};
    BigUInt base = BigUInt::mod(BigUInt::from_be(baseBe), m);
    const BigUInt exp = BigUInt::from_be(expBe);

    BigUInt result;
    result.limbs.push_back(1);
    const size_t bits = exp.bit_length();
    for (size_t i = 0; i < bits; ++i) {
        if (exp.get_bit(i)) {
            result = BigUInt::mul_mod(result, base, m);
        }
        if (i + 1 < bits) {
            base = BigUInt::mul_mod(base, base, m);
        }
    }
    return result.to_be_stripped();
}

bool random_bytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return false;
    return BCryptGenRandom(nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool sha256_bytes(const uint8_t* data, size_t len, std::array<uint8_t, 32>& outHash) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;

    DWORD objLen = 0, resLen = 0;
    bool ok = false;
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &resLen, 0) == 0) {
        std::vector<uint8_t> obj(objLen);
        if (BCryptCreateHash(hAlg, &hHash, obj.data(), objLen, nullptr, 0, 0) == 0) {
            if (BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
                BCryptFinishHash(hHash, outHash.data(), static_cast<ULONG>(outHash.size()), 0) == 0) {
                ok = true;
            }
            BCryptDestroyHash(hHash);
        }
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool aes256_cbc_encrypt(const std::array<uint8_t, 32>& key,
                        const uint8_t* plain, size_t plainLen,
                        std::vector<uint8_t>& outCipher) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;

    bool ok = false;
    const wchar_t* mode = BCRYPT_CHAIN_MODE_CBC;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(mode)),
                          static_cast<ULONG>((wcslen(mode) + 1) * sizeof(wchar_t)), 0) == 0) {
        DWORD objLen = 0, resLen = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &resLen, 0) == 0) {
            std::vector<uint8_t> keyObj(objLen);
            if (BCryptGenerateSymmetricKey(hAlg, &hKey, keyObj.data(), objLen,
                                           const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) == 0) {
                uint8_t iv[16]{};  // O DiffieHellmanCryptoProvider do Photon usa IV de 16 bytes zerados + padding PKCS7
                ULONG cbCipher = 0;
                if (BCryptEncrypt(hKey, const_cast<PUCHAR>(plain), static_cast<ULONG>(plainLen),
                                  nullptr, iv, sizeof(iv), nullptr, 0, &cbCipher, BCRYPT_BLOCK_PADDING) == 0) {
                    std::memset(iv, 0, sizeof(iv));
                    outCipher.resize(cbCipher);
                    ULONG cbWritten = 0;
                    if (BCryptEncrypt(hKey, const_cast<PUCHAR>(plain), static_cast<ULONG>(plainLen),
                                      nullptr, iv, sizeof(iv), outCipher.data(), cbCipher, &cbWritten, BCRYPT_BLOCK_PADDING) == 0) {
                        outCipher.resize(cbWritten);
                        ok = true;
                    }
                }
                BCryptDestroyKey(hKey);
            }
        }
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool aes256_cbc_decrypt(const std::array<uint8_t, 32>& key,
                        const uint8_t* cipher, size_t cipherLen,
                        std::vector<uint8_t>& outPlain) {
    if (!cipher || cipherLen == 0 || (cipherLen % 16) != 0) return false;
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;

    bool ok = false;
    const wchar_t* mode = BCRYPT_CHAIN_MODE_CBC;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(mode)),
                          static_cast<ULONG>((wcslen(mode) + 1) * sizeof(wchar_t)), 0) == 0) {
        DWORD objLen = 0, resLen = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &resLen, 0) == 0) {
            std::vector<uint8_t> keyObj(objLen);
            if (BCryptGenerateSymmetricKey(hAlg, &hKey, keyObj.data(), objLen,
                                           const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) == 0) {
                uint8_t iv[16]{};
                ULONG cbPlain = 0;
                if (BCryptDecrypt(hKey, const_cast<PUCHAR>(cipher), static_cast<ULONG>(cipherLen),
                                  nullptr, iv, sizeof(iv), nullptr, 0, &cbPlain, BCRYPT_BLOCK_PADDING) == 0) {
                    std::memset(iv, 0, sizeof(iv));
                    outPlain.resize(cbPlain);
                    ULONG cbWritten = 0;
                    if (BCryptDecrypt(hKey, const_cast<PUCHAR>(cipher), static_cast<ULONG>(cipherLen),
                                      nullptr, iv, sizeof(iv), outPlain.data(), cbPlain, &cbWritten, BCRYPT_BLOCK_PADDING) == 0) {
                        outPlain.resize(cbWritten);
                        ok = true;
                    }
                }
                BCryptDestroyKey(hKey);
            }
        }
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool PhotonCryptoSession::init_from_client_public_key(const std::vector<uint8_t>& clientPubBe,
                                                      std::vector<uint8_t>& outServerPubBe) {
    // Segredo DH aleatório de 160 bits (igual a DiffieHellmanCryptoProvider.GenerateRandomSecret(160))
    std::vector<uint8_t> secret(20, 0);
    if (!random_bytes(secret.data(), secret.size())) return false;
    secret[0] |= 0x40;  // Garante um bit alto não trivial
    return init_deterministic_for_test(secret, clientPubBe, outServerPubBe);
}

bool PhotonCryptoSession::init_deterministic_for_test(const std::vector<uint8_t>& serverSecretBe,
                                                      const std::vector<uint8_t>& clientPubBe,
                                                      std::vector<uint8_t>& outServerPubBe) {
    if (serverSecretBe.empty() || clientPubBe.empty()) return false;
    const auto& prime = oakley_prime_768_be();
    // Chave pública do cliente tem que estar em [2, p-2]: 0, 1 e p-1 dão um segredo compartilhado conhecido, e
    // valores >= p (ou gigantes) não são chaves válidas e só gastam CPU do servidor
    {
        size_t start = 0;
        while (start < clientPubBe.size() && clientPubBe[start] == 0) ++start;
        const size_t n = clientPubBe.size() - start;
        if (n == 0 || n > prime.size()) return false;
        if (n == 1 && clientPubBe[start] == 1) return false;
        if (n == prime.size()) {
            std::vector<uint8_t> pMenos1 = prime;
            pMenos1.back() -= 1;
            if (!std::lexicographical_compare(clientPubBe.begin() + static_cast<ptrdiff_t>(start), clientPubBe.end(),
                                              pMenos1.begin(), pMenos1.end())) {
                return false;  // >= p-1
            }
        }
    }
    const std::vector<uint8_t> gen{kOakleyGenerator};

    outServerPubBe = bigint_mod_pow_be(gen, serverSecretBe, prime);
    const std::vector<uint8_t> sharedBe = bigint_mod_pow_be(clientPubBe, serverSecretBe, prime);
    if (outServerPubBe.empty() || sharedBe.empty()) return false;

    if (!sha256_bytes(sharedBe.data(), sharedBe.size(), aesKey_)) return false;
    ready_ = true;
    return true;
}

bool PhotonCryptoSession::encrypt(const uint8_t* plain, size_t len, std::vector<uint8_t>& outCipher) const {
    if (!ready_) return false;
    return aes256_cbc_encrypt(aesKey_, plain, len, outCipher);
}

bool PhotonCryptoSession::decrypt(const uint8_t* cipher, size_t len, std::vector<uint8_t>& outPlain) const {
    if (!ready_) return false;
    return aes256_cbc_decrypt(aesKey_, cipher, len, outPlain);
}

}  // namespace sf::photon
