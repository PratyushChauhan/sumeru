#pragma once
// `sumeru servers …` / `sumeru keys …`: through the running engine's socket, else directly on
// the store (holding engine.lock). Output and flags are those of the Rust `cli.rs`, unchanged.

#include <span>
#include <string>

namespace sumeru {

/// @param args arguments after `sumeru`. @return exit code (0 ok, 1 error) after printing the
/// result to stdout (`--json`: one JSON value, errors as {"error": …}) or the error to stderr.
int run_cli(std::span<const std::string> args);

}  // namespace sumeru
