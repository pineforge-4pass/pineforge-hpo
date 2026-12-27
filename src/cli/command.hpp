#pragma once

#include "study.hpp"

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>

// What main.cpp shares with the native runner's other commands.
namespace pineforge::hpo::cli {

// Zero until the first SIGTERM or SIGINT: start nothing new, keep what is finished.
extern std::atomic<int> signal_cancelled;
// Set before the first byte of a result goes to standard output.
extern std::atomic<bool> result_publication_started;

[[noreturn]] void usage_error(const std::string& message);
std::string require_value(int argc, char** argv, int& index, const std::string& option);
std::int64_t parse_moment(const std::string& text, const std::string& option, std::string& iso);
std::uint64_t parse_u64(const std::string& text, const std::string& where);
// Reads `run` with its options; argv[0] is the program's name.
Options parse_options(int argc, char** argv);

std::string json_escape(const std::string& value);
// Seventeen digits; null for a number that isn't finite.
std::string json_number(double value);
std::string parameter_json(const ParameterValue& value);

// Writes the command's result to standard output.
void publish_result(const detail::ResultDocument& json);
// Writes the failure's text to standard error.
void print_process_failure(std::exception_ptr failure);

}  // namespace pineforge::hpo::cli
