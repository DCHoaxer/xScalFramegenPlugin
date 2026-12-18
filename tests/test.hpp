#pragma once

#include <cstdio>
#include <stdexcept>

namespace fallout76::dlssFrameGen::tests {

inline void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

}

#define NX_CHECK(expression) \
    do { \
        if (!(expression)) { \
            std::fprintf(stderr, "%s(%d): check failed: %s\n", __FILE__, __LINE__, #expression); \
            ++failures; \
        } \
    } while (false)
