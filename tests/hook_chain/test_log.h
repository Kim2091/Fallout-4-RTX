#pragma once

// Force-included in place of f4se_compat.h when the test builds
// src/hook_chain.cpp on its own: _MESSAGE goes to the test's log capture
// (hook_chain_test.cpp).

void TestLog(const char* fmt, ...);

#define _MESSAGE(fmt, ...) TestLog(fmt, ##__VA_ARGS__)
