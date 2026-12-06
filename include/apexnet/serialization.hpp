#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace apexnet::serialization {

using Bytes = std::vector<std::uint8_t>;
inline constexpr std::size_t max_bytes = 1024 * 1024;
inline constexpr std::uint32_t max_elements = 4096;

template<class T> struct Sequence : std::false_type {};
template<class T, class Allocator> struct Sequence<std::vector<T, Allocator>> : std::true_type {};
template<class T> struct FixedArray : std::false_type {};
template<class T, std::size_t N> struct FixedArray<std::array<T, N>> : std::true_type {};
template<class T> struct Optional : std::false_type {};
template<class T> struct Optional<std::optional<T>> : std::true_type {};

template<bool Reading> class Archive {
public:
    explicit Archive(Bytes& output) : output_(&output) {}
    explicit Archive(const Bytes& input) : input_(&input), valid_(input.size() <= max_bytes) {}

    template<class... T> void operator()(T&... values) { (field(values), ...); }

    bool finished() const { return valid_ && (!Reading || offset_ == input_->size()); }

private:
    template<class T> void field(T& value) {
        if (!valid_)
            return;
        if (depth_ >= 32) {
            valid_ = false;
            return;
        }
        ++depth_;
        transfer(value);
        --depth_;
    }

    template<class U> void number(U& value) {
        static_assert(std::is_unsigned_v<U> && sizeof(U) <= 8);
        if constexpr (Reading) {
            if (input_->size() - offset_ < sizeof(U)) {
                valid_ = false;
                return;
            }
            value = 0;
            for (std::size_t i = 0; i < sizeof(U); ++i)
                value = static_cast<U>((value << 8) | (*input_)[offset_++]);
        } else {
            if (output_->size() > max_bytes - sizeof(U)) {
                valid_ = false;
                return;
            }
            for (std::size_t i = sizeof(U); i > 0; --i)
                output_->push_back(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
        }
    }

    template<class T> void transfer(T& value) {
        if constexpr (std::is_same_v<T, bool>) {
            std::uint8_t bit = value;
            number(bit);
            if constexpr (Reading) {
                valid_ &= bit <= 1;
                value = bit != 0;
            }
        } else if constexpr (std::is_integral_v<T>) {
            using U = std::make_unsigned_t<T>;
            U bits = static_cast<U>(value);
            number(bits);
            if constexpr (Reading && std::is_signed_v<T>) {
                value = bits <= static_cast<U>(std::numeric_limits<T>::max())
                    ? static_cast<T>(bits) : static_cast<T>(-1 - static_cast<T>(static_cast<U>(~bits)));
            } else if constexpr (Reading) {
                value = bits;
            }
        } else if constexpr (std::is_floating_point_v<T>) {
            static_assert(std::numeric_limits<T>::is_iec559 && (sizeof(T) == 4 || sizeof(T) == 8));
            using U = std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>;
            U bits = 0;
            if constexpr (!Reading)
                std::memcpy(&bits, &value, sizeof(value));
            number(bits);
            if constexpr (Reading)
                std::memcpy(&value, &bits, sizeof(value));
        } else if constexpr (std::is_enum_v<T>) {
            auto bits = static_cast<std::underlying_type_t<T>>(value);
            field(bits);
            if constexpr (Reading)
                value = static_cast<T>(bits);
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (value.size() > max_bytes) {
                valid_ = false;
                return;
            }
            auto count = static_cast<std::uint32_t>(value.size());
            number(count);
            if constexpr (Reading) {
                if (!valid_ || count > input_->size() - offset_) {
                    valid_ = false;
                    return;
                }
                value.assign(input_->begin() + offset_, input_->begin() + offset_ + count);
                offset_ += count;
            } else if (valid_ && count <= max_bytes - output_->size()) {
                output_->insert(output_->end(), value.begin(), value.end());
            } else {
                valid_ = false;
            }
        } else if constexpr (Sequence<T>::value) {
            if (value.size() > max_elements) {
                valid_ = false;
                return;
            }
            auto count = static_cast<std::uint32_t>(value.size());
            number(count);
            if (!valid_ || count > max_elements) {
                valid_ = false;
                return;
            }
            if constexpr (Reading)
                value.resize(count);
            for (std::size_t i = 0; i < count && valid_; ++i) {
                if constexpr (std::is_same_v<typename T::value_type, bool>) {
                    bool item = value[i];
                    field(item);
                    if constexpr (Reading)
                        value[i] = item;
                } else {
                    field(value[i]);
                }
            }
        } else if constexpr (FixedArray<T>::value) {
            for (auto& item : value)
                field(item);
        } else if constexpr (Optional<T>::value) {
            bool present = value.has_value();
            field(present);
            if constexpr (Reading) {
                if (present)
                    value.emplace();
                else
                    value.reset();
            }
            if (present)
                field(*value);
        } else {
            // Declare application fields once using ADL in the type's namespace.
            apexnet_fields(*this, value);
        }
    }

    Bytes* output_ = nullptr;
    const Bytes* input_ = nullptr;
    std::size_t offset_ = 0;
    unsigned depth_ = 0;
    bool valid_ = true;
};

template<class T> std::optional<Bytes> encode(T value) {
    Bytes bytes;
    Archive<false> writer(bytes);
    writer(value);
    return writer.finished() ? std::optional<Bytes>(std::move(bytes)) : std::nullopt;
}

template<class T> std::optional<T> decode(const Bytes& bytes) {
    T value{};
    Archive<true> reader(bytes);
    reader(value);
    return reader.finished() ? std::optional<T>(std::move(value)) : std::nullopt;
}

} // namespace apexnet::serialization
