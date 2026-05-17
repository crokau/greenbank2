// venue/third_party/keccak256.hpp — minimal Keccak-256 (NOT SHA3-256!).
//
// Ethereum / EIP-712 uses the ORIGINAL Keccak with 0x01 domain-separation
// padding, not the standardised SHA3-256 (which uses 0x06). This is the
// same primitive eth-account uses under the hood.
//
// Adapted from the public-domain reference at
// https://keccak.team/keccak_specs_summary.html — bit-exact with what
// Ethereum / HL signs.
//
// Single-call API:
//     std::array<std::uint8_t, 32> h = keccak256(data, len);
//
// Header-only; no external deps. Tested via tests/test_hl_signer.cpp
// against a known vector (keccak256("abc") == 4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45).
#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace gb::venue::crypto {

namespace _keccak_detail {

inline constexpr std::uint64_t kRC[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL,
    0x800000000000808AULL, 0x8000000080008000ULL,
    0x000000000000808BULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008AULL, 0x0000000000000088ULL,
    0x0000000080008009ULL, 0x000000008000000AULL,
    0x000000008000808BULL, 0x800000000000008BULL,
    0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800AULL, 0x800000008000000AULL,
    0x8000000080008081ULL, 0x8000000000008080ULL,
    0x0000000080000001ULL, 0x8000000080008008ULL,
};
inline constexpr int kRot[24] = {
     1,  3,  6, 10, 15, 21, 28, 36,
    45, 55,  2, 14, 27, 41, 56,  8,
    25, 43, 62, 18, 39, 61, 20, 44,
};
inline constexpr int kPiLane[24] = {
    10,  7, 11, 17, 18,  3,  5, 16,
     8, 21, 24,  4, 15, 23, 19, 13,
    12,  2, 20, 14, 22,  9,  6,  1,
};

inline std::uint64_t rotl64(std::uint64_t x, int n) noexcept {
    return (x << n) | (x >> (64 - n));
}

inline void keccak_f(std::uint64_t st[25]) noexcept {
    for (int round = 0; round < 24; ++round) {
        // Theta
        std::uint64_t bc[5];
        for (int i = 0; i < 5; ++i)
            bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
        for (int i = 0; i < 5; ++i) {
            std::uint64_t t = bc[(i + 4) % 5] ^ rotl64(bc[(i + 1) % 5], 1);
            for (int j = 0; j < 25; j += 5) st[j + i] ^= t;
        }
        // Rho + Pi
        std::uint64_t t = st[1];
        for (int i = 0; i < 24; ++i) {
            int j = kPiLane[i];
            std::uint64_t tmp = st[j];
            st[j] = rotl64(t, kRot[i]);
            t = tmp;
        }
        // Chi
        for (int j = 0; j < 25; j += 5) {
            std::uint64_t a0 = st[j+0], a1 = st[j+1], a2 = st[j+2],
                          a3 = st[j+3], a4 = st[j+4];
            st[j+0] = a0 ^ ((~a1) & a2);
            st[j+1] = a1 ^ ((~a2) & a3);
            st[j+2] = a2 ^ ((~a3) & a4);
            st[j+3] = a3 ^ ((~a4) & a0);
            st[j+4] = a4 ^ ((~a0) & a1);
        }
        // Iota
        st[0] ^= kRC[round];
    }
}

} // namespace _keccak_detail

// Keccak-256 (Ethereum flavour: domain pad 0x01, not 0x06).
inline std::array<std::uint8_t, 32>
keccak256(const std::uint8_t* data, std::size_t len) noexcept {
    constexpr std::size_t kRate = 136;          // 1088 bits = 17 lanes
    std::uint64_t st[25] = {};
    std::size_t off = 0;
    // Absorb full blocks.
    while (len >= kRate) {
        std::uint8_t* sb = reinterpret_cast<std::uint8_t*>(st);
        for (std::size_t i = 0; i < kRate; ++i) sb[i] ^= data[off + i];
        _keccak_detail::keccak_f(st);
        off += kRate; len -= kRate;
    }
    // Pad final block: domain 0x01, ..., last byte 0x80 XORed in.
    std::uint8_t block[kRate] = {};
    std::memcpy(block, data + off, len);
    block[len]        = 0x01;
    block[kRate - 1] |= 0x80;
    std::uint8_t* sb = reinterpret_cast<std::uint8_t*>(st);
    for (std::size_t i = 0; i < kRate; ++i) sb[i] ^= block[i];
    _keccak_detail::keccak_f(st);
    // Squeeze 32 bytes.
    std::array<std::uint8_t, 32> out{};
    std::memcpy(out.data(), st, 32);
    return out;
}

inline std::array<std::uint8_t, 32>
keccak256(std::string_view s) noexcept {
    return keccak256(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

} // namespace gb::venue::crypto
