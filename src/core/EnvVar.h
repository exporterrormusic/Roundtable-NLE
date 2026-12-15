/*
 * EnvVar.h - read an environment variable (diagnostic and override switches).
 *
 * On Windows this uses _dupenv_s, so callers get a copy rather than a pointer
 * into the CRT's environment block.
 */

#pragma once

#include <cstdlib>
#include <optional>
#include <string>

namespace rt {

/// The variable's value, or nullopt when it is not set.
[[nodiscard]] inline std::optional<std::string> envVar(const char* name)
{
#ifdef _WIN32
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr)
        return std::nullopt;
    std::string result(value);
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name);
    if (value == nullptr) return std::nullopt;
    return std::string(value);
#endif
}

} // namespace rt
