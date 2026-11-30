#pragma once

#include <fc/variant_object.hpp>

#include <cstddef>
#include <limits>
#include <string_view>

namespace fc {
   /// A caller-supplied size limit was reached while building a variant.
   struct variant_size_limit_exceeded {};

   /// Accounts for variant storage and a conservative bound on its compact JSON representation.
   class variant_size_budget {
   public:
      /// Start with the supplied byte allowance.
      explicit variant_size_budget(size_t bytes) : available(bytes) {}

      /// Charges bytes with a checked multiplier so large lengths cannot wrap the counter.
      void charge(size_t bytes, size_t copies = 1) {
         if (copies && bytes > available / copies)
            throw variant_size_limit_exceeded{};
         available -= bytes * copies;
      }

      /// Return the bytes still available.
      size_t remaining() const { return available; }

      /// Charges an object key, reserved entry storage, and JSON quotes and separators.
      void charge_key(std::string_view key) {
         charge(sizeof(std::string) + 2 * sizeof(variant_object::entry));
         charge_string(key);
      }

      /// Charges an array or object node, including its brackets.
      void charge_container() {
         charge_node();
         charge(sizeof(variants) + sizeof(variant_object) + 2);
      }

      /// Charges one complete value, walking arrays and objects without serializing them.
      void charge_value(const variant& value) {
         if (value.is_object()) {
            charge_container();
            for (const auto& entry : value.get_object()) {
               charge_key(entry.key());
               charge_value(entry.value());
            }
         } else if (value.is_array()) {
            charge_container();
            for (const auto& element : value.get_array())
               charge_value(element);
         } else {
            charge_scalar(value);
         }
      }

   private:
      /// Charges an element slot and a possible delimiter in its parent.
      void charge_node() { charge(2 * sizeof(variant) + 1); }

      /// Charges a scalar and its JSON text.
      void charge_scalar(const variant& value) {
         charge_node();
         if (value.is_string()) {
            charge_string(value.get_string());
         } else if (value.get_type() == variant::blob_type) {
            // Base64 (including padding), the source blob, and a temporary encoded string.
            constexpr size_t base64_group_bytes = 3;
            constexpr size_t base64_group_chars = 4;
            charge(sizeof(blob) + 2);
            charge(value.get_blob().data.size());
            charge(value.get_blob().data.size() / base64_group_bytes + 1, 2 * base64_group_chars);
         } else if (value.is_null() || value.is_bool()) {
            constexpr size_t literal_json_bound = 5;
            charge(literal_json_bound);
         } else if (value.is_int64() || value.is_uint64()) {
            constexpr size_t quoted_integer_json_bound = 23;
            charge(2 * quoted_integer_json_bound);
         } else if (value.get_type() == variant::double_type) {
            // The JSON writer quotes doubles in fixed notation.
            constexpr size_t sign_dot_and_quotes = 4;
            constexpr size_t fractional_digits = std::numeric_limits<double>::digits10 + 2;
            constexpr size_t double_json_bound = std::numeric_limits<double>::max_exponent10 + 1
                                               + fractional_digits + sign_dot_and_quotes;
            charge(sizeof(std::string) + 2 * double_json_bound);
         } else {
            // Wide integers hold a decimal string in the variant.
            constexpr size_t quoted_wide_integer_json_bound = 81;
            charge(sizeof(std::string) + 3 * quoted_wide_integer_json_bound);
         }
      }

      /// Allow for JSON escapes and the writer's UTF-8 cleanup of non-ASCII input.
      void charge_string(std::string_view value) {
         constexpr size_t unicode_escape_bytes = 6;
         constexpr unsigned char del = 0x7f;
         charge(sizeof(std::string) + 2);
         charge(value.size(), 2);
         for (unsigned char byte : value) {
            if (byte < ' ' || byte >= del)
               charge(unicode_escape_bytes - 1);
            else if (byte == '"' || byte == '\\')
               charge(1);
         }
      }

      size_t available;
   };
}
