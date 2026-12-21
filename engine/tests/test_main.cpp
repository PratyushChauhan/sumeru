// doctest runner shared by every tests/<module>_test.cpp executable.
#define DOCTEST_CONFIG_IMPLEMENT  // NOLINT(cppcoreguidelines-macro-usage) -- doctest's documented switch
#include <doctest/doctest.h>

#include <csignal>
#include <tuple>

/// @param argc @param argv doctest flags. @return doctest's exit code.
int main(int argc, char** argv) {
  // As in main.cpp: a peer that closes a pipe or socket makes writes fail with EPIPE, not kill the test.
  std::ignore = std::signal(SIGPIPE, SIG_IGN);  // SIG_IGN can't fail for SIGPIPE
  return doctest::Context{argc, argv}.run();
}
