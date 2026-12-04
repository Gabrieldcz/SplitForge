#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace sf::photon {

// Exponenciação modular pura de inteiros grandes sem sinal (aceita módulos de até 1536 bits)
// Entradas e saída são arrays de bytes big-endian sem sinal; a saída vem sem os bytes zero à esquerda
// (igual a ExitGames DiffieHellmanCryptoProvider.MsBigIntArrayToPhotonBigIntArray).
std::vector<uint8_t> bigint_mod_pow_be(const std::vector<uint8_t>& baseBe,
                                       const std::vector<uint8_t>& expBe,
                                       const std::vector<uint8_t>& modBe);

// Primo exato de 768 bits do Grupo 1 Oakley da RFC 2409 (conferido com Photon3Unity3D.dll OakleyGroups.OakleyPrime768)
const std::vector<uint8_t>& oakley_prime_768_be();
constexpr uint8_t kOakleyGenerator = 22;

// SHA-256 e AES-256-CBC via BCrypt do Windows (IV de 16 bytes zerados, padding PKCS7 — igual ao DiffieHellmanCryptoProvider)
bool sha256_bytes(const uint8_t* data, size_t len, std::array<uint8_t, 32>& outHash);
bool random_bytes(uint8_t* out, size_t len);
bool aes256_cbc_encrypt(const std::array<uint8_t, 32>& key,
                        const uint8_t* plain, size_t plainLen,
                        std::vector<uint8_t>& outCipher);
bool aes256_cbc_decrypt(const std::array<uint8_t, 32>& key,
                        const uint8_t* cipher, size_t cipherLen,
                        std::vector<uint8_t>& outPlain);

class PhotonCryptoSession {
public:
    PhotonCryptoSession() = default;

    // Gera um segredo DH aleatório de 160 bits do servidor, calcula a chave pública do servidor e deriva a chave AES-256 a partir de clientPubBe.
    bool init_from_client_public_key(const std::vector<uint8_t>& clientPubBe,
                                     std::vector<uint8_t>& outServerPubBe);

    // Inicializador determinístico para testes unitários (usa o segredo do servidor fornecido em vez do CSPRNG)
    bool init_deterministic_for_test(const std::vector<uint8_t>& serverSecretBe,
                                     const std::vector<uint8_t>& clientPubBe,
                                     std::vector<uint8_t>& outServerPubBe);

    bool is_ready() const { return ready_; }
    const std::array<uint8_t, 32>& aes_key() const { return aesKey_; }

    bool encrypt(const uint8_t* plain, size_t len, std::vector<uint8_t>& outCipher) const;
    bool decrypt(const uint8_t* cipher, size_t len, std::vector<uint8_t>& outPlain) const;

private:
    bool                    ready_ = false;
    std::array<uint8_t, 32> aesKey_{};
};

}  // namespace sf::photon
