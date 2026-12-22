#include <sysio/action.hpp>
#include <sysio/crypto.hpp>
#include <sysio/transaction.hpp>

#include "test_api.hpp"

#include <cstring>
#include <vector>

#pragma pack(push, 1)
template <uint64_t ACCOUNT, uint64_t NAME>
struct test_action_action {
   static sysio::name get_account() {
      return sysio::name{ACCOUNT};
   }

   static sysio::name get_name() {
      return sysio::name{NAME};
   }

   std::vector<char> data;

   template <typename DataStream>
   friend DataStream& operator<< ( DataStream& ds, const test_action_action& a ) {
      for ( auto c : a.data )
         ds << c;
      return ds;
   }
};


template <uint64_t ACCOUNT, uint64_t NAME>
struct test_dummy_action {
   static sysio::name get_account() {
      return sysio::name{ACCOUNT};
   }

   static sysio::name get_name() {
      return sysio::name{NAME};
   }
   char a;
   unsigned long long b;
   int32_t c;

   template <typename DataStream>
   friend DataStream& operator<< ( DataStream& ds, const test_dummy_action& da ) {
      ds << da.a;
      ds << da.b;
      ds << da.c;
      return ds;
   }

   template <typename DataStream>
   friend DataStream& operator>> ( DataStream& ds, test_dummy_action& da ) {
      ds >> da.a;
      ds >> da.b;
      ds >> da.c;
      return ds;
   }
};
#pragma pack(pop)

void copy_data( char* data, size_t data_len, std::vector<char>& data_out ) {
   for (unsigned int i=0; i < data_len; i++)
      data_out.push_back(data[i]);
}

void test_transaction::send_action() {
   using namespace sysio;
   test_dummy_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "read_action_normal" )> test_action =
      { DUMMY_ACTION_DEFAULT_A, DUMMY_ACTION_DEFAULT_B, DUMMY_ACTION_DEFAULT_C };

   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION( "test_action", "read_action_normal" )}, test_action );

   act.send();
}

void test_transaction::send_action_empty() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "assert_true" )> test_action;

   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION( "test_action", "assert_true" )}, test_action );

   act.send();
}

/**
 * cause failure with an inline action one byte past max_inline_action_size of 512K
 * the limit includes the size of the action
 */
void test_transaction::send_action_large() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "read_action" )> test_action;

   test_action.data.resize(1);
   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action temp_act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_action", "read_action")}, test_action );

   // temp_act holds 1 data byte behind a 1-byte size prefix; the resized data has a 3-byte prefix.
   constexpr size_t target = 512*1024+1;
   test_action.data.resize(target-(pack_size(temp_act)-2)-3);
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_action", "read_action")}, test_action );
   sysio_assert( pack_size(act) == target, "send_action_large action size is not 512K+1" );
   act.send();
   sysio_assert( false, "send_message_large() should've thrown an error" );
}

/**
 * send an inline action that is 4K
 */
void test_transaction::send_action_4k() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "read_action" )> test_action;
   test_action.data.resize(4*1024);

   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_action", "read_action")}, test_action );

   act.send();
}

/**
 * send an inline action of exactly 512K, the limit
 * the limit includes the size of the action
 */
void test_transaction::send_action_512k() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "read_action" )> test_action;

   test_action.data.resize(1);
   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action temp_act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_action", "read_action")}, test_action );

   // temp_act holds 1 data byte behind a 1-byte size prefix; the resized data has a 3-byte prefix.
   constexpr size_t target = 512*1024;
   test_action.data.resize(target-(pack_size(temp_act)-2)-3);

   // send at the limit
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_action", "read_action")}, test_action );

   if (pack_size(act) != target) {
      std::string err = "send_action_512k action size is: " + std::to_string(pack_size(act)) + " not 512K";
      sysio_assert(false, err.c_str());
   }

   act.send();
}

/**
 * send many inline actions that are 512K, the limit
 * the limit includes the size of the action
 */
void test_transaction::send_many_actions_512k() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_transaction", "send_action_512k" )> test_action;

   test_action.data.resize(1);
   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION("test_transaction", "send_action_512k")}, test_action );

   // 65 * 512K > wasm memory limit, which is ok because each gets their own wasm instantiation
   for (size_t i = 0; i < 65; ++i) {
      act.send();
   }
}

/**
 * cause failure due recursive loop
 */
void test_transaction::send_action_recurse() {
   using namespace sysio;
   char buffer[1024];
   sysio::read_action_data( buffer, 1024 );

   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_transaction", "send_action_recurse" )> test_action;
   copy_data( buffer, 1024, test_action.data );

   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION( "test_transaction", "send_action_recurse" )}, test_action );

   act.send();
}

/**
 * cause failure due to inline TX failure
 */
void test_transaction::send_action_inline_fail() {
   using namespace sysio;
   test_action_action<"testapi"_n.value, WASM_TEST_ACTION( "test_action", "assert_false" )> test_action;

   std::vector<permission_level> permissions = { {"testapi"_n, "active"_n} };
   action act( permissions, name{"testapi"}, name{WASM_TEST_ACTION( "test_action", "assert_false" )}, test_action );

   act.send();
}

/// The executing transaction's header, read through read_transaction.
static sysio::transaction_header read_transaction_header() {
   const uint32_t size = sysio::read_transaction( nullptr, 0 );
   std::vector<char> buf( size );
   const uint32_t read = sysio::read_transaction( buf.data(), size );
   sysio_assert( read == size, "read_transaction reported a different size" );
   return sysio::unpack<sysio::transaction_header>( buf.data(), buf.size() );
}

void test_transaction::test_tapos_block_prefix() {
   uint32_t tbp;
   sysio::read_action_data( (char*)&tbp, sizeof(tbp) );
   sysio_assert( tbp == read_transaction_header().ref_block_prefix, "tapos_block_prefix does not match" );
}

void test_transaction::test_tapos_block_num() {
   uint16_t tbn;
   sysio::read_action_data( (char*)&tbn, sizeof(tbn) );
   sysio_assert( tbn == read_transaction_header().ref_block_num, "tapos_block_num does not match" );
}

void test_transaction::test_read_transaction() {
   using namespace sysio;
   const uint32_t size = sysio::read_transaction( nullptr, 0 );
   std::vector<char> buf( size );
   const uint32_t read = sysio::read_transaction( buf.data(), size );
   sysio_assert( size == read, "read_transaction failed");
   // A short buffer receives the prefix, and the bytes copied are returned.
   char prefix[4];
   sysio_assert( sysio::read_transaction( prefix, sizeof(prefix) ) == sizeof(prefix),
                 "short read must return the bytes copied" );
   sysio_assert( std::memcmp( prefix, buf.data(), sizeof(prefix) ) == 0, "short read must copy the prefix" );
   print( sysio::sha256( buf.data(), read ) );
}

void test_transaction::test_transaction_size() {
   using namespace sysio;
   uint32_t trans_size = 0;
   sysio::read_action_data( (char*)&trans_size, sizeof(uint32_t) );
   const uint32_t size = sysio::read_transaction( nullptr, 0 );
   print( "size: ", size );
   sysio_assert( trans_size == size, "transaction size does not match" );
}

void test_transaction::assert_false_error_handler( const sysio::transaction& dtrx ) {
   sysio_assert( dtrx.actions.size() == 1, "transaction should only have one action" );
   sysio_assert( dtrx.actions[0].account == "testapi"_n, "transaction has wrong code" );
   sysio_assert( dtrx.actions[0].name.value == WASM_TEST_ACTION("test_action", "assert_false"), "transaction has wrong name" );
   sysio_assert( dtrx.actions[0].authorization.size() == 1, "action should only have one authorization" );
   sysio_assert( dtrx.actions[0].authorization[0].actor == "testapi"_n, "action's authorization has wrong actor" );
   sysio_assert( dtrx.actions[0].authorization[0].permission == "active"_n, "action's authorization has wrong permission" );
}

