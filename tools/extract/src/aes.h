// Minimal AES-128 decryption (CBC) for reading Wii disc partitions.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nsmbw {

class Aes128Decryptor {
public:
    explicit Aes128Decryptor(const uint8_t key[16]);
    void decrypt_block(const uint8_t in[16], uint8_t out[16]) const;
    // Decrypts len bytes (multiple of 16) in place using CBC with the given IV.
    void decrypt_cbc(uint8_t* data, size_t len, const uint8_t iv[16]) const;

private:
    uint8_t round_keys_[176];
};

}  // namespace nsmbw
