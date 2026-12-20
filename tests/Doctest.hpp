#pragma once

// doctest 2.4.12 includes <ciso646> under clang, which libstdc++ 16 flags with #warning (removed in C++20),
// and expands __COUNTER__ in TEST_CASE/TEST_SUITE macros, which Clang 22 flags with -Wc2y-extensions under -Wpedantic.
#ifdef __clang__
#if __has_warning("-Wc2y-extensions")
#pragma clang diagnostic ignored "-Wc2y-extensions"
#endif
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"
#include <doctest/doctest.h>
#pragma clang diagnostic pop
