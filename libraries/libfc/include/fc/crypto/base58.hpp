#pragma once
#include <fc/string.hpp>
#include <fc/time.hpp>
#include <cstddef>
#include <vector>

namespace fc {
    /// An upper bound on the base58 characters that encode `bytes` bytes: log(256) / log(58) ~= 1.366, rounded up.
    constexpr size_t max_base58_size( size_t bytes ) { return bytes * 138 / 100 + 1; }

    std::string to_base58( const char* d, size_t s, const fc::yield_function_t& yield );
    std::string to_base58( const std::vector<char>& data, const fc::yield_function_t& yield );
    std::vector<char> from_base58( const std::string& base58_str );
    size_t from_base58( const std::string& base58_str, char* out_data, size_t out_data_len );
}
