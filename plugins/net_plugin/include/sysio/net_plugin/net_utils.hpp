#pragma once

#include <sysio/chain/block_header.hpp>
#include <sysio/chain/exceptions.hpp>
#include <boost/numeric/conversion/cast.hpp>
#include <boost/algorithm/string/trim.hpp>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v6.hpp>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <regex>
#include <vector>

namespace sysio::net_utils {

// Longest domain name is 253 characters according to wikipedia.
// Addresses include ":port" where max port is 65535, which adds 6 chars.
// Addresses may also include ":bitrate" with suffix and separators, which adds 30 chars,
// for the maximum comma-separated value that fits in a size_t expressed in decimal plus a suffix.
// We also add our own extentions of "[:trx|:blk] - xxxxxxx", which adds 14 chars, total= 273.
// Allow for future extentions as well, hence 384.
constexpr size_t max_p2p_address_length = 253 + 6 + 30;
constexpr size_t max_handshake_str_length = 384;
/// Largest TCP port number.
inline constexpr uint16_t max_port = std::numeric_limits<uint16_t>::max();
/// Address suffix for transaction-only p2p connections.
inline constexpr std::string_view trx_connection_type = "trx";
/// Address suffix for block-only p2p connections.
inline constexpr std::string_view blk_connection_type = "blk";
/// Length of a recognized p2p connection type suffix.
inline constexpr size_t connection_type_length = 3;
/// Separates the host, port, connection type and rate sections of a p2p address.
inline constexpr char address_section_separator = ':';
/// Opens the square brackets that enclose an IPv6 literal host in a p2p address.
inline constexpr char ipv6_literal_open = '[';
/// Closes the square brackets that enclose an IPv6 literal host in a p2p address.
inline constexpr char ipv6_literal_close = ']';

namespace detail {

   inline static const std::map<std::string, size_t> prefix_multipliers{
      {"",1},{"K",pow(10,3)},{"M",pow(10,6)},{"G",pow(10, 9)},{"T",pow(10, 12)},
             {"Ki",pow(2,10)},{"Mi",pow(2,20)},{"Gi",pow(2,30)},{"Ti",pow(2,40)}
   };

   inline size_t parse_connection_rate_limit( const std::string& limit_str) {
      // The number is taken with strtod rather than `istringstream >> double`. libc++ pulls a trailing hex digit into
      // its float scan and then fails the whole extraction, so `640B/s` yields 0 there while `640KB/s` yields 640 --
      // and a failed extraction writes 0, which is indistinguishable from "no limit configured". `std::from_chars`
      // would be the locale-independent choice, but libc++ still defines its floating-point overload as deleted.
      const char* const number_begin = limit_str.c_str();
      char*             number_end   = nullptr;
      const double      limit        = std::strtod(number_begin, &number_end);
      SYS_ASSERT(limit >= 0.0, chain::plugin_config_exception, "block sync rate limit must not be negative: {}", limit_str);
      size_t block_sync_rate_limit = 0;
      if( limit > 0.0 ) {
         // One whitespace-delimited token from the text after the number -- `operator>>` semantics without the stream --
         // so prose following the unit (`640KB/s - additional info`) is ignored.
         constexpr std::string_view whitespace = " \t\n\v\f\r";
         std::string_view rest{number_end};
         const auto       unit_begin = rest.find_first_not_of(whitespace);
         rest = unit_begin == std::string_view::npos ? std::string_view{} : rest.substr(unit_begin);
         const std::string units{rest.substr(0, rest.find_first_of(whitespace))};
         // A number alone is bytes per second.
         size_t multiplier = 1;
         if( units.length() > 0 ) {
            std::regex units_regex{"([KMGT]?[i]?)B/s"};
            std::smatch units_match;
            std::regex_match(units, units_match, units_regex);
            SYS_ASSERT(units_match.size() == 2, chain::plugin_config_exception, "invalid block sync rate limit specification: {}", units);
            multiplier = prefix_multipliers.at(units_match[1].str());
         }
         try {
            block_sync_rate_limit = boost::numeric_cast<size_t>(limit * multiplier);
         } catch (boost::numeric::bad_numeric_cast&) {
            SYS_THROW(chain::plugin_config_exception, "block sync rate limit specification overflowed: {}", limit_str);
         }
      }
      return block_sync_rate_limit;
   }

   /// Whether port is a decimal number no greater than max_port. The resolver keeps the low 16 bits of a larger one.
   inline bool is_port_number(std::string_view port) {
      uint32_t value = 0;
      const char* const end = port.data() + port.size();
      const std::from_chars_result result = std::from_chars(port.data(), end, value);
      return result.ec == std::errc{} && result.ptr == end && value <= max_port;
   }

   /// @return host, port, remainder. A port that is not empty is a decimal number no greater than max_port.
   inline std::tuple<std::string, std::string, std::string> split_host_port_remainder(const std::string& endpoint_input, bool should_throw) {
      using std::string;
      // host:port[:trx|:blk][:<rate>]
      if (endpoint_input.size() > max_p2p_address_length) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception, "Address specification exceeds max p2p address length" );
         return {};
      }
      string endpoint = endpoint_input;
      boost::trim(endpoint);
      if (endpoint.empty()) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception, "Address specification is empty" );
         return {};
      }
      auto colon_count = std::count(endpoint.begin(), endpoint.end(), ':');
      string::size_type end_bracket = 0;
      if (endpoint[0] == '[') {
         end_bracket = endpoint.find(']');
         if (end_bracket == string::npos) {
            SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                       "Invalid address specification {}, IPv6 no closing square bracket", endpoint);
            return {};
         }
      } else if (colon_count >= 7) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                    "Invalid address specification {}; IPv6 addresses must be enclosed in square brackets.", endpoint);
         return {};

      } else if (colon_count < 1 || colon_count > 3) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                    "Invalid address specification {}; unexpected number of colons.", endpoint);
         return {};
      }
      string::size_type colon = endpoint.find(':', end_bracket+1);
      if (colon == string::npos) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                    "Invalid address specification {}; missing port specification.", endpoint);
         return {};
      }
      if (end_bracket != 0 && end_bracket+1 != colon) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                    "Invalid address specification {}; unexpected character after ']'.", endpoint);
         return {};
      }
      string::size_type colon2 = endpoint.find(':', colon + 1);
      string host = end_bracket != 0 ? endpoint.substr( 1, end_bracket - 1 ) : endpoint.substr( 0, colon );
      string port = endpoint.substr( colon + 1, colon2 == string::npos ? string::npos : colon2 - (colon + 1));
      string remainder;
      if (colon2 == string::npos) {
         // One colon means no `:trx|:blk` and no `:<rate>` section, so whatever trails the port digits is prose --
         // net_plugin appends ` - <peer id>` when it logs an address. It is dropped rather than returned as the
         // remainder, so neither the connection type nor the rate limit can be read out of it.
         auto port_end = port.find_first_not_of("0123456789");
         if (port_end != string::npos) {
            port = port.substr(0, port_end);
         }
      } else {
         remainder = endpoint.substr( colon2 + 1 );
      }
      if (!port.empty() && !is_port_number(port)) {
         SYS_ASSERT(!should_throw, chain::plugin_config_exception,
                    "Invalid address specification {}; port must be a number no greater than {}.", endpoint, max_port);
         return {};
      }
      return {std::move(host), std::move(port), std::move(remainder)};
   }

} // namespace detail

   /**
    * Join a host and a port into the `host:port` address that `split_host_port_type` splits.
    *
    * A host holding a colon, as an IPv6 literal does, gets back the square brackets `split_host_port_type` strips, so
    * the address splits again at the port. Host names and IPv4 addresses hold no colon and are joined as they are.
    *
    * @param host host name or IP address literal, without brackets
    * @param port port
    * @return `host:port`, or `[host]:port` when host holds a colon
    */
   inline std::string join_host_port(std::string_view host, std::string_view port) {
      const bool  needs_brackets = host.find(address_section_separator) != std::string_view::npos;
      std::string address;
      if (needs_brackets)
         address += ipv6_literal_open;
      address += host;
      if (needs_brackets)
         address += ipv6_literal_close;
      address += address_section_separator;
      address += port;
      return address;
   }

   struct endpoint {
      std::string host;
      std::string port;

      /// @return the endpoint as `join_host_port` joins it
      std::string address() const { return join_host_port(host, port); }

      /// Writes the endpoint as address() returns it.
      friend std::ostream& operator<<(std::ostream& os, const endpoint& e) { return os << e.address(); }

      bool operator==(const endpoint& lhs) const = default;
      auto operator<=>(const endpoint& lhs) const = default;
   };

   /**
    * Whether a listen host binds every interface: empty, or an unspecified IP address such as `0.0.0.0` or `::`.
    * Takes the host as returned by `split_host_port_type`, which strips IPv6 brackets.
    */
   inline bool is_unspecified_host(const std::string& host) {
      if (host.empty())
         return true;
      boost::system::error_code ec;
      const auto address = boost::asio::ip::make_address(host, ec);
      return !ec && address.is_unspecified();
   }

   /// @return host, port, type. returns empty on invalid endpoint, does not throw
   inline std::tuple<std::string, std::string, std::string> split_host_port_type(const std::string& endpoint) {
      // host:port[:trx|:blk][:<rate>]   // rate is discarded
      constexpr bool should_throw = false;
      auto [host, port, remainder] = detail::split_host_port_remainder(endpoint, should_throw);
      if (host.empty() || port.empty()) return {};

      std::string type;
      if (remainder.starts_with(blk_connection_type) || remainder.starts_with(trx_connection_type)) {
         type = remainder.substr(0, connection_type_length);
      }

      return {std::move(host), std::move(port), std::move(type)};
   }

   /// Connection traffic classes requested by local configuration or a peer's advertised endpoint.
   enum class connection_type : char {
      both,
      transactions_only,
      blocks_only
   };

   /// What a received block notice calls for.
   enum class block_notice_action {
      record_peer_has_block, ///< the announced block is already held, so only record that the peer has it
      request_blocks,        ///< neither the announced block nor its parent is held, so ask for the branch
      ignore                 ///< the parent is held but the announced block is not, so there is nothing to do here
   };

   /// Classify a block notice from what the dispatcher already holds.
   ///
   /// @param have_announced_block whether the announced block is already held
   /// @param have_parent_block whether the announced block's parent is already held
   inline block_notice_action classify_block_notice(bool have_announced_block, bool have_parent_block) {
      if( have_announced_block )
         return block_notice_action::record_peer_has_block;
      return have_parent_block ? block_notice_action::ignore : block_notice_action::request_blocks;
   }

   /// Whether a notice counts as block progress on the connection it arrived on.
   ///
   /// Only an announcement of a block we already hold does. A notice for a block we are missing leaves us
   /// behind, and treating it as progress defers the handshake in check_heartbeat that recovers the block,
   /// which is the only thing that recovers it when no further block is produced.
   inline bool block_notice_marks_progress(block_notice_action action) {
      return action == block_notice_action::record_peer_has_block;
   }

   /// Resolve whether block notice and block nack should be disabled for this node.
   ///
   /// The block notice and block nack exchange trades a round trip for bandwidth: a peer that is
   /// repeatedly told "already have it" stops sending blocks and sends announcements instead. A node
   /// that produces cannot pay that round trip, because a block reaching it late can cost it its own
   /// production slot, so a configured producer exchanges full blocks by default. An explicit setting
   /// always wins over that default.
   ///
   /// @param configured value supplied for p2p-disable-block-nack, meaningful only when explicitly set
   /// @param explicitly_set whether @p configured came from configuration rather than the built-in default
   /// @param configured_producer whether this node has at least one producer configured
   /// @return true when block notice and block nack should be disabled
   inline bool resolve_disable_block_nack(bool configured, bool explicitly_set, bool configured_producer) {
      return explicitly_set ? configured : configured_producer;
   }

   /// Whether this node rejects a received block as from the future (block_header::is_from_the_future). A node that
   /// produces blocks or has finalizer keys rejects it; any other node accepts and relays it.
   ///
   /// @param producer_node whether this node has at least one producer configured
   /// @param finalizer_node whether this node has at least one finalizer key configured
   /// @param header header of the received block
   /// @param now this node's current time
   inline bool rejects_block_from_the_future(bool producer_node, bool finalizer_node,
                                             const chain::block_header& header, fc::time_point now) {
      return (producer_node || finalizer_node) && header.is_from_the_future(now);
   }

   /// Highest block number a chain can have reached at `now`, judged from its block `root_num` timestamped `root_time`:
   /// block numbers rise by at most one per slot, and up to config::allowed_clock_skew after `now` is tolerated
   /// (block_header::is_from_the_future).
   ///
   /// @param root_num number of this node's irreversible block
   /// @param root_time timestamp of that block
   /// @param now this node's current time
   inline uint64_t highest_reachable_block_num(chain::block_num_type root_num, fc::time_point root_time,
                                               fc::time_point now) {
      const int64_t elapsed_us = (now + chain::config::allowed_clock_skew - root_time).count();
      return uint64_t{root_num} + std::max<int64_t>(elapsed_us, 0) / chain::config::block_interval_us;
   }

   /// De-duplicate listen endpoints while preserving first-seen order so positionally paired
   /// p2p-server-address values remain aligned with their p2p-listen-endpoint.
   inline std::vector<std::string> dedupe_preserve_order(const std::vector<std::string>& addresses) {
      std::vector<std::string> result;
      result.reserve(addresses.size());
      std::set<std::string> seen;
      for (const auto& addr : addresses) {
         if (seen.insert(addr).second) {
            result.emplace_back(addr);
         }
      }
      return result;
   }

   /// Return the requested connection type encoded in an address, or both when the address is invalid
   /// or does not explicitly select transaction-only or block-only traffic.
   inline connection_type type_from_address(const std::string& addr) {
      const auto& [host, port, type] = split_host_port_type(addr);
      if (host.empty() || type.empty()) {
         return connection_type::both;
      }
      if (type == trx_connection_type) {
         return connection_type::transactions_only;
      }
      if (type == blk_connection_type) {
         return connection_type::blocks_only;
      }
      return connection_type::both;
   }

   /// Apply a peer's advertised type only when the local configuration has not already selected
   /// transaction-only or block-only traffic.
   inline connection_type narrow_connection_type(connection_type current, const std::string& peer_addr) {
      return current == connection_type::both ? type_from_address(peer_addr) : current;
   }

   /// @return listen address, as `join_host_port` joins it, and block sync rate limit (in bytes/sec) of address string
   /// @throws chain::plugin_config_exception on invalid address
   inline std::tuple<std::string, size_t> parse_listen_address( const std::string& address ) {
      constexpr bool should_throw = true;
      auto [host, port, remainder] = detail::split_host_port_remainder(address, should_throw);
      SYS_ASSERT(!host.empty() && !port.empty(), chain::plugin_config_exception,
                 "Invalid address specification {}; host or port missing.", address);
      std::string listen_addr = join_host_port(host, port);
      auto limit = remainder;
      auto last_colon_location = remainder.rfind(':');
      if (last_colon_location != std::string::npos) {
         limit = std::string(remainder, last_colon_location+1);
      }
      auto block_sync_rate_limit = detail::parse_connection_rate_limit(limit);

      return {std::move(listen_addr), block_sync_rate_limit};
   }

   /// Zero out bits beyond prefix_len in a 16-byte IPv6 address.
   /// For IPv4-mapped addresses (::ffff:a.b.c.d), the caller should map
   /// an IPv4 prefix to IPv6 by adding 96 (e.g., IPv4 /24 → prefix_len 120).
   inline boost::asio::ip::address_v6::bytes_type apply_prefix_mask(
         boost::asio::ip::address_v6::bytes_type addr, uint8_t prefix_len) {
      if (prefix_len > 128) prefix_len = 128;
      // zero out bits after prefix_len
      for (uint8_t i = prefix_len; i < 128; ++i) {
         addr[i / 8] &= ~(0x80 >> (i % 8));
      }
      return addr;
   }

   /// The IPv6 form peer addresses are compared in: an IPv4 address mapped to ::ffff:a.b.c.d, and no scope id, which a
   /// connection's recorded remote address does not keep.
   inline boost::asio::ip::address_v6 to_mapped_v6(const boost::asio::ip::address& address) {
      if (address.is_v4())
         return boost::asio::ip::make_address_v6(boost::asio::ip::v4_mapped, address.to_v4());
      return boost::asio::ip::address_v6{address.to_v6().to_bytes()};
   }

   /// Parse an IP address literal, IPv6 optionally in brackets, into the form of to_mapped_v6().
   /// @return the address, or nullopt when text is not an IP address literal, such as a host name
   inline std::optional<boost::asio::ip::address_v6> parse_mapped_v6(std::string_view text) {
      if (text.size() > 1 && text.front() == '[' && text.back() == ']')
         text = text.substr(1, text.size() - 2);
      boost::system::error_code ec;
      const auto address = boost::asio::ip::make_address(text, ec);
      if (ec)
         return std::nullopt;
      return to_mapped_v6(address);
   }

} // namespace sysio::net_utils

FC_REFLECT(sysio::net_utils::endpoint, (host)(port))
