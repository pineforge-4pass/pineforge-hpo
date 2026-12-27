#pragma once

#include "json.hpp"
#include "warm_binary.hpp"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>

namespace pineforge::hpo::detail {

enum class OutputKind { result, trials, statistics, history };

inline bool output_digest(const Json* field) {
    return field && field->kind == Json::Kind::String && field->value.size() == 64 &&
           field->value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// Only inspect the leading fields written by the native and Python commands.
// A version number on its own could just as easily belong to a study or a report.
inline bool begins_as_output(const std::string& bytes, OutputKind kind, bool complete = false) {
    if (kind == OutputKind::history)
        return bytes.size() >= warm_magic.size() &&
               std::equal(warm_magic.begin(), warm_magic.end(), bytes.begin());
    using K = Json::Kind;
    JsonParser prefix(bytes);
    try {
        auto member = prefix.next_member();
        const auto next = [&](const char* name, K type) {
            member = prefix.next_member();
            return member.first == name && member.second.kind == type;
        };
        if (kind == OutputKind::statistics)
            return member.first == "worker_seconds" && member.second.kind == K::Number &&
                   next("busy_seconds", K::Number) && next("idle_seconds", K::Number);
        if (kind == OutputKind::trials) {
            if (member.first == "tpe_history_switch")
                member = prefix.next_member();
            return member.first == "trial_id" && member.second.kind == K::Number &&
                   next("status", K::String) && next("feasible", K::Bool);
        }
        if (member.first == "schema_version" && member.second.kind == K::Number &&
            member.second.value == "1") {
            member = prefix.next_member();
            // A failed command has no artifact or space hash. Require the
            // entire failure document, not just a common "ok":false prefix.
            if (member.first == "ok" && complete && member.second.kind == K::Bool &&
                member.second.value == "false") {
                const auto document = JsonParser(bytes).run();
                const auto* failure = document.find("failure");
                if (document.members.size() != 3 || !failure || failure->kind != K::Object ||
                    failure->members.size() != 4)
                    return false;
                const auto* origin = failure->find("origin");
                const auto* code = failure->find("code");
                const auto* args = failure->find("args");
                const auto* status = failure->find("exit_code");
                return origin && origin->kind == K::String &&
                       (origin->value == "hpo" || origin->value == "engine") &&
                       code && (code->kind == K::Null ||
                                (code->kind == K::String && !code->value.empty())) &&
                       args && (args->kind == K::Object || args->kind == K::Null) &&
                       status && status->kind == K::Number && status->value != "0" &&
                       status->value.find_first_not_of("0123456789") == std::string::npos;
            }
            if (member.first == "read_first" && member.second.kind == K::Array)
                member = prefix.next_member();
            // Older results predate the search-space digest.
            if (member.first == "pineforge_hpo_version" && member.second.kind == K::String &&
                !member.second.value.empty())
                return next("sampler_implementation", K::String) && !member.second.value.empty();
            return member.first == "space_hash_version" && member.second.kind == K::Number &&
                   member.second.value.find_first_not_of("0123456789") == std::string::npos &&
                   next("space_hash", K::String) && output_digest(&member.second);
        }
        // The wrapper places advice first, then prints the keys in sorted order.
        if (member.first == "read_first" && member.second.kind == K::Array)
            member = prefix.next_member();
        if (member.first == "applied_runtime" && member.second.kind == K::Object)
            member = prefix.next_member();
        if (member.first != "artifact" || member.second.kind != K::Object)
            return false;
        const auto* hit = member.second.find("cache_hit");
        return hit && hit->kind == K::Bool && output_digest(member.second.find("artifact_key"));
    } catch (const std::logic_error&) {
        return false;
    } catch (const std::runtime_error&) {
        return false;
    }
}

// A wrapper can describe hundreds of markets before writing the artifact key.
// Pass over just those containers, respecting quoted delimiters. Retain the
// following signature, never the full index, trial array or checkpoint.
inline std::string result_signature(std::istream& input) {
    std::string header;
    const auto take = [&](char c) {
        input >> std::ws;
        if (input.peek() != c)
            return false;
        input.get();
        return true;
    };
    if (!take('{'))
        return {};
    header += '{';
    bool schema = false, advice = false, runtime = false;
    while (take('"')) {
        std::string key;
        for (char c; input.get(c) && c != '"';) {
            if (key.size() >= 64 || c == '\\')
                return {};
            key += c;
        }
        if (!take(':'))
            return {};
        if (key == "schema_version" && !schema && !advice && !runtime) {
            if (!take('1') || !take(','))
                return {};
            header += "\"schema_version\":1,";
            schema = true;
            continue;
        }
        if (key == "read_first" && !advice && !runtime)
            advice = true;
        else if (key == "applied_runtime" && !schema && !runtime)
            runtime = true;
        else {
            if ((!advice && !runtime) ||
                (schema ? key != "space_hash_version" && key != "pineforge_hpo_version"
                        : key != "artifact"))
                return {};
            header += '"' + key + "\":";
            std::string tail(65536, '\0');
            input.read(tail.data(), tail.size());
            tail.resize(input.gcount());
            return header + tail;
        }
        if (!take(runtime ? '{' : '['))
            return {};
        std::string closing(1, runtime ? '}' : ']');
        bool quoted = false;
        while (!closing.empty()) {
            char c;
            if (!input.get(c))
                return {};
            if (quoted && c == '\\')
                input.get();
            else if (c == '"')
                quoted = !quoted;
            else if (!quoted && (c == '{' || c == '[')) {
                if (closing.size() >= 32)
                    return {};
                closing += c == '{' ? '}' : ']';
            } else if (!quoted && (c == '}' || c == ']')) {
                if (closing.back() != c)
                    return {};
                closing.pop_back();
            }
        }
        if (!take(','))
            return {};
    }
    return {};
}

inline void check_output_kind(const std::filesystem::path& path, OutputKind kind, bool overwrite) {
    if (path.empty())
        return;
    const auto failed = [&] {
        throw TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                "cannot check output file: " + path.string());
    };
    struct stat status {};
    if (::stat(path.c_str(), &status) != 0) {
        if (errno == ENOENT)
            return;
        failed();
    }
    if (S_ISDIR(status.st_mode))
        failed();
    if (overwrite || !S_ISREG(status.st_mode) || !status.st_size)
        return;
    std::ifstream input(path, std::ios::binary);
    std::string bytes(65536, '\0');
    // Only byte zero can carry a signature. A whole buffer of blanks is
    // not evidence of an empty destination: notes may start in the next one.
    std::streamoff start = 0;
    for (;;) {
        input.read(bytes.data(), bytes.size());
        if (input.bad() || (input.fail() && !input.eof()))
            failed();
        bytes.resize(input.gcount());
        if (!start && kind != OutputKind::history && bytes.compare(0, 3, "\xef\xbb\xbf") == 0) {
            bytes.erase(0, 3);
            start = 3;
        }
        if (bytes.find_first_not_of(" \t\r\n") != std::string::npos)
            break;
        if (input.eof())
            return;
        start += bytes.size();
        bytes.resize(65536);
    }
    if (kind == OutputKind::history && start)
        bytes.clear();  // A binary history has to begin with the magic bytes.
    if (begins_as_output(bytes, kind, input.eof() || input.peek() == std::char_traits<char>::eof()))
        return;
    if (kind == OutputKind::result && !input.eof()) {
        input.seekg(start);
        bytes = result_signature(input);
        if (input.bad())
            failed();
        if (begins_as_output(bytes, kind))
            return;
    }
    throw TypedHpoError<std::invalid_argument>(
        "hpo_cli_usage", {}, path.string() + " is there already and isn't a result of "
        "pineforge-hpo; name another file, or add --overwrite");
}

}  // namespace pineforge::hpo::detail
