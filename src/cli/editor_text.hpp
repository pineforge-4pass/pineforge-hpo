#pragma once

#include "json.hpp"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

namespace pineforge::hpo::detail {

enum class EditorEncoding { Utf8, LittleEndian, BigEndian };

// Inspect only byte zero of the file. A second mark is data, even after transcoding.
inline EditorEncoding take_editor_mark(std::string_view& bytes) noexcept {
    const auto first = bytes.substr(0, 2);
    if (first == "\xff\xfe" || first == "\xfe\xff") {
        bytes.remove_prefix(2);
        return first == "\xff\xfe" ? EditorEncoding::LittleEndian : EditorEncoding::BigEndian;
    }
    if (bytes.substr(0, 3) == "\xef\xbb\xbf")
        bytes.remove_prefix(3);
    return EditorEncoding::Utf8;
}

inline unsigned utf16_unit(std::string_view bytes, EditorEncoding encoding) {
    if (bytes.size() < 2)
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "incomplete UTF-16 code unit");
    const auto a = static_cast<unsigned char>(bytes[0]);
    const auto b = static_cast<unsigned char>(bytes[1]);
    return encoding == EditorEncoding::LittleEndian ? a | (b << 8) : (a << 8) | b;
}

// Fill a buffer of at least four bytes, stopping only between Unicode scalars. The
// unconsumed suffix stays in the caller's view, including any partial final code unit.
inline std::size_t read_utf16(std::string_view& bytes, EditorEncoding encoding,
                              char* out, std::size_t capacity) {
    std::size_t used = 0;
    while (!bytes.empty() && capacity - used >= 4) {
        unsigned point = utf16_unit(bytes, encoding);
        bytes.remove_prefix(2);
        if (point >= 0xd800 && point <= 0xdfff) {
            const auto low = utf16_unit(bytes, encoding);
            if (point > 0xdbff || low < 0xdc00 || low > 0xdfff)
                throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                        "invalid UTF-16 surrogate pair");
            bytes.remove_prefix(2);
            point = 0x10000 + ((point - 0xd800) << 10) + (low - 0xdc00);
        }
        if (point < 0x80) {
            out[used++] = static_cast<char>(point);
            continue;
        }
        const unsigned tails = point < 0x800 ? 1 : point < 0x10000 ? 2 : 3;
        const unsigned lead = tails == 1 ? 0xc0 : tails == 2 ? 0xe0 : 0xf0;
        out[used++] = static_cast<char>(lead | (point >> (6 * tails)));
        for (unsigned i = tails; i != 0; --i)
            out[used++] = static_cast<char>(0x80 | ((point >> (6 * (i - 1))) & 63));
    }
    return used;
}

inline Json parse_encoded_json(std::string_view bytes, EditorEncoding encoding,
                               std::size_t limit, JsonMemberOrder* order = nullptr) {
    if (encoding == EditorEncoding::Utf8)
        return JsonParser(bytes, limit).run(order);
    std::string text;
    char buffer[8192];
    while (!bytes.empty()) {
        const auto count = read_utf16(bytes, encoding, buffer, sizeof(buffer));
        if (count > limit - text.size())
            throw TypedHpoError<std::runtime_error>(
                "hpo_input_file_invalid", {}, "JSON frame exceeds " + std::to_string(limit) +
                                                  " bytes");
        text.append(buffer, count);
    }
    return JsonParser(text, limit).run(order);
}

inline Json parse_editor_json(std::string_view bytes, std::size_t limit,
                              JsonMemberOrder* order = nullptr) {
    const auto encoding = take_editor_mark(bytes);
    return parse_encoded_json(bytes, encoding, limit, order);
}

}  // namespace pineforge::hpo::detail
