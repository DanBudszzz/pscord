// PSCord - SHA-256 and Ed25519 verification helpers built on OpenSSL EVP.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "health/crypto_verify.hpp"
#include "health/sig_scan.h"

#include <openssl/evp.h>

#include <cstdio>
#include <vector>

namespace hui::health::crypto
{
namespace
{

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

} // namespace

std::string hex_encode(const std::uint8_t *in, std::size_t len)
{
    static constexpr const char *kHex = "0123456789abcdef";
    std::string out;
    if (!in || len == 0)
        return out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i)
    {
        out.push_back(kHex[(in[i] >> 4) & 0x0f]);
        out.push_back(kHex[in[i] & 0x0f]);
    }
    return out;
}

bool hex_decode(std::string_view hex, std::uint8_t *out, std::size_t out_len)
{
    if (!out || hex.size() != out_len * 2)
        return false;
    for (std::size_t i = 0; i < out_len; ++i)
    {
        const int hi = hex_nibble(hex[i * 2]);
        const int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string sha256_bytes(const void *data, std::size_t len)
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
        return {};
    bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1;
    if (ok && data && len > 0)
        ok = EVP_DigestUpdate(ctx, data, len) == 1;
    std::uint8_t digest[32] = {};
    unsigned int out_len = 0;
    if (ok)
        ok = EVP_DigestFinal_ex(ctx, digest, &out_len) == 1 && out_len == 32;
    EVP_MD_CTX_free(ctx);
    return ok ? hex_encode(digest, 32) : std::string{};
}

std::string sha256_file(const std::string &path)
{
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (!file)
        return {};
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
    {
        std::fclose(file);
        return {};
    }
    bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1;
    std::vector<unsigned char> buf(1u << 16);
    while (ok)
    {
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), file);
        if (n > 0)
            ok = EVP_DigestUpdate(ctx, buf.data(), n) == 1;
        if (n < buf.size())
        {
            if (std::ferror(file))
                ok = false;
            break;
        }
    }
    std::fclose(file);
    std::uint8_t digest[32] = {};
    unsigned int out_len = 0;
    if (ok)
        ok = EVP_DigestFinal_ex(ctx, digest, &out_len) == 1 && out_len == 32;
    EVP_MD_CTX_free(ctx);
    return ok ? hex_encode(digest, 32) : std::string{};
}

bool pubkey_is_configured(const std::uint8_t pubkey[32])
{
    if (!pubkey)
        return false;
    std::uint8_t acc = 0;
    for (std::size_t i = 0; i < 32; ++i)
        acc |= pubkey[i];
    return acc != 0;
}

bool ed25519_verify(const std::uint8_t pubkey[32], const void *msg, std::size_t msg_len,
                    const std::uint8_t sig[64])
{
    if (!pubkey_is_configured(pubkey) || !sig)
        return false;
    EVP_PKEY *pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pubkey, 32);
    if (!pkey)
        return false;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx)
    {
        EVP_PKEY_free(pkey);
        return false;
    }
    // Ed25519 is pure/one-shot: EVP_DigestVerifyInit must receive nullptr for md.
    const unsigned char empty = 0;
    const unsigned char *bytes =
        (msg != nullptr && msg_len > 0) ? static_cast<const unsigned char *>(msg) : &empty;
    const bool ok = EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, pkey) == 1 &&
                    EVP_DigestVerify(ctx, sig, 64, bytes, msg_len) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    return ok;
}

bool ed25519_verify_hex(const std::uint8_t pubkey[32], std::string_view msg,
                        std::string_view sig_hex)
{
    std::uint8_t sig[64] = {};
    if (!hex_decode(sig_hex, sig, sizeof(sig)))
        return false;
    return ed25519_verify(pubkey, msg.data(), msg.size(), sig);
}

} // namespace hui::health::crypto

extern "C" void hui_health_sha256_prefix(const void *data, size_t len, char out_hex17[17])
{
    if (!out_hex17)
        return;
    out_hex17[0] = '\0';
    const std::string full = hui::health::crypto::sha256_bytes(data, len);
    if (full.size() < 16)
        return;
    for (size_t i = 0; i < 16; ++i)
        out_hex17[i] = full[i];
    out_hex17[16] = '\0';
}
