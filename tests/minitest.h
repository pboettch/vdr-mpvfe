// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal self-contained test harness (no external dependencies).
#pragma once

#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace minitest {

struct Case {
  const char *name;
  std::function<void()> fn;
};

inline std::vector<Case> &registry()
{
  static std::vector<Case> r;
  return r;
}

struct Registrar {
  Registrar(const char *n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

struct Failure {
  std::string msg;
};

inline int &check_count()
{
  static int n = 0;
  return n;
}

} // namespace minitest

#define MT_CAT2(a, b) a##b
#define MT_CAT(a, b) MT_CAT2(a, b)

#define TEST(name)                                                                    \
  static void MT_CAT(test_fn_, name)();                                               \
  static minitest::Registrar MT_CAT(test_reg_, name)(#name, MT_CAT(test_fn_, name));  \
  static void MT_CAT(test_fn_, name)()

#define CHECK(cond)                                                                   \
  do {                                                                                \
    minitest::check_count()++;                                                        \
    if (!(cond)) {                                                                    \
      std::ostringstream os_;                                                         \
      os_ << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed";              \
      throw minitest::Failure{os_.str()};                                             \
    }                                                                                 \
  } while (0)

#define CHECK_EQ(a, b)                                                                \
  do {                                                                                \
    minitest::check_count()++;                                                        \
    auto va_ = (a);                                                                   \
    auto vb_ = (b);                                                                   \
    if (!(va_ == vb_)) {                                                              \
      std::ostringstream os_;                                                         \
      os_ << __FILE__ << ":" << __LINE__ << ": CHECK_EQ(" #a ", " #b ") failed: "     \
          << va_ << " != " << vb_;                                                    \
      throw minitest::Failure{os_.str()};                                             \
    }                                                                                 \
  } while (0)
