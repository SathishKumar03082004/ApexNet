#pragma once

#include "connection.hpp"
#include "security.hpp"

#include <map>
#include <string>

namespace apexnet {

using Credentials = std::map<std::string, Secret>;

inline bool valid_username(std::string_view name) {
    return !name.empty() && name.size() <= 32 &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
               == std::string_view::npos;
}

inline Bytes make_query(std::uint64_t nonce, std::string_view name) {
    Bytes bytes{'A', 'Q', 1};
    append64(bytes, nonce);
    bytes.push_back(static_cast<std::uint8_t>(name.size()));
    bytes.insert(bytes.end(), name.begin(), name.end());
    bytes.resize(bytes.size() + 20);
    return bytes;
}

struct AuthTicket {
    std::uint64_t nonce;
    std::string user;
    Bytes context;
};

inline std::optional<AuthTicket> auth_header(const Bytes& bytes, char kind) {
    if (bytes.size() < 12 || bytes[0] != 'A' || bytes[1] != kind || bytes[2] != 1)
        return std::nullopt;
    const std::size_t length = bytes[11];
    if (length == 0 || length > 32 || bytes.size() < 12 + length + 20)
        return std::nullopt;
    const auto nonce = read64(bytes, 3);
    const std::string user(bytes.begin() + 12, bytes.begin() + 12 + length);
    if (!nonce || !valid_username(user))
        return std::nullopt;
    Bytes context(bytes.begin(), bytes.begin() + 12 + length + 20);
    context[1] = 'B';
    return AuthTicket{nonce, user, std::move(context)};
}

inline Secret cookie_mac(const Secret& server_secret, const Bytes& ticket, std::string_view endpoint) {
    Bytes data(ticket.begin(), ticket.end() - 16);
    data.insert(data.end(), endpoint.begin(), endpoint.end());
    return derive(server_secret, "ApexNet v6 cookie", data);
}

inline std::optional<Bytes> challenge(const Secret& server_secret, const Bytes& query,
                                     std::string_view source, std::uint32_t bucket) {
    auto ticket = auth_header(query, 'Q');
    if (!ticket || ticket->context.size() != query.size())
        return std::nullopt;
    const auto offset = ticket->context.size() - 20;
    for (unsigned i = 0; i < 4; ++i)
        ticket->context[offset + i] = static_cast<std::uint8_t>(bucket >> (24 - i * 8));
    const auto signature = cookie_mac(server_secret, ticket->context, source);
    Bytes result{'A', 'K', 1};
    append64(result, ticket->nonce);
    append(result, bucket, 4);
    result.insert(result.end(), signature.begin(), signature.begin() + 16);
    return result;
}

inline std::optional<Bytes> use_challenge(const Bytes& reply, std::uint64_t nonce, std::string_view user) {
    if (reply.size() != 31 || reply[0] != 'A' || reply[1] != 'K' || reply[2] != 1 ||
        read64(reply, 3) != nonce)
        return std::nullopt;
    auto context = make_query(nonce, user);
    context[1] = 'B';
    std::copy(reply.begin() + 11, reply.end(), context.end() - 20);
    return context;
}

inline SecureChannel session_crypto(const Secret& key, const Bytes& context, bool server) {
    const auto outgoing = derive(key, server ? "ApexNet v6 server" : "ApexNet v6 client", context);
    const auto incoming = derive(key, server ? "ApexNet v6 client" : "ApexNet v6 server", context);
    return SecureChannel(outgoing, incoming);
}

inline Bytes protect_hello(const Secret& key, const Bytes& context, const Control& hello) {
    AeadKey crypto(derive(key, "ApexNet v6 hello", context));
    const auto payload = crypto.seal(encode(hello), 0);
    auto packet = context;
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

struct AuthenticatedHello {
    AuthTicket ticket;
    Control hello;
    const Secret* credential;
};

inline std::optional<AuthenticatedHello> authenticate(const Secret& server_secret,
    const Credentials& credentials, const Bytes& bytes, std::string_view source, std::uint32_t bucket) {
    auto ticket = auth_header(bytes, 'B');
    if (!ticket || bytes.size() <= ticket->context.size())
        return std::nullopt;
    const auto issued = read(ticket->context, ticket->context.size() - 20, 4);
    if (bucket - issued > 1 || !equal_tag(cookie_mac(server_secret, ticket->context, source),
                                        Bytes(ticket->context.end() - 16, ticket->context.end())))
        return std::nullopt;
    const auto entry = credentials.find(ticket->user);
    if (entry == credentials.end())
        return std::nullopt;
    AeadKey crypto(derive(entry->second, "ApexNet v6 hello", ticket->context));
    const auto plaintext = crypto.open(Bytes(bytes.begin() + ticket->context.size(), bytes.end()));
    if (!plaintext)
        return std::nullopt;
    const auto hello = decode_control(*plaintext);
    if (!hello || hello->kind != ControlKind::hello || hello->nonce != ticket->nonce ||
        hello->session != 0 || hello->player_id != 0 || hello->players != 0 ||
        hello->capacity != 0 || hello->tick_rate != 0 || hello->probe != 0)
        return std::nullopt;
    return AuthenticatedHello{std::move(*ticket), *hello, &entry->second};
}

inline Bytes protect_handshake_status(const Secret& key, const Bytes& context, const Control& message) {
    AeadKey crypto(derive(key, "ApexNet v6 handshake status", context));
    const auto sealed = crypto.seal(encode(message), static_cast<std::uint8_t>(message.kind));
    Bytes bytes{'A', 'F'};
    bytes.insert(bytes.end(), sealed.begin(), sealed.end());
    return bytes;
}

inline std::optional<Control> open_handshake_status(const Secret& key, const Bytes& context, const Bytes& bytes) {
    if (context.empty() || bytes.size() < 2 || bytes[0] != 'A' || bytes[1] != 'F')
        return std::nullopt;
    AeadKey crypto(derive(key, "ApexNet v6 handshake status", context));
    const auto plaintext = crypto.open(Bytes(bytes.begin() + 2, bytes.end()));
    if (!plaintext)
        return std::nullopt;
    return decode_control(*plaintext);
}

} // namespace apexnet
