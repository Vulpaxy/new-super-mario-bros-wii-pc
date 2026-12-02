#include "aes.h"

#include <cstring>

namespace nsmbw {
namespace {

struct Tables {
    uint8_t sbox[256];
    uint8_t inv_sbox[256];
    Tables() {
        // Build the S-box from the multiplicative inverse in GF(2^8) plus the affine transform.
        uint8_t p = 1, q = 1;
        do {
            p = p ^ static_cast<uint8_t>(p << 1) ^ ((p & 0x80) ? 0x1B : 0);
            q ^= q << 1;
            q ^= q << 2;
            q ^= q << 4;
            if (q & 0x80) q ^= 0x09;
            uint8_t x = q ^ rotl(q, 1) ^ rotl(q, 2) ^ rotl(q, 3) ^ rotl(q, 4);
            sbox[p] = x ^ 0x63;
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; ++i) inv_sbox[sbox[i]] = static_cast<uint8_t>(i);
    }
    static uint8_t rotl(uint8_t v, int s) { return static_cast<uint8_t>((v << s) | (v >> (8 - s))); }
};

const Tables& tables() {
    static const Tables t;
    return t;
}

uint8_t xtime(uint8_t v) { return static_cast<uint8_t>((v << 1) ^ ((v & 0x80) ? 0x1B : 0)); }

uint8_t gmul_slow(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return r;
}

struct MulTables {
    uint8_t m9[256], m11[256], m13[256], m14[256];
    MulTables() {
        for (int i = 0; i < 256; ++i) {
            auto v = static_cast<uint8_t>(i);
            m9[i] = gmul_slow(v, 9);
            m11[i] = gmul_slow(v, 11);
            m13[i] = gmul_slow(v, 13);
            m14[i] = gmul_slow(v, 14);
        }
    }
};

const MulTables& mul() {
    static const MulTables m;
    return m;
}

}  // namespace

Aes128Decryptor::Aes128Decryptor(const uint8_t key[16]) {
    const auto& t = tables();
    std::memcpy(round_keys_, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t tmp[4];
        std::memcpy(tmp, round_keys_ + i - 4, 4);
        if (i % 16 == 0) {
            uint8_t first = tmp[0];
            tmp[0] = t.sbox[tmp[1]] ^ rcon;
            tmp[1] = t.sbox[tmp[2]];
            tmp[2] = t.sbox[tmp[3]];
            tmp[3] = t.sbox[first];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; ++j) round_keys_[i + j] = round_keys_[i - 16 + j] ^ tmp[j];
    }
}

void Aes128Decryptor::decrypt_block(const uint8_t in[16], uint8_t out[16]) const {
    const auto& t = tables();
    const auto& m = mul();
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = in[i] ^ round_keys_[160 + i];
    for (int round = 9; round >= 0; --round) {
        // InvShiftRows (state is column-major: s[col*4 + row])
        uint8_t u[16];
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) u[((c + r) % 4) * 4 + r] = s[c * 4 + r];
        // InvSubBytes + AddRoundKey
        for (int i = 0; i < 16; ++i) s[i] = t.inv_sbox[u[i]] ^ round_keys_[round * 16 + i];
        if (round == 0) break;
        // InvMixColumns
        for (int c = 0; c < 4; ++c) {
            uint8_t* col = s + c * 4;
            uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
            col[0] = m.m14[a0] ^ m.m11[a1] ^ m.m13[a2] ^ m.m9[a3];
            col[1] = m.m9[a0] ^ m.m14[a1] ^ m.m11[a2] ^ m.m13[a3];
            col[2] = m.m13[a0] ^ m.m9[a1] ^ m.m14[a2] ^ m.m11[a3];
            col[3] = m.m11[a0] ^ m.m13[a1] ^ m.m9[a2] ^ m.m14[a3];
        }
    }
    std::memcpy(out, s, 16);
}

void Aes128Decryptor::decrypt_cbc(uint8_t* data, size_t len, const uint8_t iv[16]) const {
    uint8_t prev[16], cur[16];
    std::memcpy(prev, iv, 16);
    for (size_t off = 0; off + 16 <= len; off += 16) {
        std::memcpy(cur, data + off, 16);
        decrypt_block(cur, data + off);
        for (int i = 0; i < 16; ++i) data[off + i] ^= prev[i];
        std::memcpy(prev, cur, 16);
    }
}

}  // namespace nsmbw
