#pragma once
#include <cstdint>
#include <stdint.h>
#include <string>

namespace fc
{

   using int128   = __int128;
   using int128_t = int128;
   using uint128   = unsigned __int128;
   using uint128_t = uint128;

  // String conversion helpers (replacement for boost::multiprecision .str())
  std::string to_string( unsigned __int128 v );
  std::string to_string( __int128 v );

  /**
   * Parse decimal digits, or hex digits after "0x". int128 also takes a leading '-', and reads hex without one as
   * the bit pattern of the result, so that 32 hex digits may set the sign bit. An empty string is zero.
   *
   * @throw parse_error_exception if the number is outside the range of the result type
   * @throw assert_exception on any other character
   * @{
   */
  unsigned __int128 uint128_from_string( const std::string& s );
  __int128 int128_from_string( const std::string& s );
  /// @}

  class variant;
  class json_writer;

  fc::uint128 to_uint128(std::uint64_t hi, uint64_t lo);
  fc::uint128 to_uint128(const fc::variant& v);
  fc::int128 to_int128(const fc::variant& v);


  void to_variant( const uint128& var,  variant& vo );
  void to_variant( const int128& var,  variant& vo );

  /**
   * Read an int64, uint64, uint128 or string variant, and for int128 an int128 variant. A string reads as
   * `*_from_string` parses it.
   *
   * @throw parse_error_exception if the value is outside the range of `vo`
   * @throw bad_cast_exception if the variant holds any other type
   * @{
   */
  void from_variant( const variant& var,  uint128& vo );
  void from_variant( const variant& var,  int128& vo );
  /// @}

  /// JSON shape: always-quoted decimal string, matching to_json_stream(variant, w)
  /// for int128_type / uint128_type variants.
  void to_json_stream( const uint128& var, json_writer& w );
  void to_json_stream( const int128& var,  json_writer& w );

  namespace raw
  {
    template<typename Stream>
    void pack( Stream& s, const uint128& u ) { s.write( (char*)&u, sizeof(u) ); }
    template<typename Stream>
    void unpack( Stream& s, uint128& u ) { s.read( (char*)&u, sizeof(u) ); }
  }

} // namespace fc
