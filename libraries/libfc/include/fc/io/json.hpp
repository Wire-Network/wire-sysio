#pragma once
#include <fc/variant.hpp>
#include <fc/filesystem.hpp>
#include <fc/time.hpp>
#include <fc/utility.hpp>
#include <fc/exception/exception.hpp>

#include <optional>
#include <string_view>
#include <unordered_map>

#define DEFAULT_MAX_RECURSION_DEPTH 200

namespace fc
{
   using std::ostream;
   class variant_size_budget;

   /// Owns serialized JSON values used in one variant tree. Markers share immutable object
   /// storage with the registry, so a value from decoded input cannot impersonate a marker.
   class json_fragments {
   public:
      /// Account for both the retained fragment and its copy in the output buffer.
      static constexpr size_t budget_copies = 2;

      /// Make a marker for one complete JSON value emitted by a serializer.
      variant add(std::string serialized);

      /// Look up a marker by object identity. Ordinary variants have no associated JSON.
      std::optional<std::string_view> find(const variant& marker) const;

      /// The total serialized size of the registered values.
      size_t size_bytes() const { return bytes; }

   private:
      struct fragment {
         variant owner;
         std::string serialized;
      };
      std::unordered_map<const void*, fragment> values;
      size_t bytes = 0;
   };

   /**
    *  Provides interface for json serialization.
    *
    *  json strings are always UTF8
    */
   class json
   {
      public:
         enum class parse_type : unsigned char
         {
            legacy_parser         = 0,
            strict_parser         = 1,
            relaxed_parser        = 2,
            legacy_parser_with_string_doubles = 3
         };
         using yield_function_t = fc::optional_delegate<void(size_t)>;
         static constexpr uint64_t max_length_limit = std::numeric_limits<uint64_t>::max();
         static constexpr uint32_t default_max_recursion_depth = DEFAULT_MAX_RECURSION_DEPTH;
         static constexpr size_t escape_string_yield_check_count = 128;
         static variant  from_string( const std::string& utf8_str, const parse_type ptype = parse_type::legacy_parser, uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH );
         static std::string to_string( const variant& v, const yield_function_t& yield );
         /// Append a JSON value, substituting serialized values for markers from this registry.
         static void append_to(std::string& out, const variant& value, const json_fragments& fragments);

         /// Apply the legacy numeric formatting to valid, serialized JSON without building a variant tree.
         static std::string normalize_legacy_numbers(std::string serialized, variant_size_budget& scratch);
         static std::string to_pretty_string( const variant& v, const yield_function_t& yield );

         static bool     is_valid( const std::string& json_str, const parse_type ptype = parse_type::legacy_parser, const uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH );

         template<typename T>
         static bool     save_to_file( const T& v, const std::filesystem::path& fi, const bool pretty = true )
         {
            return save_to_file( variant(v), fi, pretty );
         }

         static bool     save_to_file( const variant& v, const std::filesystem::path& fi, const bool pretty = true );
         static variant  from_file( const std::filesystem::path& p, const parse_type ptype = parse_type::legacy_parser, const uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH );

         template<typename T>
         static T from_file( const std::filesystem::path& p, const parse_type ptype = parse_type::legacy_parser, const uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH )
         {
            return json::from_file(p, ptype, max_depth).as<T>();
         }

         template<typename T>
         static std::string to_string( const T& v, const fc::time_point& deadline, const uint64_t max_len = max_length_limit )
         {
            const auto yield = [&](size_t s) {
               FC_CHECK_DEADLINE(deadline);
               FC_ASSERT(s <= max_len);
            };
            return to_string( variant(v), yield );
         }

         template<typename T>
         static std::string to_log_string( const T& v, const fc::time_point& deadline = fc::time_point::now() + fc::exception::format_time_limit, const uint64_t max_len = max_length_limit )
         {
            try {
               const auto yield = [&](size_t s) {
                  FC_CHECK_DEADLINE(deadline);
                  FC_ASSERT(s <= max_len);
               };
               return to_string( variant(v), yield );
            } catch (...) {
               return std::string("Unable to convert ") + typeid(T).name() + " to JSON";
            }
         }

         template<typename T>
         static std::string to_pretty_string( const T& v, const fc::time_point& deadline = fc::time_point::maximum(), const uint64_t max_len = max_length_limit )
         {
            const auto yield = [&](size_t s) {
               FC_CHECK_DEADLINE(deadline);
               FC_ASSERT( s <= max_len );
            };
            return to_pretty_string( variant(v), yield );
         }

         template<typename T>
         static bool save_to_file( const T& v, const std::string& p, const bool pretty = true )
         {
            return save_to_file( variant(v), std::filesystem::path(p), pretty );
         }
   };

   std::string escape_string( const std::string_view& str, const json::yield_function_t& yield, bool escape_control_chars = true );
   /// Returns true if any characters were escaped or invalid UTF-8 was pruned.
   bool        escape_string( const std::string_view& str, std::string& out, const json::yield_function_t& yield, bool escape_control_chars = true );

} // fc

#undef DEFAULT_MAX_RECURSION_DEPTH
