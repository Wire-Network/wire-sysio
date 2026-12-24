#pragma once

#include <string>
#include "../capi/sysio/types.h"
#include "test_api_common.hpp"

namespace sysio { class transaction; }

// NOTE: including sysiolib/transaction.hpp here causes !"unresolvable": env._ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv
//       errors in api_tests/memory_tests

#define WASM_TEST_HANDLER(CLASS, METHOD) \
  if( action == WASM_TEST_ACTION(#CLASS, #METHOD) ) { \
     CLASS::METHOD(); \
     return; \
  }

#define WASM_TEST_HANDLER_EX(CLASS, METHOD) \
  if( action == WASM_TEST_ACTION(#CLASS, #METHOD) ) { \
     CLASS::METHOD(receiver, code, action); \
     return; \
  }

#define WASM_TEST_ERROR_HANDLER(CALLED_CLASS_STR, CALLED_METHOD_STR, HANDLER_CLASS, HANDLER_METHOD) \
   if( error_action == name{WASM_TEST_ACTION(CALLED_CLASS_STR, CALLED_METHOD_STR)} ) { \
   HANDLER_CLASS::HANDLER_METHOD(error_trx); \
   return; \
}

extern "C" {
    __attribute__((sysio_wasm_import))
    void set_action_return_value(const char*, size_t);

    __attribute__((sysio_wasm_import, noreturn))
    void  sysio_assert_message( const char* msg, uint32_t msg_len );

    __attribute__((sysio_wasm_import, noreturn))
    void  sysio_assert_code( uint64_t code );

    __attribute__((sysio_wasm_import))
    uint64_t  current_time();

    __attribute__((sysio_wasm_import))
    int32_t get_action( uint32_t index, char* buff, uint32_t size );

    //kv.h — replacements for legacy db_* intrinsics
    __attribute__((sysio_wasm_import))
    int32_t kv_set(uint32_t table_id, uint64_t payer, const void* key, uint32_t key_size, const void* value, uint32_t value_size, uint32_t mode);

    __attribute__((sysio_wasm_import))
    int32_t kv_get(uint32_t table_id, uint64_t code, const void* key, uint32_t key_size, uint32_t offset, void* value, uint32_t value_size);

    __attribute__((sysio_wasm_import))
    int32_t kv_erase(uint32_t table_id, const void* key, uint32_t key_size);

    __attribute__((sysio_wasm_import))
    int32_t kv_idx_store(uint32_t table_id, uint64_t payer,
                         const void* pri_key, uint32_t pri_key_size,
                         const void* sec_key, uint32_t sec_key_size);

    //privilege.h
    __attribute__((sysio_wasm_import))
    bool is_privileged( capi_name account );

    // chain.h
    __attribute__((sysio_wasm_import))
    uint32_t get_active_producers( capi_name* producers, uint32_t datalen );
}

/// The test contracts' assert: aborts with msg unless test holds. The host's assert takes no condition.
inline void sysio_assert( bool test, const char* msg ) {
   if( !test ) sysio_assert_message( msg, __builtin_strlen( msg ) );
}

static constexpr uint32_t kv_upsert = 0;

// Helper: build a 24-byte KV key from (table, scope, id) in big-endian.
// Layout: [table:8BE][scope:8BE][id:8BE]
inline void make_kv_key(uint64_t table, uint64_t scope, uint64_t id, char out[24]) {
   auto put_be = [](char* p, uint64_t v) {
      for (int i = 7; i >= 0; --i) { p[i] = static_cast<char>(v & 0xff); v >>= 8; }
   };
   put_be(out,      table);
   put_be(out + 8,  scope);
   put_be(out + 16, id);
}

struct test_types {
   static void types_size();
   static void char_to_symbol();
   static void string_to_name();
};

struct test_compiler_builtins {
   static void test_multi3();
   static void test_divti3();
   static void test_divti3_by_0();
   static void test_divti3_overflow();
   static void test_udivti3();
   static void test_udivti3_by_0();
   static void test_modti3();
   static void test_modti3_by_0();
   static void test_modti3_overflow();
   static void test_umodti3();
   static void test_umodti3_by_0();
   static void test_lshlti3();
   static void test_lshrti3();
   static void test_ashlti3();
   static void test_ashrti3();
   static void test_shift_overflow();
};

struct test_f128_builtins {
   // arithmetic
   static void test_addtf3();
   static void test_subtf3();
   static void test_multf3();
   static void test_divtf3();
   static void test_negtf2();
   // conversions: extend / truncate
   static void test_extendsftf2();
   static void test_extenddftf2();
   static void test_trunctfdf2();
   static void test_trunctfsf2();
   static void test_float_f128_roundtrip();
   // f128 -> int
   static void test_fixtfsi();
   static void test_fixtfdi();
   static void test_fixtfti();
   static void test_fixunstfsi();
   static void test_fixunstfdi();
   static void test_fixunstfti();
   // f32/f64 -> int128
   static void test_fixsfti();
   static void test_fixdfti();
   static void test_fixunssfti();
   static void test_fixunsdfti();
   // int -> f64 / f128
   static void test_floatsidf();
   static void test_floatsitf();
   static void test_floatditf();
   static void test_floatunsitf();
   static void test_floatunditf();
   static void test_floattidf();
   static void test_floatuntidf();
   static void test_int_f128_roundtrip();
   // comparisons
   static void test_eqtf2();
   static void test_netf2();
   static void test_getf2();
   static void test_gttf2();
   static void test_letf2();
   static void test_lttf2();
   static void test_cmptf2();
   static void test_unordtf2();
};

struct test_print {
   static void test_prints();
   static void test_prints_l();
   static void test_printi();
   static void test_printui();
   static void test_printi128();
   static void test_printui128();
   static void test_printn();
   static void test_printsf();
   static void test_printdf();
   static void test_printqf();
   static void test_print_simple();
   static void test_print_fmt();
};

struct test_action {
   static void read_action_normal();
   static void read_action();
   static void read_action_to_0();
   static void read_action_to_64k();
   static void test_dummy_action();
   static void require_notice(uint64_t receiver, uint64_t code, uint64_t action);
   static void require_notice_tests(uint64_t receiver, uint64_t code, uint64_t action);
   /// Notifies every account in the std::vector<name> the action data starts with. Bytes after it are ignored.
   static void require_notice_list(uint64_t receiver, uint64_t code, uint64_t action);
   static void require_auth();
   static void assert_false();
   static void assert_true();
   static void test_current_time();
   static void test_abort() __attribute__ ((noreturn)) ;
   static void test_current_receiver(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_assert_code();
   static void test_ram_billing_in_notify(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal1(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal2(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal3(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal4(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal_foo(uint64_t receiver, uint64_t code, uint64_t action);
   static void test_action_ordinal_bar(uint64_t receiver, uint64_t code, uint64_t action);
};

struct test_db {
   static void primary_i64_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void primary_i64_lowerbound(uint64_t receiver, uint64_t code, uint64_t action);
   static void primary_i64_upperbound(uint64_t receiver, uint64_t code, uint64_t action);

   static void idx64_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_lowerbound(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_upperbound(uint64_t receiver, uint64_t code, uint64_t action);

   static void test_invalid_access(uint64_t receiver, uint64_t code, uint64_t action);

   static void idx_double_nan_create_fail(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx_double_nan_modify_fail(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx_double_nan_lookup_fail(uint64_t receiver, uint64_t code, uint64_t action);

   static void misaligned_secondary_key256_tests(uint64_t, uint64_t, uint64_t);
};

struct test_multi_index {
   static void idx64_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_store_only(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_check_without_storing(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_require_find_fail(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_require_find_fail_with_msg(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_require_find_sk_fail(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_require_find_sk_fail_with_msg(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_store_only(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_check_without_storing(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_autoincrement_test(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_autoincrement_test_part1(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx128_autoincrement_test_part2(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx256_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx_double_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx_long_double_general(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pk_iterator_exceed_end(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_sk_iterator_exceed_end(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pk_iterator_exceed_begin(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_sk_iterator_exceed_begin(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_pk_ref_to_other_table(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_sk_ref_to_other_table(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_pk_end_itr_to_iterator_to(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_pk_end_itr_to_modify(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_pk_end_itr_to_erase(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_sk_end_itr_to_iterator_to(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_sk_end_itr_to_modify(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pass_sk_end_itr_to_erase(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_modify_primary_key(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_run_out_of_avl_pk(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_sk_cache_pk_lookup(uint64_t receiver, uint64_t code, uint64_t action);
   static void idx64_pk_cache_sk_lookup(uint64_t receiver, uint64_t code, uint64_t action);
};

struct test_crypto {
   static void test_recover_key();
   static void test_recover_key_partial();
   static void test_recover_key_assert_true();
   static void test_recover_key_assert_false();
   static void test_sha1();
   static void test_sha256();
   static void test_sha512();
   static void test_ripemd160();
   static void sha1_no_data();
   static void sha256_no_data();
   static void sha512_no_data();
   static void ripemd160_no_data();
   static void sha256_null();
   static void assert_sha256_false();
   static void assert_sha1_false();
   static void assert_sha512_false();
   static void assert_ripemd160_false();
   static void assert_sha256_true();
   static void assert_sha1_true();
   static void assert_sha512_true();
   static void assert_ripemd160_true();
};

struct test_transaction {
   static void test_tapos_block_num();
   static void test_tapos_block_prefix();
   static void send_action();
   static void send_action_empty();
   static void send_action_max();
   static void send_action_large();
   static void send_action_4k();
   static void send_action_512k();
   static void send_many_actions_512k();
   static void send_action_recurse();
   static void send_action_inline_fail();
   static void test_read_transaction();
   static void test_transaction_size();
   static void assert_false_error_handler(const sysio::transaction&);
};

struct test_chain {
   static void test_activeprods();
   static void test_get_ram_usage();
};

struct test_fixedpoint {
   static void create_instances();
   static void test_addition();
   static void test_subtraction();
   static void test_multiplication();
   static void test_division();
   static void test_division_by_0();
};

struct test_extended_memory {
   static void test_initial_buffer();
   static void test_page_memory();
   static void test_page_memory_exceeded();
   static void test_page_memory_negative_bytes();
};

struct test_memory {
   static void test_memory_allocs();
   static void test_memory_hunk();
   static void test_memory_hunks();
   static void test_memory_hunks_disjoint();
   static void test_memset_memcpy();
   static void test_memcpy_overlap_start();
   static void test_memcpy_overlap_end();
   static void test_memcmp();
   static void test_outofbound_0();
   static void test_outofbound_1();
   static void test_outofbound_2();
   static void test_outofbound_3();
   static void test_outofbound_4();
   static void test_outofbound_5();
   static void test_outofbound_6();
   static void test_outofbound_7();
   static void test_outofbound_8();
   static void test_outofbound_9();
   static void test_outofbound_10();
   static void test_outofbound_11();
   static void test_outofbound_12();
   static void test_outofbound_13();
};

struct test_checktime {
   static void checktime_pass();
   static void checktime_failure();
   static void checktime_no_auth_failure();
   static void checktime_sha1_failure();
   static void checktime_assert_sha1_failure();
   static void checktime_sha256_failure();
   static void checktime_assert_sha256_failure();
   static void checktime_sha512_failure();
   static void checktime_assert_sha512_failure();
   static void checktime_ripemd160_failure();
   static void checktime_assert_ripemd160_failure();

   static int i;
};

struct test_permission {
   static void check_authorization(uint64_t receiver, uint64_t code, uint64_t action);
};

struct test_datastream {
   static void test_basic();
};
