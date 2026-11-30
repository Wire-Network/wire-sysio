#pragma once

#include <atomic>
#include <fc/exception/exception.hpp>
#include <fc/variant_object.hpp>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <utility>
#include <variant>

namespace sysio::batch_operator_detail {

namespace push_action_log {
inline constexpr auto success = "batch_operator: pushed {}::{} ok";
inline constexpr auto failure = "batch_operator: push {}::{} failed: {}";
inline constexpr auto refused = "batch_operator: push {}::{} refused: {}";
} // namespace push_action_log

/// How a push's refusal is logged: as an error, or at info for an action whose refusal is an expected race with
/// chain state the relay read a poll earlier.
enum class refusal_log {
   error,
   info
};

/// Whether `error` is the contract refusing a transaction: one of its checks failed.
inline bool is_contract_refusal(const fc::exception& error) {
   return error.code() == chain::sysio_assert_message_exception::code_value ||
          error.code() == chain::sysio_assert_code_exception::code_value;
}

namespace transaction_trace_field {
inline constexpr auto action_traces = "action_traces";
inline constexpr auto inline_traces = "inline_traces";
inline constexpr auto creator_action_ordinal = "creator_action_ordinal";
} // namespace transaction_trace_field

/// The API returns nested action traces, or the flat trace when ABI conversion is unavailable.
inline bool trace_has_inline_actions(const fc::variant& processed) {
   if (!processed.is_object()) return false;
   const fc::variant_object& trace = processed.get_object();
   const fc::variant_object::iterator actions = trace.find(transaction_trace_field::action_traces);
   if (actions == trace.end() || !actions->value().is_array()) return false;
   for (const fc::variant& value : actions->value().get_array()) {
      if (!value.is_object()) continue;
      const fc::variant_object& action = value.get_object();
      const fc::variant_object::iterator children = action.find(transaction_trace_field::inline_traces);
      if (children != action.end() && children->value().is_array() && !children->value().get_array().empty())
         return true;
      const fc::variant_object::iterator creator = action.find(transaction_trace_field::creator_action_ordinal);
      if (creator != action.end() && creator->value().is_uint64() && creator->value().as_uint64() != 0)
         return true;
   }
   return false;
}

/// Owns completion notification for an asynchronous batch-operator action.
///
/// The state is intentionally shared with the completion callback so a caller
/// may time out and destroy its future without leaving the callback with a
/// dangling promise or permitting a second completion to throw.
class async_action_completion {
public:
   /// Returns the single future that waits for this action's callback.
   /// This may be called exactly once for each completion instance.
   std::future<void> get_future() { return done.get_future(); }

   /// Whether the push completed and the transaction succeeded. Read after the future is ready.
   bool succeeded() const { return success.load(std::memory_order_acquire); }

   /// Whether the push completed with the contract refusing the transaction (`is_contract_refusal`). Read after the
   /// future is ready.
   bool refused_by_contract() const { return refused.load(std::memory_order_acquire); }

   /// True only after a successful push returned a trace containing inline actions; safe after a caller timeout.
   bool has_inline_actions() const { return inline_actions.load(std::memory_order_acquire); }

   /// Invokes `on_complete` once, suppresses callback exceptions, and signals
   /// the waiter without allowing duplicate asynchronous completions to throw.
   template <typename CompletionHandler>
   bool complete(CompletionHandler&& on_complete) {
      if (completed.exchange(true, std::memory_order_acq_rel)) {
         return false;
      }

      try {
         std::forward<CompletionHandler>(on_complete)();
      } catch (...) {
         // A logging or formatting failure must not escape the relay callback.
      }

      try {
         done.set_value();
      } catch (...) {
         // The one-shot guard prevents future_error in normal operation.
      }
      return true;
   }

   /// Dispatches a push-transaction result to the matching logging handler
   /// before completing the waiter. The result is consumed synchronously, so
   /// only the handlers need ownership that survives the asynchronous callback.
   template <typename SuccessHandler, typename FailureHandler>
   bool complete_push_result(
      const chain::next_function_variant<chain_apis::read_write::push_transaction_results>& result,
      SuccessHandler&& on_success,
      FailureHandler&& on_failure) {
      // `complete` runs this before returning, so the references cannot outlive what they name.
      return complete([this, &result, &on_success, &on_failure] {
         const auto fail = [this, &on_failure](const fc::exception_ptr& error) {
            refused.store(error && is_contract_refusal(*error), std::memory_order_release);
            on_failure(error);
         };
         if (const auto* error = std::get_if<fc::exception_ptr>(&result)) {
            fail(*error);
         } else if (std::holds_alternative<chain_apis::read_write::push_transaction_results>(result)) {
            note_success(std::get<chain_apis::read_write::push_transaction_results>(result));
            on_success();
         } else {
            const auto& deferred = std::get<std::function<
               chain::t_or_exception<chain_apis::read_write::push_transaction_results>()>>(result);
            const auto deferred_result = deferred();
            if (const auto* error = std::get_if<fc::exception_ptr>(&deferred_result)) {
               fail(*error);
            } else {
               note_success(std::get<chain_apis::read_write::push_transaction_results>(deferred_result));
               on_success();
            }
         }
      });
   }

private:
   /// Publish trace progress before making a successful result visible to the waiting job.
   void note_success(const chain_apis::read_write::push_transaction_results& result) {
      inline_actions.store(trace_has_inline_actions(result.processed), std::memory_order_release);
      success.store(true, std::memory_order_release);
   }

   std::atomic<bool> completed{false};
   std::atomic<bool> success{false};
   std::atomic<bool> refused{false};
   std::atomic<bool> inline_actions{false};
   std::promise<void> done;
};

/// Creates the transaction callback while retaining its API through deferred completion. A refusal is logged at
/// `refusal`'s level.
inline chain::plugin_interface::next_function<chain_apis::read_write::push_transaction_results>
create_push_action_callback(std::shared_ptr<void> api_lifetime,
      std::shared_ptr<async_action_completion> completion,
      std::string contract,
      std::string action_name,
      refusal_log refusal = refusal_log::error) {
   return [api_lifetime = std::move(api_lifetime),
           completion = std::move(completion),
           contract = std::move(contract),
           action_name = std::move(action_name),
           refusal](const auto& result) {
      // `read_write::push_transaction` retains a raw `this` in its own callback.
      (void)api_lifetime;
      completion->complete_push_result(
         result,
         [&contract, &action_name] {
            ilog(push_action_log::success, contract, action_name);
         },
         [&contract, &action_name, refusal](const fc::exception_ptr& error) {
            if (refusal == refusal_log::info) {
               ilog(push_action_log::refused, contract, action_name, error->to_string());
            } else {
               elog(push_action_log::failure, contract, action_name, error->to_string());
            }
         });
   };
}

} // namespace sysio::batch_operator_detail
