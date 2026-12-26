#pragma once

namespace pineforge::hpo::cli {

// The part of --help about walk-forward; it ends with an empty line.
const char* walk_forward_help();

// Runs `walk-forward` with its options, argv[0] being the program's name, and returns the exit
// code: the codes of `run`, where 2 says that no window had a feasible trial.
int walk_forward(int argc, char** argv);

}  // namespace pineforge::hpo::cli
