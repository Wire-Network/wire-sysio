#pragma once
#include <fc/variant.hpp>
#include <fc/filesystem.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/time.hpp>
#include <fc/utility.hpp>
#include <fc/exception/exception.hpp>

#include <ranges>

#define DEFAULT_MAX_RECURSION_DEPTH 200

namespace fc
{
   using std::ostream;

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
         static constexpr size_t escape_string_yield_check_count = 128;
         static variant  from_string( const std::string& utf8_str, const parse_type ptype = parse_type::legacy_parser, uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH );
         static std::string to_string( const variant& v, const yield_function_t& yield );
         static std::string to_pretty_string( const variant& v, const yield_function_t& yield );

         static bool     is_valid( const std::string& json_str, const parse_type ptype = parse_type::legacy_parser, const uint32_t max_depth = DEFAULT_MAX_RECURSION_DEPTH );

         template<typename T>
         static bool     save_to_file( const T& v, const std::filesystem::path& fi, const bool pretty = true )
         {
            return save_to_file( variant(v), fi, pretty );
         }

         /// Writes `v` as JSON to `fi`; returns false if the file could not be opened, written, flushed or closed.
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

         /// `v` as JSON, or a text naming its type if that fails or passes `deadline`. The deadline is checked before
         /// each value converted to a variant with a to_variant overload, and while the JSON is written.
         template<typename T>
         static std::string to_log_string( const T& v, const fc::time_point& deadline = fc::time_point::now() + fc::exception::format_time_limit, const uint64_t max_len = max_length_limit )
         {
            try {
               const auto yield = [&](size_t s) {
                  FC_CHECK_DEADLINE(deadline);
                  FC_ASSERT(s <= max_len);
               };
               const fc::yield_function_t conversion_yield = [&]() { FC_CHECK_DEADLINE(deadline); };
               const fc::scoped_set_value scope( detail::variant_yield, &conversion_yield );
               return to_string( variant(v), yield );
            } catch (...) {
               return std::string("Unable to convert ") + typeid(T).name() + " to JSON";
            }
         }

         /// Characters of a list that to_limited_log_string gives before it only counts the elements left.
         static constexpr size_t max_log_list_size = 1024;

         /// The elements of `list` as to_log_string gives them, in brackets. Elements that start past max_log_list_size
         /// characters are counted instead, as in `["a","b"] and 3 more`.
         template<std::ranges::forward_range List>
         static std::string to_limited_log_string( List&& list )
         {
            std::string text = "[";
            auto item = std::ranges::begin( list );
            const auto end = std::ranges::end( list );
            for( ; item != end && text.size() < max_log_list_size; ++item ) {
               if( text.size() > 1 )
                  text += ',';
               text += to_log_string( *item, fc::time_point::maximum() );
            }
            text += ']';
            if( const auto left = std::ranges::distance( item, end ); left > 0 )
               text += fmt::format( " and {} more", left );
            return text;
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
