#pragma once

// Stands in for F4SE's PluginAPI.h in the cell viewer host: the plugin files the
// host compiles (config.cpp) only need _MESSAGE, which prints to stdout here.

#include <cstdarg>
#include <cstdio>

inline void _MESSAGE(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::printf("\n");
}
