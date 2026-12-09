// A ~110-line test framework.
//
// WHY NOT GOOGLETEST:
// Partly to keep the build hermetic -- no fetch, no submodule, so `cmake &&
// make` works on a machine with no network. Mostly because a test framework is
// about 100 lines of code and writing it once is a good way to understand what
// the big ones are doing. If this project grows past Phase 3, swapping in
// GoogleTest is a mechanical change: the macro names below are deliberately
// the same.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm::test {

struct Failure : std::exception {
  std::string msg;
  explicit Failure(std::string m) : msg(std::move(m)) {}
  const char* what() const noexcept override { return msg.c_str(); }
};

struct TestCase {
  const char* name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> r;
  return r;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) {
    Registry().push_back({name, std::move(fn)});
  }
};

// ---- value printing -------------------------------------------------------
inline std::string Show(const std::string& s) { return "\"" + s + "\""; }
inline std::string Show(const char* s) { return std::string("\"") + s + "\""; }
inline std::string Show(const Slice& s) { return "\"" + s.ToString() + "\""; }
inline std::string Show(const Status& s) { return s.ToString(); }
inline std::string Show(bool b) { return b ? "true" : "false"; }
template <typename T>
inline std::string Show(const T& v) {
  std::ostringstream os;
  os << v;
  return os.str();
}

inline int RunAll(const char* suite) {
  int failed = 0;
  int passed = 0;
  for (const auto& t : Registry()) {
    try {
      t.fn();
      passed++;
      std::printf("  [ ok ] %s\n", t.name);
    } catch (const Failure& f) {
      failed++;
      std::printf("  [FAIL] %s\n         %s\n", t.name, f.what());
    } catch (const std::exception& e) {
      failed++;
      std::printf("  [FAIL] %s\n         unexpected exception: %s\n", t.name, e.what());
    }
  }
  std::printf("%s: %d passed, %d failed\n", suite, passed, failed);
  return failed == 0 ? 0 : 1;
}

}  // namespace lsm::test

#define LSM_TEST(name)                                                     \
  static void name##_body();                                               \
  static ::lsm::test::Registrar name##_registrar(#name, name##_body);      \
  static void name##_body()

#define LSM_FAIL(msg)                                                      \
  throw ::lsm::test::Failure(std::string(__FILE__ ":") +                   \
                             std::to_string(__LINE__) + ": " + (msg))

#define ASSERT_TRUE(x)                                                     \
  do {                                                                     \
    if (!(x)) LSM_FAIL("expected true: " #x);                              \
  } while (0)

#define ASSERT_FALSE(x)                                                    \
  do {                                                                     \
    if ((x)) LSM_FAIL("expected false: " #x);                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                    \
  do {                                                                     \
    auto&& _a = (a);                                                       \
    auto&& _b = (b);                                                       \
    if (!(_a == _b))                                                       \
      LSM_FAIL(std::string("expected " #a " == " #b "\n           lhs = ") + \
               ::lsm::test::Show(_a) + "\n           rhs = " +             \
               ::lsm::test::Show(_b));                                     \
  } while (0)

#define ASSERT_NE(a, b)                                                    \
  do {                                                                     \
    auto&& _a = (a);                                                       \
    auto&& _b = (b);                                                       \
    if ((_a == _b))                                                        \
      LSM_FAIL(std::string("expected " #a " != " #b ", both = ") +         \
               ::lsm::test::Show(_a));                                     \
  } while (0)

#define ASSERT_OK(s)                                                       \
  do {                                                                     \
    ::lsm::Status _s = (s);                                                \
    if (!_s.ok()) LSM_FAIL("expected OK from " #s ", got: " + _s.ToString()); \
  } while (0)

#define LSM_TEST_MAIN(suite)                                               \
  int main() { return ::lsm::test::RunAll(suite); }
