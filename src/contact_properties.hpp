#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nane {

// A contact reports project data. Only the caller decides when to react,
// which field to look up and how to interpret it.
struct ContactAudio {
    std::string path;
    friend bool operator==(const ContactAudio&, const ContactAudio&) = default;
};
struct ContactProperty {
    using Value = std::variant<std::string, ContactAudio, float, std::int32_t, bool, std::array<float,3>>;
    std::string key;
    Value value;
    friend bool operator==(const ContactProperty&, const ContactProperty&) = default;
};
struct ContactProperties {
    std::vector<ContactProperty> fields;
    [[nodiscard]] bool empty() const noexcept { return fields.empty(); }
    [[nodiscard]] const ContactProperty::Value* find(std::string_view key) const noexcept {
        for (const auto& field : fields) if (field.key == key) return &field.value;
        return nullptr;
    }
    template<class T> [[nodiscard]] const T* get(std::string_view key) const noexcept {
        return std::get_if<T>(find(key));
    }
    friend bool operator==(const ContactProperties&, const ContactProperties&) = default;
};

} // namespace nane
