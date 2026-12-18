#pragma once

#include <cstddef>
#include <cstdint>

namespace sysio::chain::webassembly {

   /// Type tag that precedes each packed print_fmt argument. The CDT's print header mirrors these values. Only nodes
   /// that print read the tags, so a new tag needs no protocol feature; an unknown tag prints a marker.
   enum class print_arg_type : uint8_t {
      i64       = 0,   ///< 8 bytes, little-endian two's complement
      u64       = 1,   ///< 8 bytes, little-endian
      i128      = 2,   ///< 16 bytes, little-endian two's complement
      u128      = 3,   ///< 16 bytes, little-endian
      f32       = 4,   ///< 4 bytes, IEEE-754 binary32 bits, little-endian
      f64       = 5,   ///< 8 bytes, IEEE-754 binary64 bits, little-endian
      f128      = 6,   ///< 16 bytes, IEEE-754 binary128 bits (wasm long double), little-endian
      boolean   = 7,   ///< 1 byte, 0 or 1
      character = 8,   ///< 1 byte
      string    = 9,   ///< varuint32 length, then the bytes
      name      = 10,  ///< 8 bytes, little-endian
      bytes     = 11,  ///< varuint32 length, then the bytes; printed as lowercase hex
   };

   /// Largest width or precision print_fmt formats, dynamic values included.
   inline constexpr size_t max_print_width = 1024;

   /// Most bytes one print_fmt call appends to the console, an error marker included.
   inline constexpr size_t max_print_output = 4 * 1024;

   /// Longest format string print_fmt reads.
   inline constexpr size_t max_print_format = max_print_output;

   /// Most arguments one print_fmt call takes.
   inline constexpr size_t max_print_args = 128;

   /// Most bytes the bytes arguments of one print_fmt call hold together; their hex form is twice as long.
   inline constexpr size_t max_print_bytes_total = max_print_output / 2;

   /// Most that the fields of one print_fmt call count together: a field that quotes text counts its argument, up to
   /// the output limit, and twice with a width or precision; a floating-point field counts its precision, and in `f`
   /// notation also its digits before the point, and 6 without a precision.
   inline constexpr size_t max_print_field_work = max_print_output;

   /// Largest integer `{:c}` prints.
   inline constexpr uint64_t max_print_char_code = 0xff;

} // namespace sysio::chain::webassembly
