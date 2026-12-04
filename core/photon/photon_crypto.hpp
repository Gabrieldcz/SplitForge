#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace sf::photon {

// Pure unsigned big-integer modular exponentiation (supports up to 1536-bit moduli)
// Inputs and output are big-endian unsigned byte arrays; output has leading zero bytes stripped
// (matching ExitGames DiffieHellmanCryptoProvider.MsBigIntArrayToPhotonBigIntArray).
std::vector<uint8_t> bigint_mod_pow_be(const std::vector<uint8_t>& baseBe,
                                       const std::vector<uint8_t>& expBe,
                                       const std::vector<uint8_t>& modBe);

// Exact RFC 2409 Oakley Group 1 768-bit prime (verified against Photon3Unity3D.dll OakleyGroups.OakleyPrime768)
const std::vector<uint8_t>& oakley_prime_768_be();
constexpr uint8_t kOakleyGenerator = 22;

// Windows BCrypt SHA-256 & AES-256-CBC (zero 16-byte IV, PKCS7 padding — matches DiffieHellmanCryptoProvider)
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

    // Generates a 160-bit random server DH secret, computes server public key, and derives AES-256 key from clientPubBe.
    bool init_from_client_public_key(const std::vector<uint8_t>& clientPubBe,
                                     std::vector<uint8_t>& outServerPubBe);

    // Deterministic initializer for unit tests (uses supplied server secret instead of CSPRNG)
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
