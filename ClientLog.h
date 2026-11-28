#pragma once

#include <cstdlib>
#include <sstream>
#include <string>

namespace ClientLog {

enum class Tag : unsigned {
    Verbose  = 1u << 0,
    Tx       = 1u << 1,
    Schedule = 1u << 2,
    Output   = 1u << 3,
};

inline unsigned enabledMask()
{
    static const unsigned mask = [] {
        const char* value = std::getenv("TCPMIDI_TRACE");
        if (!value)
            return 0u;

        unsigned result = 0;
        std::istringstream input(value);
        std::string token;
        while (std::getline(input, token, ',')) {
            if      (token == "verbose")  result |= static_cast<unsigned>(Tag::Verbose);
            else if (token == "tx")       result |= static_cast<unsigned>(Tag::Tx);
            else if (token == "schedule") result |= static_cast<unsigned>(Tag::Schedule);
            else if (token == "output")   result |= static_cast<unsigned>(Tag::Output);
        }
        return result;
    }();

    return mask;
}

inline void init()
{
    (void)enabledMask();
}

inline bool enabled(Tag tag)
{
    return (enabledMask() & static_cast<unsigned>(tag)) != 0;
}

} // namespace ClientLog