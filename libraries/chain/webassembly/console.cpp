#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/webassembly/print_args.hpp>

#include <fc/crypto/hex.hpp>
#include <softfloat/softfloat.hpp>

#include <fmt/args.h>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <bit>
#include <climits>
#include <cstring>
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
      /// A content problem in a print_fmt call. Caught inside print_fmt, which prints the reason as a marker.
      struct print_error {
         std::string reason;
      };

      constexpr char print_error_prefix[] = "<print_fmt error: ";
      constexpr char print_error_suffix[] = ">";

      /// Width and precision values found while decoding, by argument index, for checking dynamic `{:{}}` specs.
      using integer_args = std::vector<std::optional<uint64_t>>;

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

      /// Decodes the packed arguments into fmt's dynamic store, recording each integer for the width check.
      void decode_args(span<const char> args, fmt::dynamic_format_arg_store<fmt::format_context>& store,
                       integer_args& integers) {
         arg_reader reader(args);
         size_t     bytes_total = 0;
         while (!reader.done()) {
            if (integers.size() == max_print_args)
               throw print_error{fmt::format("more than {} arguments", max_print_args)};
            const uint8_t tag_byte = reader.read_byte();
            const auto tag = magic_enum::enum_cast<print_arg_type>(tag_byte);
            if (!tag)
               throw print_error{fmt::format("unknown argument tag {}", tag_byte)};
            std::optional<uint64_t> integer;
            switch (*tag) {
               case print_arg_type::i64: {
                  const auto v = static_cast<int64_t>(reader.read_le<uint64_t>());
                  if (v >= 0)
                     integer = static_cast<uint64_t>(v);
                  store.push_back(v);
                  break;
               }
               case print_arg_type::u64: {
                  const uint64_t v = reader.read_le<uint64_t>();
                  integer = v;
                  store.push_back(v);
                  break;
               }
               case print_arg_type::i128: {
                  const auto v = static_cast<__int128>(reader.read_le<unsigned __int128>());
                  store.push_back(v);
                  break;
               }
               case print_arg_type::u128: {
                  store.push_back(reader.read_le<unsigned __int128>());
                  break;
               }
               case print_arg_type::f32: {
                  store.push_back(std::bit_cast<float>(reader.read_le<uint32_t>()));
                  break;
               }
               case print_arg_type::f64: {
                  store.push_back(std::bit_cast<double>(reader.read_le<uint64_t>()));
                  break;
               }
               case print_arg_type::f128: {
                  // A host long double differs by architecture, so every node prints the f128 as a double.
                  softfloat128_t f;
                  const unsigned __int128 bits = reader.read_le<unsigned __int128>();
                  static_assert(sizeof(f) == sizeof(bits));
                  std::memcpy(&f, &bits, sizeof(f));
                  store.push_back(from_softfloat64(f128M_to_f64(&f)));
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
                  store.push_back(static_cast<char>(reader.read_byte()));
                  break;
               }
               case print_arg_type::string: {
                  // A view into the call's argument buffer, which outlives the formatting below.
                  store.push_back(reader.read_sized());
                  break;
               }
               case print_arg_type::name: {
                  store.push_back(name{reader.read_le<uint64_t>()}.to_string());
                  break;
               }
               case print_arg_type::bytes: {
                  const std::string_view b = reader.read_sized();
                  bytes_total += b.size();
                  if (bytes_total > max_print_bytes_total)
                     throw print_error{fmt::format("bytes arguments above {} bytes in total", max_print_bytes_total)};
                  store.push_back(fc::to_hex(b.data(), b.size()));
                  break;
               }
            }
            integers.push_back(integer);
         }
      }

      /// Refuses widths and precisions above max_print_width, which fmt would otherwise pad or compute in full, and
      /// drops the locale flag `L` so output never depends on a node's locale. Walks the replacement fields with the
      /// std::format grammar; a field it cannot read is refused.
      class format_limit_checker {
       public:
         format_limit_checker(std::string_view fmt, const integer_args& integers)
            : fmt_(fmt), integers_(integers) {}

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

         /// Checks a width or precision: a literal number, or a nested `{id}` naming an integer argument.
         void width_or_precision() {
            if (peek() == '{') {
               ++pos_;
               const size_t id = arg_id();
               if (peek() != '}')
                  throw print_error{"unterminated dynamic width or precision"};
               ++pos_;
               if (id >= integers_.size() || !integers_[id] || *integers_[id] > max_print_width)
                  throw print_error{fmt::format("dynamic width or precision must be an integer in [0, {}]",
                                                max_print_width)};
            } else if (is_digit(peek())) {
               number();
            }
         }

         /// Length of the UTF-8 code point at `at`, for the fill character. The top bits of its lead byte give it.
         size_t code_point_length(size_t at) const {
            struct lead_pattern {
               unsigned      shift;   ///< drops the bits below the pattern
               unsigned char bits;    ///< the lead byte's top bits
               size_t        length;  ///< bytes in the code point
            };
            constexpr lead_pattern patterns[] = {{7, 0b0, 1}, {5, 0b110, 2}, {4, 0b1110, 3}, {3, 0b11110, 4}};
            const auto lead = static_cast<unsigned char>(fmt_[at]);
            for (const lead_pattern& p : patterns)
               if ((lead >> p.shift) == p.bits)
                  return p.length;
            throw print_error{"invalid UTF-8 in format spec"};
         }

         /// Checks `[arg_id][:spec]}` after an opening brace.
         void replacement_field() {
            arg_id();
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
            width_or_precision();
            if (peek() == '.') {
               ++pos_;
               if (peek() != '{' && !is_digit(peek()))
                  throw print_error{"expected a precision after '.'"};
               width_or_precision();
            }
            if (peek() == 'L') { locale_flags_.push_back(pos_); ++pos_; }
            if (peek() != '\0' && type_chars.find(peek()) != std::string_view::npos) ++pos_;
            if (peek() != '}')
               throw print_error{"unsupported format spec"};
            ++pos_;
         }

         std::string_view    fmt_;
         const integer_args& integers_;
         size_t              pos_ = 0;
         size_t              next_automatic_ = 0;
         std::vector<size_t> locale_flags_;  ///< positions of `L` flags to drop
      };

      /// Allocator for the output buffer. fmt grows a memory buffer only up to its allocator's max_size(), then asks
      /// for exactly what it needs, so the first allocation past max_print_output stops the formatting with a
      /// print_error, through fmt's ordinary error path.
      struct capped_allocator {
         using value_type = char;

         char* allocate(size_t n) {
            if (n > max_print_output)
               throw print_error{fmt::format("output above {} bytes", max_print_output)};
            return std::allocator<char>{}.allocate(n);
         }
         void deallocate(char* p, size_t n) { std::allocator<char>{}.deallocate(p, n); }
         size_t max_size() const { return max_print_output; }
         bool operator==(const capped_allocator&) const = default;
      };

      using capped_buffer = fmt::basic_memory_buffer<char, fmt::inline_buffer_size, capped_allocator>;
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
         integer_args integers;
         decode_args(args, store, integers);
         const std::string format = format_limit_checker(std::string_view(fmt.data(), fmt.size()), integers).check();
         fmt::vformat_to(fmt::appender(buffer), format, store);
      } catch (const print_error& e) {
         append_error(e.reason);
      } catch (const fmt::format_error& e) {
         append_error(e.what());
      } catch (const std::exception& e) {
         append_error(e.what());
      } catch (const fc::exception& e) {
         append_error(e.top_message());
      }
      // What was formatted before an error, cut to leave room for the marker, then the marker.
      const size_t room = max_print_output - std::min(error.size(), max_print_output);
      context.console_append(std::string_view(buffer.data(), std::min(buffer.size(), room)));
      if (!error.empty())
         context.console_append(error);
   }
}}} // ns sysio::chain::webassembly
