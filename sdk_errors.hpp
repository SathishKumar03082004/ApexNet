#pragma once

#include <cstdio>

namespace apexnet::sdk {
inline thread_local char error_text[256]{};
inline void error(const char* message) { std::snprintf(error_text, sizeof(error_text), "%s", message); }
}
