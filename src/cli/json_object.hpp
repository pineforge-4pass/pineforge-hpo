#pragma once

#include "command.hpp"

#include <optional>
#include <string>

namespace pineforge::hpo::cli {

// A text as JSON. Bytes that aren't UTF-8 become U+FFFD: a script can cut a letter in half, and
// every reader has to be able to read the line.
inline std::string json_text(const std::string& value) {
    std::string clean;
    clean.reserve(value.size());
    for (std::size_t at = 0; at < value.size();) {
        const auto lead = static_cast<unsigned char>(value[at]);
        const std::size_t length = lead < 0x80 ? 1
            : lead >= 0xc2 && lead <= 0xdf     ? 2
            : (lead & 0xf0) == 0xe0            ? 3
            : lead >= 0xf0 && lead <= 0xf4     ? 4
                                               : 0;
        bool whole = length != 0 && value.size() - at >= length;
        for (std::size_t tail = 1; whole && tail < length; ++tail) {
            const auto byte = static_cast<unsigned char>(value[at + tail]);
            whole = (byte & 0xc0) == 0x80;
            // The second byte rules out a longer spelling than needed, half a surrogate pair and
            // a number past the last character.
            if (tail == 1)
                whole = whole && !(lead == 0xe0 && byte < 0xa0) && !(lead == 0xed && byte > 0x9f) &&
                    !(lead == 0xf0 && byte < 0x90) && !(lead == 0xf4 && byte > 0x8f);
        }
        if (whole) {
            clean.append(value, at, length);
            at += length;
        } else {
            clean += "\xef\xbf\xbd";
            ++at;
        }
    }
    return "\"" + json_escape(clean) + "\"";
}

// One JSON object on one line, its members in the order they are added.
class JsonObject {
public:
    // A value that is JSON already.
    JsonObject& json(const std::string& name, const std::string& value) {
        members_ += (members_.empty() ? "" : ", ") + json_text(name) + ": " + value;
        return *this;
    }
    JsonObject& text(const std::string& name, const std::string& value) {
        return json(name, json_text(value));
    }
    JsonObject& boolean(const std::string& name, bool value) {
        return json(name, value ? "true" : "false");
    }
    // null for a number that isn't finite.
    JsonObject& number(const std::string& name, double value) {
        return json(name, json_number(value));
    }
    JsonObject& number(const std::string& name, const std::optional<double>& value) {
        return json(name, value ? json_number(*value) : "null");
    }
    template <class Integer>
    JsonObject& integer(const std::string& name, Integer value) {
        return json(name, std::to_string(value));
    }
    template <class Integer>
    JsonObject& integer(const std::string& name, const std::optional<Integer>& value) {
        return json(name, value ? std::to_string(*value) : "null");
    }
    // Adds the other object's members behind this one's.
    JsonObject& append(const JsonObject& other) {
        members_ += (members_.empty() || other.members_.empty() ? "" : ", ") + other.members_;
        return *this;
    }

    std::string str() const { return "{" + members_ + "}"; }

private:
    std::string members_;
};

// A JSON array of values that are JSON already.
template <class Values>
std::string json_list(const Values& values) {
    std::string items;
    for (const std::string& value : values)
        items += (items.empty() ? "" : ", ") + value;
    return "[" + items + "]";
}

}  // namespace pineforge::hpo::cli
