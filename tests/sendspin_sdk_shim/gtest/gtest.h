// SPDX-License-Identifier: MIT
// The two GoogleTest macros the SDK's shared test helpers use (tests/
// lifecycle_test_fixtures.h and record_test_helpers.h). The offline Sendspin
// lane has no GoogleTest archive, and the UI's fixtures bring their own checks.
// A helper that fails has built an invalid fixture, so it ends the program.
#ifndef LIBREECHO_SENDSPIN_SDK_SHIM_GTEST_H
#define LIBREECHO_SENDSPIN_SDK_SHIM_GTEST_H

#include <cstdlib>
#include <iostream>

namespace libreecho::sendspin::test {

struct HelperFailure {
    HelperFailure(const char* file, int line, const char* what) {
        std::cerr << "FAIL " << file << ":" << line << ": " << what << ": ";
    }
    HelperFailure(const HelperFailure&) = delete;
    HelperFailure& operator=(const HelperFailure&) = delete;
    ~HelperFailure() {
        std::cerr << std::endl;
        std::abort();
    }
    template <typename T>
    HelperFailure& operator<<(const T& value) {
        std::cerr << value;
        return *this;
    }
};

}  // namespace libreecho::sendspin::test

#define ADD_FAILURE() ::libreecho::sendspin::test::HelperFailure(__FILE__, __LINE__, "SDK test helper")
#define EXPECT_TRUE(condition) \
    if (condition) {           \
    } else                     \
        ::libreecho::sendspin::test::HelperFailure(__FILE__, __LINE__, #condition)

#endif  // LIBREECHO_SENDSPIN_SDK_SHIM_GTEST_H
