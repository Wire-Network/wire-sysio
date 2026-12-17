#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/webassembly/print_args.hpp>

#include <fc/crypto/hex.hpp>
#include <softfloat/softfloat.hpp>

#include <fmt/args.h>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Console output is not consensus: only nodes running with contracts_console format anything, and nothing a
// contract can observe depends on it. That is why print_fmt may format floating-point values on the host. It is also
// why nothing in here may throw past print_fmt: a content-dependent abort on console nodes alone would split them from
// the chain.

namespace sysio { namespace chain { namespace webassembly {
   namespace {
      /// A `char` argument. fmt quotes one above 0x7f as an escape only where `char` is signed; its formatter below
      /// makes `{:?}` of one the same on every target.
      struct print_char {
         uint8_t value = 0;
      };

      /// The largest ASCII character.
      constexpr uint8_t max_ascii = 0x7f;

      /// Hex digits of a `{:?}` escape.
      constexpr char hex_digits[] = "0123456789abcdef";
   } // namespace
}}} // ns sysio::chain::webassembly

/// Formats a print_char as fmt formats a `char`. For `{:?}` of one above 0x7f it formats `\x01`, which fmt escapes on
/// every target, with the same spec, and puts the char's hex digits in place of `01`.
template <>
struct fmt::formatter<sysio::chain::webassembly::print_char> : fmt::formatter<char> {
   constexpr auto parse(fmt::format_parse_context& ctx) -> const char* {
      const char* begin = ctx.begin();
      const char* end   = fmt::formatter<char>::parse(ctx);
      quoted_ = end != begin && end[-1] == '?';
      return end;
   }

   template <typename Context>
   auto format(sysio::chain::webassembly::print_char c, Context& ctx) const -> decltype(ctx.out()) {
      using sysio::chain::webassembly::hex_digits;
      if (!quoted_ || c.value <= sysio::chain::webassembly::max_ascii)
         return fmt::formatter<char>::format(static_cast<char>(c.value), ctx);
      constexpr char             placeholder = '\x01';
      constexpr std::string_view escape      = "\\x01'";
      fmt::memory_buffer         text;
      Context                    text_ctx(fmt::appender(text), ctx.args(), ctx.locale());
      fmt::formatter<char>::format(placeholder, text_ctx);
      const size_t at = std::string_view(text.data(), text.size()).find(escape);
      if (at != std::string_view::npos) {
         text[at + 2] = hex_digits[c.value >> 4];
         text[at + 3] = hex_digits[c.value & 0x0f];
      }
      return std::copy(text.begin(), text.end(), ctx.out());
   }

 private:
   bool quoted_ = false;
};

namespace sysio { namespace chain { namespace webassembly {
   namespace {
      /// A content problem in a print_fmt call. Caught inside print_fmt, which prints the reason as a marker.
      struct print_error {
         std::string reason;
      };

      /// fmt's precision for `f` notation without one.
      constexpr size_t default_fixed_precision = 6;

      /// Decimal digits before the point of a floating-point value in `f` notation, from its biased binary exponent: a
      /// finite value below 2^(e+1) has at most floor((e + 1) * log10 2) + 1 of them. None for infinity or NaN.
      constexpr size_t integer_digits(uint64_t biased_exponent, uint64_t max_biased_exponent, uint64_t bias) {
         constexpr uint64_t log10_2_numerator   = 30103; // log10 2, rounded up
         constexpr uint64_t log10_2_denominator = 100000;
         if (biased_exponent == max_biased_exponent)
            return 0;
         if (biased_exponent < bias)
            return 1;
         return (biased_exponent - bias + 1) * log10_2_numerator / log10_2_denominator + 1;
      }

      /// Digits before the point of a `float` in `f` notation; see integer_digits.
      constexpr size_t float_integer_digits(uint32_t bits) {
         constexpr uint32_t mantissa_bits = 23, exponent_mask = 0xff, bias = 127;
         return integer_digits((bits >> mantissa_bits) & exponent_mask, exponent_mask, bias);
      }

      /// Digits before the point of a `double` in `f` notation; see integer_digits.
      constexpr size_t double_integer_digits(uint64_t bits) {
         constexpr uint64_t mantissa_bits = 52, exponent_mask = 0x7ff, bias = 1023;
         return integer_digits((bits >> mantissa_bits) & exponent_mask, exponent_mask, bias);
      }

      static_assert(double_integer_digits(0x7fefffffffffffff) == 309); // the largest double
      static_assert(double_integer_digits(0x3ff0000000000000) == 1);   // 1.0
      static_assert(double_integer_digits(0x408f380000000000) == 4);   // 999.0
      static_assert(float_integer_digits(0x7f7fffff) == 39);           // the largest float

      constexpr char print_error_prefix[] = "<print_fmt error: ";
      constexpr char print_error_suffix[] = ">";

      /// What the format check needs to know of an argument.
      struct arg_info {
         std::optional<uint64_t> integer;                    ///< its value, if a dynamic width or precision may use it
         size_t                  text_size          = 0;     ///< bytes of text it prints as, up to the output limit
         bool                    is_float           = false;
         size_t                  integer_digits     = 0;     ///< of a floating-point argument in `f` notation
         bool                    outside_char_range = false; ///< an integer outside [0, 255], which `{:c}` refuses
      };
      using arg_infos = std::vector<arg_info>;

      /// Reads packed print_fmt arguments. Every read is bounds-checked and reports a short buffer as a print_error.
      class arg_reader {
       public:
         explicit arg_reader(span<const char> args) : next_(args.data()), end_(args.data() + args.size()) {}

         bool done() const { return next_ == end_; }

         /// Reads N little-endian bytes into an unsigned integer of that width.
         template <typename T>
         T read_le() {
            static_assert(std::is_unsigned_v<T>);
            require(sizeof(T));
            T value = 0;
            for (size_t i = 0; i < sizeof(T); ++i)
               value |= static_cast<T>(static_cast<unsigned char>(next_[i])) << (CHAR_BIT * i);
            next_ += sizeof(T);
            return value;
         }

         uint8_t read_byte() { return read_le<uint8_t>(); }

         /// Reads a varuint32 length followed by that many bytes.
         std::string_view read_sized() {
            constexpr size_t   max_varuint32_bytes = 5;
            constexpr uint8_t  continuation_bit    = 0x80;
            constexpr uint8_t  payload_bits        = 0x7f;
            constexpr unsigned payload_bit_count   = 7;
            uint64_t length = 0;
            for (size_t i = 0;; ++i) {
               if (i == max_varuint32_bytes)
                  throw print_error{"argument length is not a varuint32"};
               const uint8_t b = read_byte();
               length |= static_cast<uint64_t>(b & payload_bits) << (payload_bit_count * i);
               if (!(b & continuation_bit))
                  break;
            }
            require(length);
            std::string_view result(next_, length);
            next_ += length;
            return result;
         }

       private:
         void require(uint64_t n) const {
            if (static_cast<uint64_t>(end_ - next_) < n)
               throw print_error{"truncated arguments"};
         }

         const char* next_;
         const char* end_;
      };

      /// Decodes the packed arguments into fmt's dynamic store, recording what the format check needs.
      void decode_args(span<const char> args, fmt::dynamic_format_arg_store<fmt::format_context>& store,
                       arg_infos& infos) {
         arg_reader reader(args);
         size_t     bytes_total = 0;
         while (!reader.done()) {
            if (infos.size() == max_print_args)
               throw print_error{fmt::format("more than {} arguments", max_print_args)};
            const uint8_t                       tag_byte = reader.read_byte();
            const std::optional<print_arg_type> tag      = magic_enum::enum_cast<print_arg_type>(tag_byte);
            if (!tag)
               throw print_error{fmt::format("unknown argument tag {}", tag_byte)};
            arg_info info;
            // The store copies a std::string and keeps only a view of a std::string_view.
            const auto push_text = [&](const auto& text) {
               info.text_size = std::min(text.size(), max_print_output);
               store.push_back(text);
            };
            switch (*tag) {
               case print_arg_type::i64: {
                  const int64_t v = static_cast<int64_t>(reader.read_le<uint64_t>());
                  if (v >= 0)
                     info.integer = static_cast<uint64_t>(v);
                  info.outside_char_range = v < 0 || v > static_cast<int64_t>(max_print_char_code);
                  store.push_back(v);
                  break;
               }
               case print_arg_type::u64: {
                  const uint64_t v = reader.read_le<uint64_t>();
                  info.integer            = v;
                  info.outside_char_range = v > max_print_char_code;
                  store.push_back(v);
                  break;
               }
               case print_arg_type::i128: {
                  const __int128 v = static_cast<__int128>(reader.read_le<unsigned __int128>());
                  info.outside_char_range = v < 0 || v > static_cast<__int128>(max_print_char_code);
                  store.push_back(v);
                  break;
               }
               case print_arg_type::u128: {
                  const unsigned __int128 v = reader.read_le<unsigned __int128>();
                  info.outside_char_range = v > max_print_char_code;
                  store.push_back(v);
                  break;
               }
               case print_arg_type::f32: {
                  const uint32_t bits = reader.read_le<uint32_t>();
                  info.is_float       = true;
                  info.integer_digits = float_integer_digits(bits);
                  store.push_back(std::bit_cast<float>(bits));
                  break;
               }
               case print_arg_type::f64: {
                  const uint64_t bits = reader.read_le<uint64_t>();
                  info.is_float       = true;
                  info.integer_digits = double_integer_digits(bits);
                  store.push_back(std::bit_cast<double>(bits));
                  break;
               }
               case print_arg_type::f128: {
                  // A host long double differs by architecture, so every node prints the f128 as a double.
                  softfloat128_t f;
                  const unsigned __int128 bits = reader.read_le<unsigned __int128>();
                  static_assert(sizeof(f) == sizeof(bits));
                  std::memcpy(&f, &bits, sizeof(f));
                  const softfloat64_t as_double = f128M_to_f64(&f);
                  info.is_float       = true;
                  info.integer_digits = double_integer_digits(as_double.v);
                  store.push_back(from_softfloat64(as_double));
                  break;
               }
               case print_arg_type::boolean: {
                  const uint8_t v = reader.read_byte();
                  if (v > 1)
                     throw print_error{fmt::format("bool argument must be 0 or 1, got {}", v)};
                  store.push_back(v == 1);
                  break;
               }
               case print_arg_type::character: {
                  store.push_back(print_char{reader.read_byte()});
                  break;
               }
               case print_arg_type::string: {
                  // A view into the call's argument buffer, which outlives the formatting below. fmt measures all of
                  // an aligned string before it writes any, so give it no more than it takes to pass the output limit.
                  push_text(reader.read_sized().substr(0, max_print_output + 1));
                  break;
               }
               case print_arg_type::name: {
                  push_text(name{reader.read_le<uint64_t>()}.to_string());
                  break;
               }
               case print_arg_type::bytes: {
                  const std::string_view b = reader.read_sized();
                  bytes_total += b.size();
                  if (bytes_total > max_print_bytes_total)
                     throw print_error{fmt::format("bytes arguments above {} bytes in total", max_print_bytes_total)};
                  push_text(fc::to_hex(b.data(), b.size()));
                  break;
               }
            }
            infos.push_back(info);
         }
      }

      /// Refuses what fmt would do too much work for: widths and precisions above max_print_width, and fields that count
      /// more than max_print_field_work together (see count_field). Refuses `{:c}` of an integer outside [0, 255].
      /// Drops the locale flag `L` so output never
      /// depends on a node's locale. Walks the replacement fields with the std::format grammar; a field it cannot read
      /// is refused.
      class format_limit_checker {
       public:
         format_limit_checker(std::string_view fmt, const arg_infos& infos)
            : fmt_(fmt), infos_(infos) {}

         /// Checks the format and returns it without its `L` flags.
         std::string check() {
            walk();
            std::string sanitized;
            sanitized.reserve(fmt_.size());
            size_t from = 0;
            for (const size_t at : locale_flags_) {
               sanitized.append(fmt_.substr(from, at - from));
               from = at + 1;
            }
            sanitized.append(fmt_.substr(from));
            return sanitized;
         }

       private:
         void walk() {
            while (pos_ < fmt_.size()) {
               const char c = fmt_[pos_];
               if (c == '{') {
                  if (peek(1) == '{') { pos_ += 2; continue; }
                  ++pos_;
                  replacement_field();
               } else if (c == '}') {
                  if (peek(1) != '}')
                     throw print_error{"unmatched '}' in format string"};
                  pos_ += 2;
               } else {
                  ++pos_;
               }
            }
         }

         static constexpr std::string_view align_chars = "<>^";
         static constexpr std::string_view sign_chars  = "+- ";
         static constexpr std::string_view type_chars  = "aAbBcdeEfFgGosxX?";

         char peek(size_t ahead = 0) const {
            return pos_ + ahead < fmt_.size() ? fmt_[pos_ + ahead] : '\0';
         }

         static bool is_digit(char c) { return c >= '0' && c <= '9'; }

         /// Reads a decimal number, refusing one past max_print_width (argument ids and widths both stay small).
         uint64_t number() {
            uint64_t value = 0;
            if (!is_digit(peek()))
               throw print_error{"expected a number in format spec"};
            while (is_digit(peek())) {
               value = value * 10 + static_cast<uint64_t>(peek() - '0');
               if (value > max_print_width)
                  throw print_error{fmt::format("width, precision or argument id above {}", max_print_width)};
               ++pos_;
            }
            return value;
         }

         /// Reads an optional argument id; with none, takes the next automatic index.
         size_t arg_id() {
            if (is_digit(peek()))
               return static_cast<size_t>(number());
            return next_automatic_++;
         }

         /// Checks an optional width or precision, a literal number or a nested `{id}` naming an integer argument, and
         /// returns its value.
         size_t width_or_precision() {
            if (peek() == '{') {
               ++pos_;
               const size_t id = arg_id();
               if (peek() != '}')
                  throw print_error{"unterminated dynamic width or precision"};
               ++pos_;
               if (id >= infos_.size() || !infos_[id].integer || *infos_[id].integer > max_print_width)
                  throw print_error{fmt::format("dynamic width or precision must be an integer in [0, {}]",
                                                max_print_width)};
               return *infos_[id].integer;
            }
            return is_digit(peek()) ? number() : 0;
         }

         /// Counts the work fmt does for a field beyond what it prints: a field that quotes text escapes all of its
         /// argument, twice with a width or precision; a floating-point field computes the digits of its precision, and
         /// in `f` notation also those before the point, with a precision of 6 when it has none.
         void count_field(size_t id, bool has_width, bool has_precision, size_t precision, char type) {
            if (id >= infos_.size())
               return;
            const arg_info& info = infos_[id];
            if (type == '?') {
               field_work_ += info.text_size * (has_width || has_precision ? 2 : 1);
            } else if (info.is_float) {
               field_work_ += has_precision ? precision : 0;
               if (type == 'f' || type == 'F')
                  field_work_ += info.integer_digits + (has_precision ? 0 : default_fixed_precision);
            }
            if (field_work_ > max_print_field_work)
               throw print_error{fmt::format("quoted text and float digits above {} bytes in total",
                                             max_print_field_work)};
         }

         /// Length of the UTF-8 code point at `at`, for the fill character. The top bits of its lead byte give it.
         size_t code_point_length(size_t at) const {
            struct lead_pattern {
               unsigned      shift;   ///< drops the bits below the pattern
               unsigned char bits;    ///< the lead byte's top bits
               size_t        length;  ///< bytes in the code point
            };
            constexpr lead_pattern patterns[] = {{7, 0b0, 1}, {5, 0b110, 2}, {4, 0b1110, 3}, {3, 0b11110, 4}};
            const unsigned char lead = static_cast<unsigned char>(fmt_[at]);
            for (const lead_pattern& p : patterns)
               if ((lead >> p.shift) == p.bits)
                  return p.length;
            throw print_error{"invalid UTF-8 in format spec"};
         }

         /// Checks `[arg_id][:spec]}` after an opening brace.
         void replacement_field() {
            const size_t id = arg_id();
            if (peek() == '}') { ++pos_; return; }
            if (peek() != ':')
               throw print_error{"invalid replacement field"};
            ++pos_;
            // [[fill]align]
            if (pos_ < fmt_.size() && peek() != '}') {
               const size_t fill_len = code_point_length(pos_);
               if (align_chars.find(peek(fill_len)) != std::string_view::npos)
                  pos_ += fill_len + 1;
               else if (align_chars.find(peek()) != std::string_view::npos)
                  ++pos_;
            }
            if (sign_chars.find(peek()) != std::string_view::npos && peek() != '\0') ++pos_;
            if (peek() == '#') ++pos_;
            if (peek() == '0') ++pos_;
            const bool has_width = peek() == '{' || is_digit(peek());
            width_or_precision();
            const bool has_precision = peek() == '.';
            size_t     precision     = 0;
            if (has_precision) {
               ++pos_;
               if (peek() != '{' && !is_digit(peek()))
                  throw print_error{"expected a precision after '.'"};
               precision = width_or_precision();
            }
            if (peek() == 'L') { locale_flags_.push_back(pos_); ++pos_; }
            const char type = peek() != '\0' && type_chars.find(peek()) != std::string_view::npos ? peek() : '\0';
            count_field(id, has_width, has_precision, precision, type);
            if (type == 'c' && id < infos_.size() && infos_[id].outside_char_range)
               throw print_error{fmt::format("{{:c}} needs an integer in [0, {}]", max_print_char_code)};
            if (type != '\0') ++pos_;
            if (peek() != '}')
               throw print_error{"unsupported format spec"};
            ++pos_;
         }

         std::string_view    fmt_;
         const arg_infos&    infos_;
         size_t              pos_ = 0;
         size_t              next_automatic_ = 0;
         size_t              field_work_ = 0;  ///< see count_field
         std::vector<size_t> locale_flags_;  ///< positions of `L` flags to drop
      };

      static_assert(FMT_VERSION == 120000, "print_fmt formats with fmt 12.0.0, the version the CDT's native tester bundles");

      /// fmt's output, up to the output limit. A write past it fills the buffer and then throws a print_error, through
      /// fmt's ordinary error path.
      class capped_buffer : public fmt::detail::buffer<char> {
       public:
         capped_buffer() : buffer(grow) { set(store_.data(), store_.size()); }

       private:
         /// fmt calls this when its next write does not fit. While there is room left it writes as much as fits.
         static void grow(buffer& self, size_t) {
            if (self.size() == self.capacity())
               throw print_error{fmt::format("output above {} bytes", max_print_output)};
         }

         std::array<char, max_print_output> store_;
      };
   } // namespace

   void interface::print_fmt( span<const char> fmt, span<const char> args ) {
      if (!context.control.contracts_console())
         return;

      capped_buffer buffer;
      std::string error;
      const auto append_error = [&](std::string_view reason) {
         error += print_error_prefix;
         error += reason;
         error += print_error_suffix;
      };
      try {
         if (fmt.size() > max_print_format)
            throw print_error{fmt::format("format string above {} bytes", max_print_format)};
         fmt::dynamic_format_arg_store<fmt::format_context> store;
         arg_infos infos;
         decode_args(args, store, infos);
         const std::string format = format_limit_checker(std::string_view(fmt.data(), fmt.size()), infos).check();
         fmt::vformat_to(fmt::appender(buffer), format, store);
      } catch (const print_error& e) {
         append_error(e.reason);
      } catch (const fmt::format_error& e) {
         append_error(e.what());
      } catch (const std::exception& e) {
         append_error(e.what());
      }
      // What was formatted before an error, cut to leave room for the marker, then the marker.
      const size_t room = max_print_output - std::min(error.size(), max_print_output);
      context.console_append(std::string_view(buffer.data(), std::min(buffer.size(), room)));
      if (!error.empty())
         context.console_append(error);
   }
}}} // ns sysio::chain::webassembly
