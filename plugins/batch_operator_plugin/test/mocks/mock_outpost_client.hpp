#pragma once

#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <fc/exception/exception.hpp>

#include <sysio/outpost_client/outpost_client.hpp>

namespace sysio::test {

/**
 * @brief Recording/scripted implementation of outpost_client for unit tests.
 *
 * Records every virtual call (method name + args) into public vectors, and
 * lets tests script the response. Thread-safe so it can be driven from both
 * the outbound and inbound jobs simultaneously.
 */
class mock_outpost_client : public sysio::outpost_client {
public:
   struct outbound_call {
      uint32_t          epoch_index = 0;
      std::vector<char> envelope_bytes;
      fc::microseconds  deadline;
   };
   struct inbound_call {
      uint32_t         epoch_index = 0;
      fc::microseconds deadline;
   };

   mock_outpost_client(sysio::opp::types::ChainKind kind,
                       uint64_t                     id,
                       uint32_t                     cid)
      : _kind(kind), _outpost_id(id), _chain_id(cid) {}

   sysio::opp::types::ChainKind chain_kind() const override { return _kind; }
   uint64_t                     chain_code() const override { return _outpost_id; }
   uint32_t                     chain_id()   const override { return _chain_id; }
   std::vector<uint8_t>         authenticated_caller_address() const override {
      return caller_address;
   }
   std::string                  to_string()  const override {
      return std::format("{}:{}:{}",
                         _outpost_id,
                         sysio::opp::types::ChainKind_Name(_kind),
                         _chain_id);
   }

   /// Deliver response — can be set to either a scripted string or a functor
   /// that produces responses / throws per-call.
   std::function<std::string(const outbound_call&)> deliver_response =
      [](const outbound_call&) { return std::string{"mock-tx-id"}; };

   std::function<std::vector<char>(const inbound_call&)> inbound_response =
      [](const inbound_call&) { return std::vector<char>{}; };

   std::string deliver_outbound_envelope(uint32_t                 epoch_index,
                                         const std::vector<char>& envelope_bytes,
                                         fc::microseconds         deadline) override {
      outbound_call call{epoch_index, envelope_bytes, deadline};
      {
         std::lock_guard<std::mutex> lock(_mx);
         outbound_calls.push_back(call);
      }
      return deliver_response(call);
   }

   std::vector<char> read_inbound_envelope(uint32_t         epoch_index,
                                           fc::microseconds deadline) override {
      inbound_call call{epoch_index, deadline};
      {
         std::lock_guard<std::mutex> lock(_mx);
         inbound_calls.push_back(call);
      }
      return inbound_response(call);
   }

   /// read_emitted_envelope_digest response, by epoch; the default holds no record.
   std::function<std::optional<fc::sha256>(uint32_t)> emitted_digest_response =
      [](uint32_t) { return std::optional<fc::sha256>{}; };

   std::optional<fc::sha256> read_emitted_envelope_digest(uint32_t         epoch_index,
                                                          fc::microseconds deadline) override {
      {
         std::lock_guard<std::mutex> lock(_mx);
         emitted_digest_calls.push_back(inbound_call{epoch_index, deadline});
      }
      return emitted_digest_response(epoch_index);
   }

   struct crank_call {
      uint32_t         epoch_index = 0;
      fc::microseconds deadline;
   };

   /// crank_outpost response — scripted per call; the default cranks nothing.
   std::function<void(const crank_call&)> crank_response = [](const crank_call&) {};

   void crank_outpost(uint32_t epoch_index, fc::microseconds deadline) override {
      crank_call call{epoch_index, deadline};
      {
         std::lock_guard<std::mutex> lock(_mx);
         crank_calls.push_back(call);
      }
      crank_response(call);
   }

   /// read_outbound_backlog response — scripted per call; the default is an outpost that has emitted nothing and
   /// holds no backlog.
   std::function<sysio::outbound_backlog()> backlog_response = [] { return sysio::outbound_backlog{}; };

   sysio::outbound_backlog read_outbound_backlog(fc::microseconds deadline) override {
      {
         std::lock_guard<std::mutex> lock(_mx);
         backlog_calls.push_back(deadline);
      }
      return backlog_response();
   }

   /// follow_outpost response — scripted per call; the default follows nothing.
   std::function<void(fc::microseconds)> follow_response = [](fc::microseconds) {};

   void follow_outpost(fc::microseconds deadline) override {
      {
         std::lock_guard<std::mutex> lock(_mx);
         follow_deadlines.push_back(deadline);
      }
      follow_response(deadline);
   }

   std::vector<outbound_call> outbound_calls;
   std::vector<inbound_call>  inbound_calls;
   std::vector<inbound_call>  emitted_digest_calls;
   /// The deadline of every read_outbound_backlog call, in call order.
   std::vector<fc::microseconds> backlog_calls;

   std::vector<crank_call>    crank_calls;
   /// The deadline of every follow_outpost call, in order.
   std::vector<fc::microseconds> follow_deadlines;
   std::vector<uint8_t>       caller_address;

private:
   sysio::opp::types::ChainKind _kind;
   uint64_t                     _outpost_id;
   uint32_t                     _chain_id;
   mutable std::mutex           _mx;
};

} // namespace sysio::test
