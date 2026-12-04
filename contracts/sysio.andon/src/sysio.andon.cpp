#include <sysio.andon/sysio.andon.hpp>
#include <sysio/print.hpp>
#include <sysio/system.hpp>
#include <type_traits>

namespace sysio {
namespace {
/// What a repeated pull or clear prints, per cord.
constexpr const char* pull_unchanged_note      = "sysio.andon::pull: the cord is already pulled; nothing changes\n";
constexpr const char* clear_unchanged_note     = "sysio.andon::clear: the cord is not pulled; nothing changes\n";
constexpr const char* pullacct_unchanged_note  =
   "sysio.andon::pullacct: the account-creation cord is already pulled; nothing changes\n";
constexpr const char* clearacct_unchanged_note =
   "sysio.andon::clearacct: the account-creation cord is not pulled; nothing changes\n";
} // namespace

template <typename Cord>
void andon::transition(bool pulled, std::string text, const char* unchanged_note) {
   require_auth(get_self());
   using row_t = typename Cord::value_type;
   Cord cord(get_self());
   row_t row = cord.get_or_default(row_t{});
   if (row.pulled == pulled) {
      print(unchanged_note);
      return;
   }
   text.resize(std::min(text.size(), size_t{MAX_TEXT_BYTES}));
   if constexpr (std::is_same_v<row_t, account_cord_state>) {
      if (!pulled) ++row.clears;
   }
   row.pulled = pulled;
   row.when   = current_time_point();
   row.reason = std::move(text);
   cord.set(row, SYSTEM_ACCOUNT);
}

void andon::pull(std::string reason) { transition<cord_t>(true, std::move(reason), pull_unchanged_note); }

void andon::clear(std::string note) { transition<cord_t>(false, std::move(note), clear_unchanged_note); }

void andon::pullacct(std::string reason) {
   transition<account_cord_t>(true, std::move(reason), pullacct_unchanged_note);
}

void andon::clearacct(std::string note) {
   transition<account_cord_t>(false, std::move(note), clearacct_unchanged_note);
}
} // namespace sysio
