#pragma once

#include <cstdint>
#include <optional>

/// Bond increments shared by CDT contracts and the native underwriting planner.
namespace sysio::bond_increment {

/// Contributions move in hundredths of a token.
inline constexpr uint8_t decimals = 2;
/// Decimal arithmetic base.
inline constexpr uint64_t decimal_base = 10;
/// Largest supported token precision.
inline constexpr uint8_t max_token_decimals = 18;

/// Increments in one whole token, whatever its precision.
inline constexpr uint32_t per_token = 100;

/// Return the increment in base units, or nullopt for unsupported token precision.
constexpr std::optional<uint64_t> for_decimals(uint8_t token_decimals) {
   if (token_decimals < decimals || token_decimals > max_token_decimals) return std::nullopt;
   uint64_t increment = 1;
   for (uint8_t d = decimals; d < token_decimals; ++d) increment *= decimal_base;
   return increment;
}
static_assert(for_decimals(2 * decimals) == per_token, "per_token is decimal_base to the power decimals");

/// Most bond rows one request holds: the bound on every scan of a request's bonds.
inline constexpr uint64_t max_bonds_per_request = 64;

/// True iff `amount` may open an underwriter's bond on a request covering `covered` with `remainder`
/// uncovered: at least `covered / max_bonds_per_request`, or the whole remainder.
constexpr bool meets_first_bond_minimum(uint64_t amount, uint64_t covered, uint64_t remainder) {
   const uint64_t minimum = covered / max_bonds_per_request + (covered % max_bonds_per_request != 0);
   return amount >= remainder || amount >= minimum;
}

} // namespace sysio::bond_increment
