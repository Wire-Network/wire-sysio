#include <fc/crypto/signing_text.hpp>
#include <fc/exception/exception.hpp>
#include <fc/variant.hpp>

#include <magic_enum/magic_enum.hpp>

#include <optional>

namespace fc::crypto {

std::string signing_text(signing_purpose purpose, const sha256& digest) {
   switch (purpose) {
      case signing_purpose::transaction: return "WIRE transaction\n" + digest.str();
      case signing_purpose::message:     return "WIRE message\n" + digest.str();
   }
   FC_THROW_EXCEPTION(fc::invalid_arg_exception, "Unknown signing purpose {}", magic_enum::enum_integer(purpose));
}

void to_variant(const signing_purpose& purpose, fc::variant& value) {
   value = std::string{magic_enum::enum_name(purpose)};
}

void from_variant(const fc::variant& value, signing_purpose& purpose) {
   std::optional<signing_purpose> parsed;
   if (value.is_string()) parsed = magic_enum::enum_cast<signing_purpose>(value.get_string());
   if (!parsed) {
      FC_THROW_EXCEPTION(fc::invalid_arg_exception, "Signing purpose must be \"transaction\" or \"message\"");
   }
   purpose = *parsed;
}

} // namespace fc::crypto
