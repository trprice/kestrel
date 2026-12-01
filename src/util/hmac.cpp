#include "kestrel/util/hmac.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>

#include <stdexcept>

namespace kestrel::util {
namespace {

std::string Hmac(const EVP_MD* md, std::string_view key,
                 std::string_view message) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!HMAC(md, key.data(), static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(message.data()),
              message.size(), out, &len)) {
        throw std::runtime_error("OpenSSL HMAC failed");
    }
    return std::string(reinterpret_cast<char*>(out), len);
}

int Base64Sextet(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

}  // namespace

std::string HmacSha256(std::string_view key, std::string_view message) {
    return Hmac(EVP_sha256(), key, message);
}

std::string HmacSha512(std::string_view key, std::string_view message) {
    return Hmac(EVP_sha512(), key, message);
}

std::string Sha256(std::string_view message) {
    unsigned char out[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(message.data()),
           message.size(), out);
    return std::string(reinterpret_cast<char*>(out), sizeof out);
}

std::string HexEncode(std::string_view bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0xF]);
    }
    return out;
}

std::string Base64Encode(std::string_view bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3), '\0');
    const int n =
        EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                        reinterpret_cast<const unsigned char*>(bytes.data()),
                        static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(n));
    return out;
}

types::Result<std::string> Base64Decode(std::string_view text) {
    if (text.empty()) {
        return std::string{};
    }
    if (text.size() % 4 != 0) {
        return types::MakeError(types::ErrorCategory::kParse,
                                "invalid base64 length");
    }
    std::size_t pad = 0;
    if (text.back() == '=') {
        pad = text[text.size() - 2] == '=' ? 2 : 1;
    }
    const std::size_t data_len = text.size() - pad;
    std::string out;
    out.reserve(text.size() / 4 * 3 - pad);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        const int v0 = Base64Sextet(static_cast<unsigned char>(text[i]));
        const int v1 = Base64Sextet(static_cast<unsigned char>(text[i + 1]));
        const int v2 =
            i + 2 < data_len
                ? Base64Sextet(static_cast<unsigned char>(text[i + 2]))
                : 0;
        const int v3 =
            i + 3 < data_len
                ? Base64Sextet(static_cast<unsigned char>(text[i + 3]))
                : 0;
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "invalid base64");
        }
        out.push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
        if (i + 2 < data_len) {
            out.push_back(static_cast<char>(((v1 & 0x0F) << 4) | (v2 >> 2)));
        } else if ((v1 & 0x0F) != 0) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "invalid base64");
        }
        if (i + 3 < data_len) {
            out.push_back(static_cast<char>(((v2 & 0x03) << 6) | v3));
        } else if (i + 2 < data_len && (v2 & 0x03) != 0) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "invalid base64");
        }
    }
    return out;
}

}  // namespace kestrel::util
