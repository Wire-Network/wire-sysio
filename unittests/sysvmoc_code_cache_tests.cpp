#include <sysio/chain/webassembly/sys-vm-oc/code_cache_header.hpp>

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   #include <sysio/chain/account_object.hpp>
   #include <sysio/chain/webassembly/sys-vm-oc/sys-vm-oc.hpp>
   #include <sysio/testing/tester.hpp>

   #include <fc/io/raw.hpp>
#endif

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace sysio::chain::sysvmoc;

namespace {

constexpr auto largest_byte = std::numeric_limits<uint8_t>::max();
constexpr uintptr_t descriptor_offset = 1024;
constexpr uint8_t clean_flag = 0;
constexpr uint8_t dirty_flag = 1;

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
/// Name of the code cache file in the state directory, as code_cache.cpp creates it.
constexpr std::string_view cache_file_name = "code_cache.bin";
/// Offset of the code_cache_header in the code cache file, as code_cache.cpp lays it out.
constexpr size_t cache_header_offset = 512;
/// Magic of the previous cache layout: the current magic with its trailing version digit one lower.
constexpr uint64_t previous_magic = code_cache_header::magic - (uint64_t{1} << 56);
static_assert(previous_magic != code_cache_header::magic);
static_assert(current_codegen_version > 0);
/// Codegen version of the previous cache layout.
constexpr uint8_t previous_codegen_version = current_codegen_version - 1;
/// Wait for the background compile on the first attempt; each later attempt waits twice as long.
constexpr std::chrono::milliseconds first_compile_wait{100};
/// Attempts to have the contract compiled before giving up.
constexpr uint32_t compile_attempts = 9;

/// Returns its receiver, read through a host function.
const char returns_receiver_wast[] = R"=====(
(module
 (import "env" "set_action_return_value" (func $set_action_return_value (param i32 i32)))
 (import "env" "current_receiver" (func $current_receiver (result i64)))
 (memory 1)
 (export "apply" (func $apply))
 (func $apply (param $receiver i64) (param $account i64) (param $action i64)
  (i64.store (i32.const 0) (call $current_receiver))
  (call $set_action_return_value (i32.const 0) (i32.const 8))
 )
)
)=====";

/// The bytes of a code cache file while no node has it open.
struct cache_file {
   std::filesystem::path path;
   std::vector<char>     bytes;

   void load() {
      std::ifstream in(path, std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
      BOOST_REQUIRE_GT(bytes.size(), cache_header_offset + sizeof(code_cache_header));
   }

   void store() const {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      BOOST_REQUIRE(out.good());
   }

   code_cache_header header() const {
      return read_code_cache_header({bytes.data() + cache_header_offset, sizeof(code_cache_header)});
   }

   uint64_t magic() const { return header().id; }

   void set_magic(uint64_t magic) {
      std::memcpy(bytes.data() + cache_header_offset + offsetof(code_cache_header, id), &magic, sizeof(magic));
   }

   /// The cache index the node stored when it closed.
   std::vector<code_descriptor> descriptors() const {
      const uintptr_t index = header().serialized_descriptor_index;
      if (index == 0)
         return {};
      fc::datastream<const char*> ds(bytes.data() + index, bytes.size() - index);
      unsigned count = 0;
      fc::raw::unpack(ds, count);
      std::vector<code_descriptor> result(count);
      for (code_descriptor& descriptor : result)
         fc::raw::unpack(ds, descriptor);
      return result;
   }

   /// Replaces the stored cache index with `descriptors`, which serialize to the same size.
   void set_descriptors(const std::vector<code_descriptor>& descriptors) {
      const uintptr_t index = header().serialized_descriptor_index;
      BOOST_REQUIRE_NE(index, 0u);
      fc::datastream<char*> ds(bytes.data() + index, bytes.size() - index);
      fc::raw::pack(ds, static_cast<unsigned>(descriptors.size()));
      for (const code_descriptor& descriptor : descriptors)
         fc::raw::pack(ds, descriptor);
   }
};

/// The descriptor of `code_hash` in `descriptors`, or nullptr.
const code_descriptor* find_descriptor(const std::vector<code_descriptor>& descriptors,
                                       const sysio::chain::digest_type& code_hash) {
   const auto it = std::ranges::find(descriptors, code_hash, &code_descriptor::code_hash);
   return it == descriptors.end() ? nullptr : &*it;
}
#endif

} // namespace

BOOST_AUTO_TEST_SUITE(sysvmoc_code_cache_tests)

/// Decode both flag values from unaligned storage without changing the packed native layout or bytes.
BOOST_AUTO_TEST_CASE(header_round_trip) {
   static_assert(offsetof(code_cache_header, dirty) == sizeof(uint64_t));
   static_assert(offsetof(code_cache_header, serialized_descriptor_index) == sizeof(uint64_t) + sizeof(bool));
   static_assert(sizeof(code_cache_header) == sizeof(uint64_t) + sizeof(bool) + sizeof(uintptr_t));
   for (const bool dirty : {false, true}) {
      code_cache_header original;
      original.dirty = dirty;
      original.serialized_descriptor_index = descriptor_offset;
      alignas(uint64_t) std::array<char, sizeof(original) + 1> bytes{};
      std::memcpy(bytes.data() + 1, &original, sizeof(original));
      const auto decoded = read_code_cache_header({bytes.data() + 1, sizeof(original)});
      BOOST_CHECK(decoded.id == original.id);
      BOOST_CHECK_EQUAL(decoded.dirty, dirty);
      BOOST_CHECK(decoded.serialized_descriptor_index == descriptor_offset);
      BOOST_CHECK_EQUAL(std::memcmp(&decoded, &original, sizeof(original)), 0);
   }
}

/// Reject every incomplete native header before forming a pointer to its dirty flag.
BOOST_AUTO_TEST_CASE(truncated_headers) {
   code_cache_header original;
   std::array<char, sizeof(original)> bytes{};
   std::memcpy(bytes.data(), &original, sizeof(original));
   for (size_t size = 0; size < bytes.size(); ++size)
      BOOST_CHECK_THROW(read_code_cache_header({bytes.data(), size}), fc::exception);
}

/// Accept exactly the two canonical flag bytes and reject all other byte patterns through an fc exception.
BOOST_AUTO_TEST_CASE(all_flag_representations) {
   code_cache_header original;
   std::array<char, sizeof(original)> bytes{};
   std::memcpy(bytes.data(), &original, sizeof(original));
   for (unsigned value = 0; value <= largest_byte; ++value) {
      const auto encoded = static_cast<uint8_t>(value);
      std::memcpy(bytes.data() + offsetof(code_cache_header, dirty), &encoded, sizeof(encoded));
      if (encoded == clean_flag || encoded == dirty_flag) {
         const auto decoded = read_code_cache_header(bytes);
         BOOST_CHECK_EQUAL(decoded.dirty, encoded == dirty_flag);
         BOOST_CHECK(decoded.id == original.id);
         BOOST_CHECK(decoded.serialized_descriptor_index == original.serialized_descriptor_index);
      } else {
         BOOST_CHECK_THROW(read_code_cache_header(bytes), fc::exception);
      }
   }
}

/// A code cache written with a previous codegen version or magic is not reused: its entries are dropped and the code
/// they held is compiled again.
BOOST_AUTO_TEST_CASE(previous_versions_are_recompiled) try {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   using namespace sysio::chain;
   using namespace sysio::testing;

   fc::temp_directory tempdir;
   tester chain(tempdir, [](controller::config& cfg) {
      cfg.wasm_runtime   = wasm_interface::vm_type::sys_vm;
      cfg.sysvmoc_tierup = wasm_interface::vm_oc_enable::oc_all;
   }, true);
   const name account = "cached"_n;
   chain.create_accounts({account});
   chain.set_code(account, returns_receiver_wast);
   chain.produce_block();
   const digest_type code_hash = chain.control->db().get<account_metadata_object, by_name>(account).code_hash;
   cache_file cache{chain.get_config().state_dir / cache_file_name, {}};

   uint64_t nonce = 0;
   // Runs the contract, which queues its compile unless the cache holds it
   const auto run = [&] {
      signed_transaction trx;
      trx.actions.emplace_back(vector<permission_level>{{account, sysio::chain::config::active_name}}, account,
                               "run"_n, fc::raw::pack(++nonce));
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key(account, "active"), chain.get_chain_id());
      const transaction_trace_ptr trace = chain.push_transaction(trx);
      chain.produce_block();
      BOOST_CHECK_EQUAL(fc::raw::unpack<uint64_t>(trace->action_traces.at(0).return_value), account.to_uint64_t());
   };
   // Opens the node, runs the contract and closes the node once the cache index it stores holds the contract, waiting
   // longer on each attempt for the background compile. Returns that index.
   const auto run_until_cached = [&]() -> std::vector<code_descriptor> {
      std::chrono::milliseconds wait = first_compile_wait;
      for (uint32_t attempt = 0; attempt < compile_attempts; ++attempt, wait *= 2) {
         if (!chain.is_open())
            chain.open();
         run();
         std::this_thread::sleep_for(wait);
         chain.close();
         cache.load();
         std::vector<code_descriptor> descriptors = cache.descriptors();
         if (find_descriptor(descriptors, code_hash) != nullptr)
            return descriptors;
      }
      BOOST_FAIL("the cache index does not hold the contract");
      return {};
   };
   // Checks that the cache index holds the contract, compiled with the current codegen version
   const auto check_compiled = [&](const std::vector<code_descriptor>& descriptors) {
      const code_descriptor* const compiled = find_descriptor(descriptors, code_hash);
      BOOST_REQUIRE(compiled != nullptr);
      BOOST_CHECK_EQUAL(unsigned{compiled->codegen_version}, unsigned{current_codegen_version});
   };

   std::vector<code_descriptor> descriptors = run_until_cached();
   BOOST_REQUIRE_EQUAL(cache.magic(), code_cache_header::magic);
   check_compiled(descriptors);

   // Entries of a previous codegen version
   for (code_descriptor& descriptor : descriptors)
      descriptor.codegen_version = previous_codegen_version;
   cache.set_descriptors(descriptors);
   cache.store();
   descriptors = run_until_cached();
   check_compiled(descriptors);
   for (const code_descriptor& descriptor : descriptors)
      BOOST_CHECK_EQUAL(unsigned{descriptor.codegen_version}, unsigned{current_codegen_version});

   // A file with the previous magic, holding an entry for code no account has
   const digest_type planted_hash = digest_type::hash(std::string("not deployed"));
   BOOST_REQUIRE(find_descriptor(descriptors, planted_hash) == nullptr);
   for (code_descriptor& descriptor : descriptors)
      if (descriptor.code_hash == code_hash)
         descriptor.code_hash = planted_hash;
   cache.set_descriptors(descriptors);
   cache.set_magic(previous_magic);
   cache.store();
   descriptors = run_until_cached();
   BOOST_CHECK_EQUAL(cache.magic(), code_cache_header::magic);
   BOOST_CHECK(find_descriptor(descriptors, planted_hash) == nullptr);
   check_compiled(descriptors);
#endif
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
