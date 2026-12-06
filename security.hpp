#pragma once

#include "connection.hpp"

#if defined(_WIN32) && !defined(APEXNET_USE_OPENSSL)
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <memory>
#endif

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace apexnet {

using Secret = std::array<std::uint8_t, 32>;

inline void append64(Bytes& bytes, std::uint64_t value) {
    append(bytes, static_cast<std::uint32_t>(value >> 32), 4);
    append(bytes, static_cast<std::uint32_t>(value), 4);
}

inline std::uint64_t read64(const Bytes& bytes, std::size_t offset) {
    return (static_cast<std::uint64_t>(read(bytes, offset, 4)) << 32) | read(bytes, offset + 4, 4);
}

#if defined(_WIN32) && !defined(APEXNET_USE_OPENSSL)
inline void require_crypto(NTSTATUS status) {
    if (status < 0)
        throw std::runtime_error("Windows cryptographic provider failed");
}

struct Algorithm {
    BCRYPT_ALG_HANDLE handle{};
    explicit Algorithm(LPCWSTR name, ULONG flags = 0) {
        require_crypto(BCryptOpenAlgorithmProvider(&handle, name, nullptr, flags));
    }
    ~Algorithm() { BCryptCloseAlgorithmProvider(handle, 0); }
    Algorithm(const Algorithm&) = delete;
    Algorithm& operator=(const Algorithm&) = delete;
};

inline Secret random_secret() {
    Secret result{};
    require_crypto(BCryptGenRandom(nullptr, result.data(), static_cast<ULONG>(result.size()),
                                  BCRYPT_USE_SYSTEM_PREFERRED_RNG));
    return result;
}

inline Secret mac(const Secret& key, const Bytes& data) {
    static const Algorithm algorithm(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    Secret output{};
    require_crypto(BCryptHash(algorithm.handle, const_cast<PUCHAR>(key.data()),
                              static_cast<ULONG>(key.size()), const_cast<PUCHAR>(data.data()),
                              static_cast<ULONG>(data.size()), output.data(),
                              static_cast<ULONG>(output.size())));
    return output;
}
#else
inline void require_crypto(bool success) {
    if (!success)
        throw std::runtime_error("OpenSSL cryptographic operation failed");
}

inline Secret random_secret() {
    Secret result{};
    require_crypto(RAND_bytes(result.data(), static_cast<int>(result.size())) == 1);
    return result;
}

inline Secret mac(const Secret& key, const Bytes& data) {
    Secret output{};
    unsigned written = 0;
    require_crypto(HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
        data.data(), data.size(), output.data(), &written) != nullptr && written == output.size());
    return output;
}
#endif

inline Secret derive(const Secret& key, std::string_view purpose, const Bytes& context) {
    Bytes data(purpose.begin(), purpose.end());
    data.push_back(0);
    data.insert(data.end(), context.begin(), context.end());
    return mac(key, data);
}

inline bool equal_tag(const Secret& expected, const Bytes& actual) {
    if (actual.size() != 16)
        return false;
    unsigned difference = 0;
    for (std::size_t i = 0; i < actual.size(); ++i)
        difference |= expected[i] ^ actual[i];
    return difference == 0;
}

#if defined(_WIN32) && !defined(APEXNET_USE_OPENSSL)
class AeadKey {
public:
    explicit AeadKey(const Secret& secret) {
        static const Algorithm algorithm(BCRYPT_AES_ALGORITHM);
        static const bool configured = [] {
            require_crypto(BCryptSetProperty(algorithm.handle, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
            return true;
        }();
        (void)configured;
        require_crypto(BCryptGenerateSymmetricKey(algorithm.handle, &key_, nullptr, 0,
            const_cast<PUCHAR>(secret.data()), static_cast<ULONG>(secret.size()), 0));
    }
    ~AeadKey() { if (key_) BCryptDestroyKey(key_); }
    AeadKey(const AeadKey&) = delete;
    AeadKey& operator=(const AeadKey&) = delete;
    AeadKey(AeadKey&& other) noexcept : key_(other.key_) { other.key_ = nullptr; }
    AeadKey& operator=(AeadKey&& other) noexcept {
        if (this != &other) {
            if (key_)
                BCryptDestroyKey(key_);
            key_ = other.key_;
            other.key_ = nullptr;
        }
        return *this;
    }

    Bytes seal(const Bytes& plaintext, std::uint64_t counter) const {
        Bytes packet;
        seal_into(plaintext, counter, packet);
        return packet;
    }

    void seal_into(const Bytes& plaintext, std::uint64_t counter, Bytes& packet) const {
        packet.assign({'A', 'S', 1});
        append64(packet, counter);
        const auto header = packet.size();
        packet.resize(header + plaintext.size() + 16);
        std::array<std::uint8_t, 12> nonce{};
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        setup(info, nonce, packet.data(), packet.data() + header + plaintext.size());
        ULONG written = 0;
        require_crypto(BCryptEncrypt(key_, const_cast<PUCHAR>(plaintext.data()),
            static_cast<ULONG>(plaintext.size()), &info, nullptr, 0, packet.data() + header,
            static_cast<ULONG>(plaintext.size()), &written, 0));
    }

    std::optional<Bytes> open(const Bytes& packet) const {
        if (!envelope(packet))
            return std::nullopt;
        Bytes plaintext(packet.size() - security_overhead);
        std::array<std::uint8_t, 12> nonce{};
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        auto* input = const_cast<PUCHAR>(packet.data());
        setup(info, nonce, input, input + 11 + plaintext.size());
        ULONG written = 0;
        const auto status = BCryptDecrypt(key_, input + 11, static_cast<ULONG>(plaintext.size()),
            &info, nullptr, 0, plaintext.data(), static_cast<ULONG>(plaintext.size()), &written, 0);
        if (status < 0 || written != plaintext.size())
            return std::nullopt;
        return plaintext;
    }

    static bool envelope(const Bytes& packet) {
        return packet.size() > security_overhead && packet[0] == 'A' && packet[1] == 'S' && packet[2] == 1;
    }

private:
    static void setup(BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO& info,
                      std::array<std::uint8_t, 12>& nonce, PUCHAR header, PUCHAR tag) {
        std::copy_n(header + 3, 8, nonce.begin() + 4);
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = nonce.data();
        info.cbNonce = static_cast<ULONG>(nonce.size());
        info.pbAuthData = header;
        info.cbAuthData = 11;
        info.pbTag = tag;
        info.cbTag = 16;
    }
    BCRYPT_KEY_HANDLE key_{};
};
#else
class AeadKey {
public:
    explicit AeadKey(const Secret& secret) : secret_(secret) {}
    ~AeadKey() { OPENSSL_cleanse(secret_.data(), secret_.size()); }
    AeadKey(const AeadKey&) = delete;
    AeadKey& operator=(const AeadKey&) = delete;
    AeadKey(AeadKey&& other) noexcept : secret_(other.secret_) {
        OPENSSL_cleanse(other.secret_.data(), other.secret_.size());
    }
    AeadKey& operator=(AeadKey&& other) noexcept {
        if (this != &other) {
            secret_ = other.secret_;
            OPENSSL_cleanse(other.secret_.data(), other.secret_.size());
        }
        return *this;
    }

    Bytes seal(const Bytes& plaintext, std::uint64_t counter) const {
        Bytes packet;
        seal_into(plaintext, counter, packet);
        return packet;
    }

    void seal_into(const Bytes& plaintext, std::uint64_t counter, Bytes& packet) const {
        packet.assign({'A', 'S', 1});
        append64(packet, counter);
        packet.resize(plaintext.size() + security_overhead);
        const auto nonce = nonce_for(packet);
        auto ctx = context();
        require_crypto(EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr,
                                          secret_.data(), nonce.data()) == 1);
        int written = 0;
        require_crypto(EVP_EncryptUpdate(ctx.get(), nullptr, &written, packet.data(), 11) == 1);
        auto* output = packet.data() + 11;
        require_crypto(EVP_EncryptUpdate(ctx.get(), output, &written, plaintext.data(),
                                         static_cast<int>(plaintext.size())) == 1);
        int final = 0;
        require_crypto(EVP_EncryptFinal_ex(ctx.get(), output + written, &final) == 1 &&
            static_cast<std::size_t>(written + final) == plaintext.size() &&
            EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, output + plaintext.size()) == 1);
    }

    std::optional<Bytes> open(const Bytes& packet) const {
        if (!envelope(packet))
            return std::nullopt;
        Bytes plaintext(packet.size() - security_overhead);
        const auto nonce = nonce_for(packet);
        auto ctx = context();
        require_crypto(EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr,
                                          secret_.data(), nonce.data()) == 1);
        int written = 0;
        require_crypto(EVP_DecryptUpdate(ctx.get(), nullptr, &written, packet.data(), 11) == 1);
        require_crypto(EVP_DecryptUpdate(ctx.get(), plaintext.data(), &written, packet.data() + 11,
                                         static_cast<int>(plaintext.size())) == 1);
        auto* tag = const_cast<std::uint8_t*>(packet.data() + 11 + plaintext.size());
        require_crypto(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16, tag) == 1);
        int final = 0;
        if (EVP_DecryptFinal_ex(ctx.get(), plaintext.data() + written, &final) != 1 ||
            static_cast<std::size_t>(written + final) != plaintext.size())
            return std::nullopt;
        return plaintext;
    }

    static bool envelope(const Bytes& packet) {
        return packet.size() > security_overhead && packet[0] == 'A' && packet[1] == 'S' && packet[2] == 1;
    }

private:
    using Context = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    static Context context() {
        Context ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
        require_crypto(static_cast<bool>(ctx));
        return ctx;
    }
    static std::array<std::uint8_t, 12> nonce_for(const Bytes& packet) {
        std::array<std::uint8_t, 12> nonce{};
        std::copy_n(packet.data() + 3, 8, nonce.begin() + 4);
        return nonce;
    }
    Secret secret_;
};
#endif

struct ReplayWindow {
    bool allows(std::uint64_t counter) const {
        return !latest || counter > *latest ||
            (*latest - counter < 64 && !(mask & (std::uint64_t{1} << (*latest - counter))));
    }
    void record(std::uint64_t counter) {
        if (!latest || counter > *latest) {
            const auto gap = latest ? counter - *latest : 64;
            mask = (gap < 64 ? mask << gap : 0) | 1;
            latest = counter;
        } else {
            mask |= std::uint64_t{1} << (*latest - counter);
        }
    }
    std::optional<std::uint64_t> latest;
    std::uint64_t mask = 0;
};

class SecureChannel {
public:
    SecureChannel(const Secret& outgoing, const Secret& incoming) : tx_(outgoing), rx_(incoming) {}
    Bytes seal(const Bytes& plaintext) {
        Bytes packet;
        seal_into(plaintext, packet);
        return packet;
    }
    void seal_into(const Bytes& plaintext, Bytes& packet) {
        if (next_ == std::numeric_limits<std::uint64_t>::max())
            throw std::runtime_error("Encrypted packet sequence exhausted");
        tx_.seal_into(plaintext, next_++, packet);
    }
    std::optional<Bytes> open(const Bytes& bytes) {
        if (!AeadKey::envelope(bytes) || !replay_.allows(read64(bytes, 3)))
            return std::nullopt;
        auto plaintext = rx_.open(bytes);
        if (plaintext)
            replay_.record(read64(bytes, 3));
        return plaintext;
    }
private:
    AeadKey tx_, rx_;
    ReplayWindow replay_;
    std::uint64_t next_ = 0;
};

struct PacketBudget {
    double tokens = 0;
    double last = -1;
    bool allow(double now, double per_second, double burst) {
        tokens = last < 0 ? burst : std::min(burst, tokens + std::max(now - last, 0.0) * per_second);
        last = now;
        if (tokens < 1)
            return false;
        --tokens;
        return true;
    }
};

inline std::optional<Secret> parse_secret(std::string_view text) {
    if (text.size() != 64)
        return std::nullopt;
    const auto digit = [](char ch) {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'a' && ch <= 'f')
            return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F')
            return ch - 'A' + 10;
        return -1;
    };
    Secret secret{};
    for (std::size_t i = 0; i < secret.size(); ++i) {
        const int high = digit(text[i * 2]);
        const int low = digit(text[i * 2 + 1]);
        if (high < 0 || low < 0)
            return std::nullopt;
        secret[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return secret;
}

} // namespace apexnet
