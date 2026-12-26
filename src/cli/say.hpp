#pragma once

#include <iostream>
#include <string>

namespace pineforge::hpo::cli {

// Says something of the runner's own on standard error. `pineforge-hpo run` knows such a line by
// its beginning and passes it on. The strategy's runs write there at the same time, so the line
// goes out with one write, and none of their words comes into it.
inline void say(const std::string& words) {
    std::cerr << "pineforge-hpo-native: " + words + '\n';
}

}  // namespace pineforge::hpo::cli
