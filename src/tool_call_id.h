#pragma once

// Internal helper shared by model.cpp and agent.cpp. Not an installed header.

#include <random>
#include <string>
#include <string_view>

namespace agent_cpp {

/// Makes an id for a tool call whose output format carries none: 9 random
/// alphanumeric characters, the form the Mistral chat templates insist on.
inline std::string
new_tool_call_id()
{
    static constexpr std::string_view ALPHABET =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static constexpr size_t LENGTH = 9;
    thread_local std::mt19937 rng{ std::random_device{}() };
    std::uniform_int_distribution<size_t> pick(0, ALPHABET.size() - 1);

    std::string id(LENGTH, '\0');
    for (char& c : id) {
        c = ALPHABET[pick(rng)];
    }
    return id;
}

} // namespace agent_cpp
