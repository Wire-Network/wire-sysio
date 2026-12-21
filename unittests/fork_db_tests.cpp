#include <sysio/chain/types.hpp>
#include <sysio/chain/fork_database.hpp>
#include <sysio/chain/block_handle.hpp>
#include <sysio/testing/tester.hpp>
#include <fc/bitutil.hpp>
#include <boost/test/unit_test.hpp>


namespace sysio::chain {

uint32_t nonce = 0;

inline block_id_type make_block_id(block_num_type block_num) {
   ++nonce;
   block_id_type id = fc::sha256::hash(std::to_string(block_num) + "-" + std::to_string(nonce));
   id._hash[0] &= 0xffffffff00000000;
   id._hash[0] += fc::endian_reverse_u32(block_num); // store the block num in the ID, 160 bits is plenty for the hash
   return id;
}

// Used to access privates of block_state
struct test_block_state_accessor {
   static auto make_genesis_block_state() {
      block_state_ptr root = std::make_shared<block_state>();
      block_id_type genesis_id = make_block_id(10);
      root->block_id = genesis_id;
      root->header.timestamp = block_timestamp_type{10};
      root->active_finalizer_policy = std::make_shared<finalizer_policy>(); // needed for make_block_ref
      root->active_proposer_policy = std::make_shared<proposer_policy>();   // needed for make_block_ref
      root->core = finality_core::create_core_for_genesis_block(root->block_id, root->header.timestamp);
      return root;
   }

   // use block_num > 10
   static auto make_unique_block_state(block_num_type block_num, const block_state_ptr& prev) {
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->block_id = make_block_id(block_num);
      bsp->header.timestamp.slot = prev->header.timestamp.slot + 1;
      bsp->header.previous = prev->id();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>(); // needed for make_block_ref
      bsp->active_proposer_policy = std::make_shared<proposer_policy>();   // needed for make_block_ref
      bsp->core = prev->core.next(prev->make_block_ref(), prev->core.latest_qc_claim());
      return bsp;
   }

   static void reset_valid(block_state_ptr& bsp) {
      bsp->set_valid(false);
   }

   static bool is_valid(const block_state_ptr& bsp) {
      return bsp->is_valid();
   }
};

} // namespace sysio::chain

using namespace sysio::chain;

struct generate_fork_db_state {
   generate_fork_db_state() {
      fork_db.reset_root(root);
      BOOST_TEST((fork_db.add(bsp11a, ignore_duplicate_t::no) == fork_db_add_t::appended_to_head));
      BOOST_TEST((fork_db.add(bsp11b, ignore_duplicate_t::no) == fork_db_add_t::added));
      BOOST_TEST((fork_db.add(bsp11c, ignore_duplicate_t::no) == fork_db_add_t::added));
         BOOST_TEST((fork_db.add(bsp12a, ignore_duplicate_t::no) == fork_db_add_t::appended_to_head));
            BOOST_TEST((fork_db.add(bsp13a, ignore_duplicate_t::no) == fork_db_add_t::appended_to_head));
         BOOST_TEST((fork_db.add(bsp12b, ignore_duplicate_t::no) == fork_db_add_t::added));
         BOOST_TEST((fork_db.add(bsp12bb, ignore_duplicate_t::no) == fork_db_add_t::added));
         BOOST_TEST((fork_db.add(bsp12bbb, ignore_duplicate_t::no) == fork_db_add_t::added));
         BOOST_TEST((fork_db.add(bsp12c, ignore_duplicate_t::no) == fork_db_add_t::added));
            BOOST_TEST((fork_db.add(bsp13b, ignore_duplicate_t::no) == fork_db_add_t::fork_switch));

            // no fork_switch, because id is less
            BOOST_TEST(bsp13bb->latest_qc_block_timestamp() == bsp13b->latest_qc_block_timestamp());
            BOOST_TEST(bsp13bb->timestamp() == bsp13b->timestamp());
            BOOST_TEST(bsp13bb->id() < bsp13b->id());
            BOOST_TEST((fork_db.add(bsp13bb, ignore_duplicate_t::no) == fork_db_add_t::added));

            // fork_switch by id, everything else is the same
            BOOST_TEST(bsp13bbb->latest_qc_block_timestamp() == bsp13b->latest_qc_block_timestamp());
            BOOST_TEST(bsp13bbb->timestamp() == bsp13b->timestamp());
            BOOST_TEST(bsp13bbb->id() > bsp13b->id());
            BOOST_TEST((fork_db.add(bsp13bbb, ignore_duplicate_t::no) == fork_db_add_t::fork_switch));

               BOOST_TEST((fork_db.add(bsp14b, ignore_duplicate_t::no) == fork_db_add_t::fork_switch));
            BOOST_TEST((fork_db.add(bsp13c, ignore_duplicate_t::no) == fork_db_add_t::added));
   }

   fc::temp_directory tmpdir;
   fork_database_t fork_db{tmpdir.path() / "fork_db"};

   // Setup fork database with blocks based on a root of block 10
   // Add a number of forks in the fork database
   bool reset_nonce = [&]() { nonce = 0; return true; }();
   block_state_ptr root = test_block_state_accessor::make_genesis_block_state();
   block_state_ptr   bsp11a = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr     bsp12a = test_block_state_accessor::make_unique_block_state(12, bsp11a);
   block_state_ptr       bsp13a = test_block_state_accessor::make_unique_block_state(13, bsp12a);
   block_state_ptr   bsp11b = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr     bsp12b = test_block_state_accessor::make_unique_block_state(12, bsp11b);
   block_state_ptr       bsp13b = test_block_state_accessor::make_unique_block_state(13, bsp12b);
   block_state_ptr         bsp14b = test_block_state_accessor::make_unique_block_state(14, bsp13b);
   block_state_ptr     bsp12bb = test_block_state_accessor::make_unique_block_state(12, bsp11b);
   block_state_ptr       bsp13bb = test_block_state_accessor::make_unique_block_state(13, bsp12bb);
   block_state_ptr       bsp13bbb = test_block_state_accessor::make_unique_block_state(13, bsp12bb);
   block_state_ptr     bsp12bbb = test_block_state_accessor::make_unique_block_state(12, bsp11b);
   block_state_ptr   bsp11c = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr     bsp12c = test_block_state_accessor::make_unique_block_state(12, bsp11c);
   block_state_ptr       bsp13c = test_block_state_accessor::make_unique_block_state(13, bsp12c);

   // keep track of all those added for easy verification
   std::vector<block_state_ptr> all{bsp11a, bsp12a,  bsp13a,   bsp11b, bsp12b, bsp12bb, bsp12bbb,
                                    bsp13b, bsp13bb, bsp13bbb, bsp14b, bsp11c, bsp12c,  bsp13c};
};


BOOST_AUTO_TEST_SUITE(fork_database_tests)

BOOST_FIXTURE_TEST_CASE(add_remove_test, generate_fork_db_state) try {
   // test get_block
   for (auto& i : all) {
      BOOST_TEST(fork_db.get_block(i->id()) == i);
   }

   // test remove, should remove descendants
   fork_db.remove(bsp12b->id());
   BOOST_TEST(!fork_db.get_block(bsp12b->id()));
   BOOST_TEST(!fork_db.get_block(bsp13b->id()));
   BOOST_TEST(!fork_db.get_block(bsp14b->id()));
   BOOST_TEST((fork_db.add(bsp12b, ignore_duplicate_t::no) == fork_db_add_t::added)); // will throw if already exists
   // 13b not the best branch because 13c has higher timestamp
   BOOST_TEST((fork_db.add(bsp13b, ignore_duplicate_t::no) == fork_db_add_t::added)); // will throw if already exists
   // 14b has a higher timestamp than 13c
   BOOST_TEST((fork_db.add(bsp14b, ignore_duplicate_t::no) == fork_db_add_t::fork_switch)); // will throw if already exists
   BOOST_TEST((fork_db.add(bsp14b, ignore_duplicate_t::yes) == fork_db_add_t::duplicate));

   // test search
   BOOST_TEST(fork_db.search_on_branch( bsp13bb->id(), 11) == bsp11b);
   BOOST_TEST(fork_db.search_on_branch( bsp13bb->id(), 9) == block_state_ptr{});

   // test fetch branch
   auto branch = fork_db.fetch_branch( bsp13b->id(), 12);
   BOOST_REQUIRE(branch.size() == 2);
   BOOST_TEST(branch[0] == bsp12b);
   BOOST_TEST(branch[1] == bsp11b);
   branch = fork_db.fetch_branch( bsp13bbb->id(), 13);
   BOOST_REQUIRE(branch.size() == 3);
   BOOST_TEST(branch[0] == bsp13bbb);
   BOOST_TEST(branch[1] == bsp12bb);
   BOOST_TEST(branch[2] == bsp11b);

   // test fetch branch providing head and lib
   branch = fork_db.fetch_branch(bsp13a->id(), bsp11c->id());
   BOOST_TEST(branch.empty()); // bsp11c not on bsp13a branch
   branch = fork_db.fetch_branch(bsp13a->id(), bsp12a->id());
   BOOST_REQUIRE(branch.size() == 2);
   BOOST_TEST(branch[0] == bsp12a);
   BOOST_TEST(branch[1] == bsp11a);

   auto bsp14c = test_block_state_accessor::make_unique_block_state(14, bsp13c); // should be best branch
   BOOST_TEST((fork_db.add(bsp14c, ignore_duplicate_t::yes) == fork_db_add_t::fork_switch));

   // test fetch branch when lib is greater than head
   branch = fork_db.fetch_branch(bsp13b->id(), bsp12a->id());
   BOOST_TEST(branch.empty());
   branch = fork_db.fetch_branch(bsp13b->id(), bsp12b->id());
   BOOST_REQUIRE(branch.size() == 2);
   BOOST_TEST(branch[0] == bsp12b);
   BOOST_TEST(branch[1] == bsp11b);
} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(remove_block_num_test, generate_fork_db_state) try {
   BOOST_TEST(fork_db.size() == 14u);
   fork_db.remove(13); // remove all >= 13
   BOOST_TEST(fork_db.size() == 8u); // 6 blocks >= 13

   for (auto& i : all) {
      if (i->block_num() < 13) {
         BOOST_TEST(fork_db.get_block(i->id()) == i);
      } else {
         BOOST_TEST(!fork_db.get_block(i->id()));
      }
   }
} FC_LOG_AND_RETHROW();

// test `fork_database_t::validated_block_exists() const` member
// -------------------------------------------------------------
BOOST_FIXTURE_TEST_CASE(validated_block_exists, generate_fork_db_state) try {

   // if a block is valid in fork_db, all its ancestors are necessarily valid.
   root->set_valid(true);
   bsp11b->set_valid(true);
   bsp12b->set_valid(true);
   bsp13b->set_valid(true);
   bsp14b->set_valid(true);

   bsp13a->set_valid(false);

   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp11b->id()));

   bsp14b->set_valid(false);
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp11b->id()));

   bsp13b->set_valid(false);
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp11b->id()));

   bsp12b->set_valid(false);
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), bsp11b->id()));

   bsp11b->set_valid(false);
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(false, fork_db.validated_block_exists(bsp14b->id(), bsp11b->id()));

   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), root->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.validated_block_exists(bsp14b->id(), block_id_type{}));

} FC_LOG_AND_RETHROW();

// test `fork_database_t::is_descendant_of() const` member
// -------------------------------------------------------------
BOOST_FIXTURE_TEST_CASE(is_child_of, generate_fork_db_state) try {

   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp14b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp14b->id(), bsp13b->id()));
   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp14b->id(), bsp12b->id()));
   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp14b->id(), bsp11b->id()));

   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(bsp13b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(bsp12b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(bsp11b->id(), bsp14b->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(root->id(), bsp11a->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(root->id(), bsp12a->id()));
   BOOST_REQUIRE_EQUAL(true,  fork_db.is_descendant_of(root->id(), bsp14b->id()));

   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp12b->id(), bsp13a->id()));
   BOOST_REQUIRE_EQUAL(false,  fork_db.is_descendant_of(bsp11b->id(), bsp13a->id()));

} FC_LOG_AND_RETHROW();

// Direct test of block_handle::extends. The helper is a thin wrapper over finality_core::extends with a null-bsp
// guard; it is indirectly exercised by is_head_descendant_of_pending_lib but not pinned by its own test. This pins
// the wrapper's contract so a future change (e.g., dropping the null guard) does not slip past the integration tests.
BOOST_FIXTURE_TEST_CASE(block_handle_extends_test, generate_fork_db_state) try {
   block_handle h_bsp13a{bsp13a};

   // Self -> false. finality_core::extends requires block_num < current_block_num, so a block does not extend itself.
   BOOST_TEST(!h_bsp13a.extends(bsp13a->id()));

   // Strict ancestors on the same branch -> true.
   BOOST_TEST(h_bsp13a.extends(bsp12a->id()));
   BOOST_TEST(h_bsp13a.extends(bsp11a->id()));
   BOOST_TEST(h_bsp13a.extends(root->id()));

   // Sibling branches -> false (block_num is in tracking range but block_id differs).
   BOOST_TEST(!h_bsp13a.extends(bsp11b->id()));
   BOOST_TEST(!h_bsp13a.extends(bsp12b->id()));

   // block_num below the tracking range (< last_final_block_num) -> false. Catches a regression where extends
   // widens its lower bound: a synthetic id at block_num 9 sits below root's 10 and must never be accepted.
   BOOST_TEST(!h_bsp13a.extends(make_block_id(9)));

   // block_num at or above current_block_num on a sibling -> false. Catches a regression where extends widens
   // its upper bound: bsp13b is at block 13 (== current_block_num of bsp13a) and bsp14b is at block 14 (>),
   // both on branch b; neither must be reported as extended.
   BOOST_TEST(!h_bsp13a.extends(bsp13b->id()));
   BOOST_TEST(!h_bsp13a.extends(bsp14b->id()));

   // Default-constructed (null _bsp) -> false. Without the null guard this would crash.
   BOOST_TEST(!block_handle{}.extends(root->id()));

} FC_LOG_AND_RETHROW();

// Tests for block_handle::locks_out_branch_of()
// ----------------------------------------------
// Build two branches of equal length sharing a common root, attach blocks with
// specific QC claims (strong on a non-shared block, strong on a shared block,
// weak), and verify lockout is reported only when the strong-QC's target is
// not in the candidate head's ancestry and the head is not on the QC carrier's
// branch.
BOOST_AUTO_TEST_CASE(locks_out_branch_of_test) try {
   nonce = 0;

   // Helper that overlays a custom qc_claim on a freshly-created block_state.
   auto make_block_with_qc = [](block_num_type block_num, const block_state_ptr& prev,
                                const qc_claim_t& qc) {
      auto bsp = test_block_state_accessor::make_unique_block_state(block_num, prev);
      bsp->core = prev->core.next(prev->make_block_ref(), qc);
      return bsp;
   };

   //               root (block 10)
   //              /    \  (branches)
   //         bsp11a    bsp11b
   //           |         |
   //         bsp12a    bsp12b
   //           |
   //   { bsp13a_strong, bsp13a_weak, bsp13a_shared } (three variants of block 13 on branch A,
   //                                                  differing only in their carried qc_claim)
   //                       and
   //         bsp13b_strong (on branch B, strong QC for bsp12b)

   block_state_ptr root   = test_block_state_accessor::make_genesis_block_state();
   block_state_ptr bsp11a = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr bsp12a = test_block_state_accessor::make_unique_block_state(12, bsp11a);
   block_state_ptr bsp11b = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr bsp12b = test_block_state_accessor::make_unique_block_state(12, bsp11b);

   block_state_ptr bsp13a_strong  = make_block_with_qc(13, bsp12a, {.block_num = 12, .is_strong_qc = true});
   block_state_ptr bsp13a_weak    = make_block_with_qc(13, bsp12a, {.block_num = 12, .is_strong_qc = false});
   block_state_ptr bsp13a_shared  = make_block_with_qc(13, bsp12a, {.block_num = 10, .is_strong_qc = true});
   block_state_ptr bsp13b_strong  = make_block_with_qc(13, bsp12b, {.block_num = 12, .is_strong_qc = true});

   block_handle h13a_strong{bsp13a_strong};
   block_handle h13a_weak{bsp13a_weak};
   block_handle h13a_shared{bsp13a_shared};
   block_handle h13b_strong{bsp13b_strong};
   block_handle h12a{bsp12a};
   block_handle h12b{bsp12b};
   block_handle h11a{bsp11a};
   block_handle h11b{bsp11b};
   block_handle h_root{root};

   // Strong QC for a block on a different branch from `head` -> head locked out.
   BOOST_TEST(h13a_strong.locks_out_branch_of(h12b));
   BOOST_TEST(h13a_strong.locks_out_branch_of(h11b));
   BOOST_TEST(h13b_strong.locks_out_branch_of(h12a));
   BOOST_TEST(h13b_strong.locks_out_branch_of(h11a));

   // Strong QC for a block on the same branch as head -> not locked out.
   // h12a is the QC target itself; h11a is an ancestor of the QC target.
   BOOST_TEST(!h13a_strong.locks_out_branch_of(h12a));
   BOOST_TEST(!h13a_strong.locks_out_branch_of(h11a));

   // Strong QC for a shared ancestor (the genesis root) -> not locked out for either branch.
   BOOST_TEST(!h13a_shared.locks_out_branch_of(h12b));
   BOOST_TEST(!h13a_shared.locks_out_branch_of(h11b));
   BOOST_TEST(!h13a_shared.locks_out_branch_of(h_root));

   // Head identical to the new block -> not locked out.
   BOOST_TEST(!h13a_strong.locks_out_branch_of(h13a_strong));

   // Weak QC, even on a non-shared block -> not locked out (weak votes don't lock finalizers).
   BOOST_TEST(!h13a_weak.locks_out_branch_of(h12b));
   BOOST_TEST(!h13a_weak.locks_out_branch_of(h11b));

   // Head higher than `this`, on the same branch (head extends this) -> not locked out. The first extends check
   // (_bsp->core.extends(head_id)) returns false because head_id is past this->current_block_num, but the qc_target
   // check then catches that head extends qc_target.
   block_state_ptr bsp14a_on_strong = test_block_state_accessor::make_unique_block_state(14, bsp13a_strong);
   block_handle h14a_on_strong{bsp14a_on_strong};
   BOOST_TEST(!h13a_strong.locks_out_branch_of(h14a_on_strong));

   // Head higher than `this`, on a different branch -> still locked out (head doesn't extend qc_target).
   block_state_ptr bsp14b_on_strong = test_block_state_accessor::make_unique_block_state(14, bsp13b_strong);
   block_handle h14b_on_strong{bsp14b_on_strong};
   BOOST_TEST(h13a_strong.locks_out_branch_of(h14b_on_strong));

   // `this` is the genesis block: create_core_for_genesis_block yields latest_qc_claim().is_strong_qc == false,
   // so the strong-QC early return fires and no head is ever reported as locked out.
   BOOST_TEST(!h_root.locks_out_branch_of(h12b));

} FC_LOG_AND_RETHROW();

// Tests for is_head_descendant_of_pending_lib, exercised via its underlying
// helper: head.id() == pending_savanna_lib_id || head_bsp->core.extends(pending_savanna_lib_id).
// `set_pending_savanna_lib` is monotonic in block_num, so each case uses a fresh
// fixture whose pending_lib begins unset.

namespace {
   bool extends_or_equal(const block_state_ptr& head_bsp, const block_id_type& pending_lib_id) {
      if (head_bsp->id() == pending_lib_id) return true;
      return head_bsp->core.extends(pending_lib_id);
   }

   void check(fork_database_t& fork_db,
              const block_state_ptr& pending_lib,
              const std::vector<block_state_ptr>& heads,
              const std::vector<block_state_ptr>& expected_true) {
      fork_db.set_pending_savanna_lib(pending_lib->id(), pending_lib->timestamp());
      const auto pid = pending_lib->id();
      std::set<block_id_type> true_set;
      for (const auto& b : expected_true) true_set.insert(b->id());
      for (const auto& h : heads) {
         const bool expected = true_set.count(h->id()) > 0;
         BOOST_TEST_CONTEXT("pending_lib=#" << pending_lib->block_num() << " " << pending_lib->id().str().substr(8, 8)
                            << ", head=#" << h->block_num() << " " << h->id().str().substr(8, 8)) {
            BOOST_TEST(extends_or_equal(h, pid) == expected);
         }
      }
   }
} // anonymous

BOOST_FIXTURE_TEST_CASE(pending_lib_eq_root, generate_fork_db_state) try {
   // pending_lib at the genesis root -- every block is a descendant (or root itself)
   const std::vector<block_state_ptr> heads = {root, bsp11a, bsp12a, bsp13a, bsp11b, bsp12b, bsp13b, bsp14b,
                                                bsp11c, bsp12c, bsp13c, bsp12bb, bsp13bb, bsp13bbb, bsp12bbb};
   check(fork_db, root, heads, heads);
} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(pending_lib_at_fork_point_11a, generate_fork_db_state) try {
   // pending_lib at bsp11a -- only branch a's blocks (and bsp11a itself) extend it
   const std::vector<block_state_ptr> heads = {root, bsp11a, bsp12a, bsp13a, bsp11b, bsp12b, bsp13b, bsp14b,
                                                bsp11c, bsp12c, bsp13c, bsp12bb, bsp13bb, bsp13bbb, bsp12bbb};
   check(fork_db, bsp11a, heads, {bsp11a, bsp12a, bsp13a});
} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(pending_lib_on_branch_a, generate_fork_db_state) try {
   // pending_lib at bsp12a on branch a -- only bsp12a and bsp13a extend it
   const std::vector<block_state_ptr> heads = {root, bsp11a, bsp12a, bsp13a, bsp11b, bsp12b, bsp13b, bsp14b,
                                                bsp11c, bsp12c, bsp13c, bsp12bb, bsp13bb, bsp13bbb, bsp12bbb};
   check(fork_db, bsp12a, heads, {bsp12a, bsp13a});
} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(pending_lib_on_subbranch_bb, generate_fork_db_state) try {
   // pending_lib at bsp12bb on the bb sub-branch -- only bsp12bb, bsp13bb, bsp13bbb extend it
   const std::vector<block_state_ptr> heads = {root, bsp11a, bsp12a, bsp13a, bsp11b, bsp12b, bsp13b, bsp14b,
                                                bsp11c, bsp12c, bsp13c, bsp12bb, bsp13bb, bsp13bbb, bsp12bbb};
   check(fork_db, bsp12bb, heads, {bsp12bb, bsp13bb, bsp13bbb});
} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(pending_lib_at_deepest_14b, generate_fork_db_state) try {
   // pending_lib at bsp14b -- only bsp14b itself qualifies (nothing descends from it)
   const std::vector<block_state_ptr> heads = {root, bsp11a, bsp12a, bsp13a, bsp11b, bsp12b, bsp13b, bsp14b,
                                                bsp11c, bsp12c, bsp13c, bsp12bb, bsp13bb, bsp13bbb, bsp12bbb};
   check(fork_db, bsp14b, heads, {bsp14b});
} FC_LOG_AND_RETHROW();

// Direct controller-level test of is_head_descendant_of_pending_lib. The pending_lib_* fixture tests above verify
// the underlying logic via a local mirror across many (head, pending_lib) combinations on a synthetic fork_db;
// this one drives a real controller through repeated produce_blocks + set_savanna_lib steps to exercise each
// branch of the controller method and catch wiring bugs (wrong destructured field, swapped comparison, wrong
// fork_db accessor). set_savanna_lib is monotonic in block_num, so pending_lib only advances forward across
// stages; head is advanced via produce_blocks between stages to expose new (head, pending_lib) pairs.
BOOST_AUTO_TEST_CASE(controller_is_head_descendant_of_pending_lib_test) try {
   nonce = 0;
   // setup_policy::none keeps the test light and avoids contract setup; QCs do not form here so pending_lib does
   // not advance on its own.
   sysio::testing::tester c{sysio::testing::setup_policy::none};
   c.produce_blocks(5);

   auto& chain = *c.control;
   auto id_at = [&](uint32_t bn) {
      auto id = chain.chain_block_id_for_num(bn);
      BOOST_REQUIRE(id.has_value());
      return *id;
   };
   auto ts_at = [&](uint32_t bn) {
      auto sb = chain.fetch_block_by_number(bn);
      BOOST_REQUIRE(sb);
      return sb->timestamp;
   };

   // Stage 1 -- ancestor branch, distant: pending_lib at an early block (block 2), head several blocks ahead.
   const uint32_t early_bn = 2;
   chain.set_savanna_lib(id_at(early_bn), ts_at(early_bn));
   BOOST_REQUIRE_GT(chain.head().block_num(), early_bn);
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 2 -- ancestor branch, closer: advance head, then set pending_lib to a more recent ancestor.
   c.produce_blocks(2);
   const uint32_t closer_bn = 4;
   chain.set_savanna_lib(id_at(closer_bn), ts_at(closer_bn));
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 3 -- equality branch: pending_lib set to current head; chain_head.id() == pending_id short-circuit.
   const auto h_eq = chain.head();
   chain.set_savanna_lib(h_eq.id(), h_eq.timestamp());
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 4 -- ancestor branch, after head advances past the equality-pinned pending_lib. pending_lib stays where
   // it was (no further set_savanna_lib call); head's finality_core must still recognize the now-older lib.
   c.produce_blocks(3);
   BOOST_REQUIRE_GT(chain.head().block_num(), h_eq.block_num());
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 5 -- ancestor branch, immediate parent: pending_lib at head - 1.
   const uint32_t parent_bn = chain.head().block_num() - 1;
   chain.set_savanna_lib(id_at(parent_bn), ts_at(parent_bn));
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 6 -- equality branch at the latest head.
   const auto h_eq2 = chain.head();
   chain.set_savanna_lib(h_eq2.id(), h_eq2.timestamp());
   BOOST_TEST(chain.is_head_descendant_of_pending_lib());

   // Stage 7 -- negative branch, pending_lib past head: fabricated id at head.block_num()+1. set_savanna_lib only
   // accepts forward movement, but does not require new_lib <= head.block_num. head can neither equal nor extend
   // an id whose block_num is at or past head's current_block_num.
   const auto h_neg = chain.head();
   const block_id_type fake_above = make_block_id(h_neg.block_num() + 1);
   chain.set_savanna_lib(fake_above, h_neg.timestamp());
   BOOST_TEST(!chain.is_head_descendant_of_pending_lib());

   // Stage 8 -- negative branch, pending_lib at a block_num head has now caught up to but with a synthetic id that
   // does not match the real block at that height. extends() finds a ref at fake_above's block_num but the ids
   // differ, so the answer is still false. Distinct from stage 7 in that head's tracking range now covers the
   // pending_lib's block_num; this pins the "different id at same height" branch of finality_core::extends.
   c.produce_blocks(5);
   const uint32_t fake_bn = block_header::num_from_id(fake_above);
   BOOST_REQUIRE_GT(chain.head().block_num(), fake_bn);
   BOOST_TEST(!chain.is_head_descendant_of_pending_lib());
} FC_LOG_AND_RETHROW();

// Tests that locks_out_branch_of returns false when the QC target is in head's ancestry but is older than head's
// last_final_block_num, and therefore outside head's finality_core tracking range. Branches share an intermediate
// ancestor (not genesis), and head's branch's lib has advanced past that ancestor via a chain of strong QCs.
//
// This input is not reachable from the on_incoming_block call site: fork_db_head selects the block with the newest
// QC, so a block carrying an older QC than head's would lose fork-choice and never be passed as `this`. The test
// pins the helper's documented contract directly so future callers passing non-best heads (debugging tools,
// snapshot replay, etc.) are not surprised.
BOOST_AUTO_TEST_CASE(locks_out_branch_of_lib_advanced_past_shared_ancestor) try {
   nonce = 0;

   auto make_block_with_qc = [](block_num_type block_num, const block_state_ptr& prev,
                                const qc_claim_t& qc) {
      auto bsp = test_block_state_accessor::make_unique_block_state(block_num, prev);
      bsp->core = prev->core.next(prev->make_block_ref(), qc);
      return bsp;
   };

   //                root (block 10)
   //                  |
   //               bsp11_shared (block 11)         <-- shared ancestor; will be qc_target
   //               /            \  (branches)
   //           bsp12a            bsp12b  (carries strong QC for 11)
   //             |                  |
   //        bsp13a_shared         bsp13b  (carries strong QC for 12, lib advances to 11)
   //        (carries strong         |
   //         QC for 11)           bsp14b  (carries strong QC for 13, lib advances to 12)
   //                                       <-- head; last_final is 12 > 11
   block_state_ptr root          = test_block_state_accessor::make_genesis_block_state();
   block_state_ptr bsp11_shared  = test_block_state_accessor::make_unique_block_state(11, root);

   // Branch A: 12a, then 13a carrying a strong QC for the shared ancestor.
   block_state_ptr bsp12a        = test_block_state_accessor::make_unique_block_state(12, bsp11_shared);
   block_state_ptr bsp13a_shared = make_block_with_qc(13, bsp12a, {.block_num = 11, .is_strong_qc = true});

   // Branch B: chain of strong QCs that advances lib past the shared ancestor.
   block_state_ptr bsp12b = make_block_with_qc(12, bsp11_shared, {.block_num = 11, .is_strong_qc = true});
   block_state_ptr bsp13b = make_block_with_qc(13, bsp12b,       {.block_num = 12, .is_strong_qc = true});
   block_state_ptr bsp14b = make_block_with_qc(14, bsp13b,       {.block_num = 13, .is_strong_qc = true});

   // Sanity-check the construction: head's lib is past the shared ancestor.
   BOOST_REQUIRE_EQUAL(bsp14b->core.last_final_block_num(), 12u);
   BOOST_REQUIRE_LT(bsp11_shared->block_num(), bsp14b->core.last_final_block_num());

   // bsp14b extends bsp11_shared (B's chain is root -> bsp11_shared -> bsp12b -> bsp13b -> bsp14b),
   // but `bsp14b->core.extends(bsp11_shared->id())` returns false because bsp11_shared is below
   // bsp14b's tracking window. The helper must compensate so that head is correctly recognized as
   // sharing the QC's anchor and therefore not locked out.
   block_handle h13a_shared{bsp13a_shared};
   block_handle h14b{bsp14b};
   BOOST_TEST(!h13a_shared.locks_out_branch_of(h14b));

   // Boundary: qc.block_num exactly equals head's last_final_block_num. bsp13b's lib is the shared ancestor
   // (block 11) itself, and bsp13a_shared carries a strong QC for that same block 11. The strict
   // `qc.block_num < head.last_final` guard does NOT fire here (11 < 11 is false); the not-locked-out result
   // must instead come from head.extends(qc_target) -- per Savanna safety, the block at head's last_final
   // height is head's own final block, so head's core reference at 11 equals the shared qc_target.
   block_handle h13b{bsp13b};
   BOOST_REQUIRE_EQUAL(bsp13b->core.last_final_block_num(), 11u);
   BOOST_TEST(!h13a_shared.locks_out_branch_of(h13b));

} FC_LOG_AND_RETHROW();


// fetch_branch(pending LIB, b) answers from the pending LIB's branch, which the fork database keeps instead of walking
// from the pending LIB (log_irreversible asks after each block applied). These check it against that walk, for every
// block, as the pending LIB advances or moves to another branch, the root advances, and blocks are removed.

namespace {
   /// What fetch_branch(h, b) returned when it always walked: walking from `h` toward the root, `b` and every block
   /// after it, if the walk reaches `b`; nothing otherwise.
   std::vector<block_id_type> walked_branch(const fork_database_t& fork_db, const block_id_type& h,
                                            const block_id_type& b) {
      std::vector<block_id_type> result;
      bool found = false;
      for (block_state_ptr s = fork_db.get_block(h); s; s = fork_db.get_block(s->previous())) {
         found = found || s->id() == b;
         if (found)
            result.push_back(s->id());
      }
      return result;
   }

   std::vector<block_id_type> ids_of(const fork_database_t::branch_t& branch) {
      std::vector<block_id_type> ids;
      for (const auto& bsp : branch)
         ids.push_back(bsp->id());
      return ids;
   }

   /// Checks fetch_branch(pending LIB, b) against the walk for each of `blocks`.
   void check_branches_from_pending_lib(const fork_database_t& fork_db, const std::vector<block_state_ptr>& blocks) {
      const block_id_type lib = fork_db.pending_savanna_lib().first;
      for (const auto& b : blocks) {
         BOOST_TEST_CONTEXT("pending lib #" << block_header::num_from_id(lib) << ", b #" << b->block_num()) {
            BOOST_TEST((ids_of(fork_db.fetch_branch(lib, b->id())) == walked_branch(fork_db, lib, b->id())));
         }
      }
   }

   /// `count` blocks, each building on the one before, the first on `prev`, numbered on from the number in prev's id.
   std::vector<block_state_ptr> make_chain(const block_state_ptr& prev, size_t count) {
      std::vector<block_state_ptr> chain;
      block_state_ptr last = prev;
      for (size_t i = 0; i < count; ++i) {
         // numbered from the id: the fixture root's block_num() is 1 though its id says 10
         last = test_block_state_accessor::make_unique_block_state(block_header::num_from_id(last->id()) + 1, last);
         last->set_valid(true); // so the root may advance to it
         chain.push_back(last);
      }
      return chain;
   }

   void add_all(fork_database_t& fork_db, const std::vector<block_state_ptr>& blocks) {
      for (const auto& bsp : blocks)
         fork_db.add(bsp, ignore_duplicate_t::no);
   }
} // anonymous

/// With the pending LIB at each block of the forked fixture in turn, fetch_branch(pending LIB, b) matches the walk for
/// every block and the root: the blocks on the pending LIB's branch give their branch down to the root, the others,
/// and the root, nothing.
BOOST_AUTO_TEST_CASE(fetch_branch_from_pending_lib_matches_walk) try {
   for (size_t i = 0; i < generate_fork_db_state{}.all.size(); ++i) {
      generate_fork_db_state s;
      const block_state_ptr& lib = s.all[i];
      s.fork_db.set_pending_savanna_lib(lib->id(), lib->timestamp());
      std::vector<block_state_ptr> blocks = s.all;
      blocks.push_back(s.root);
      check_branches_from_pending_lib(s.fork_db, blocks);
      // the fixture root's id says block 10, though its block_num() (from an empty previous) is 1
      BOOST_TEST(ids_of(s.fork_db.fetch_branch(lib->id(), lib->id())).size() ==
                 lib->block_num() - block_header::num_from_id(s.root->id()));
   }
} FC_LOG_AND_RETHROW();

/// fetch_branch(pending LIB, b) keeps matching the walk as the pending LIB advances along its branch, moves to another
/// branch, the root advances, blocks on the pending LIB's branch are removed and added back, and the root is reset.
BOOST_AUTO_TEST_CASE(fetch_branch_from_pending_lib_follows_changes) try {
   nonce = 0;
   fc::temp_directory tmpdir;
   fork_database_t fork_db{tmpdir.path() / "fork_db"};
   const block_state_ptr root = test_block_state_accessor::make_genesis_block_state(); // block 10
   const std::vector<block_state_ptr> main_chain = make_chain(root, 40);                     // blocks 11 to 50
   const std::vector<block_state_ptr> side = make_chain(main_chain[9], 35);                  // blocks 21 to 55, off 20
   auto every_block = [&]() {
      std::vector<block_state_ptr> blocks{root};
      blocks.insert(blocks.end(), main_chain.begin(), main_chain.end());
      blocks.insert(blocks.end(), side.begin(), side.end());
      return blocks;
   };
   auto set_lib = [&](const block_state_ptr& lib) {
      BOOST_REQUIRE(fork_db.set_pending_savanna_lib(lib->id(), lib->timestamp()));
   };

   fork_db.reset_root(root);
   add_all(fork_db, main_chain);
   add_all(fork_db, side);

   set_lib(main_chain[19]); // block 30: kept from the root
   check_branches_from_pending_lib(fork_db, every_block());
   set_lib(main_chain[24]); // block 35: extends the kept branch
   check_branches_from_pending_lib(fork_db, every_block());

   fork_db.advance_root(main_chain[4]->id()); // block 15, on the pending LIB's branch
   check_branches_from_pending_lib(fork_db, every_block());
   BOOST_TEST((ids_of(fork_db.fetch_branch(main_chain[24]->id(), main_chain[5]->id())) ==
               std::vector<block_id_type>{main_chain[5]->id()})); // block 16, right after the root

   set_lib(side[19]); // block 40, on the side branch: does not extend the kept branch
   check_branches_from_pending_lib(fork_db, every_block());
   set_lib(side[24]); // block 45
   check_branches_from_pending_lib(fork_db, every_block());

   fork_db.remove(side[9]->id()); // block 30 of the side branch, below the pending LIB: removes it and the LIB
   check_branches_from_pending_lib(fork_db, every_block());
   add_all(fork_db, std::vector<block_state_ptr>(side.begin() + 9, side.end()));
   check_branches_from_pending_lib(fork_db, every_block()); // the pending LIB is back: its branch is kept again
   set_lib(side[29]); // block 50: extends the kept branch
   check_branches_from_pending_lib(fork_db, every_block());

   fork_db.remove(block_num_type{48}); // removes blocks 48 and up, the pending LIB among them
   check_branches_from_pending_lib(fork_db, every_block());

   fork_db.reset_root(root);
   add_all(fork_db, main_chain);
   set_lib(main_chain[39]); // block 50
   check_branches_from_pending_lib(fork_db, every_block());
} FC_LOG_AND_RETHROW();

/// A pending LIB set before its block is in the fork database, as on open, gets its branch kept once its block is
/// added, and keeps it as the pending LIB advances. The answers match the walk throughout.
BOOST_AUTO_TEST_CASE(fetch_branch_from_pending_lib_set_before_its_block) try {
   nonce = 0;
   fc::temp_directory tmpdir;
   fork_database_t fork_db{tmpdir.path() / "fork_db"};
   const block_state_ptr root = test_block_state_accessor::make_genesis_block_state();
   const std::vector<block_state_ptr> chain = make_chain(root, 20); // blocks 11 to 30
   std::vector<block_state_ptr> blocks{root};
   blocks.insert(blocks.end(), chain.begin(), chain.end());

   fork_db.reset_root(root);
   fork_db.set_pending_savanna_lib(chain[9]->id(), chain[9]->timestamp()); // block 20, not added yet
   add_all(fork_db, chain);
   check_branches_from_pending_lib(fork_db, blocks);
   fork_db.set_pending_savanna_lib(chain[14]->id(), chain[14]->timestamp()); // block 25
   check_branches_from_pending_lib(fork_db, blocks);
} FC_LOG_AND_RETHROW();

/// A pending LIB saved with the fork database gets its branch kept again when the fork database is reopened, and keeps
/// it as the pending LIB advances. The answers match the walk throughout.
BOOST_AUTO_TEST_CASE(fetch_branch_from_pending_lib_after_reopen) try {
   nonce = 0;
   fc::temp_directory tmpdir;
   const std::filesystem::path dir = tmpdir.path() / "fork_db";
   std::filesystem::create_directories(dir); // close() writes into it but does not create it
   const block_state_ptr root = test_block_state_accessor::make_genesis_block_state();
   const std::vector<block_state_ptr> chain = make_chain(root, 20); // blocks 11 to 30
   std::vector<block_state_ptr> blocks{root};
   blocks.insert(blocks.end(), chain.begin(), chain.end());
   {
      fork_database_t fork_db{dir};
      fork_db.reset_root(root);
      add_all(fork_db, chain);
      BOOST_REQUIRE(fork_db.set_pending_savanna_lib(chain[9]->id(), chain[9]->timestamp())); // block 20
   } // saved as it is destroyed

   fork_database_t fork_db{dir};
   validator_t validator = [](block_timestamp_type, const flat_set<digest_type>&, const vector<digest_type>&) {};
   fork_db.open(validator);
   BOOST_REQUIRE_EQUAL(fork_db.size(), chain.size());
   BOOST_REQUIRE(fork_db.pending_savanna_lib().first == chain[9]->id());
   check_branches_from_pending_lib(fork_db, blocks);
   BOOST_REQUIRE(fork_db.set_pending_savanna_lib(chain[14]->id(), chain[14]->timestamp())); // block 25
   check_branches_from_pending_lib(fork_db, blocks);
} FC_LOG_AND_RETHROW();

/// A fetched branch has room for one more block, the old root log_irreversible appends when it advances the root:
/// from the pending LIB, which answers from the kept branch, and from a head past it, which walks.
BOOST_AUTO_TEST_CASE(fetched_branch_has_room_for_the_root) try {
   nonce = 0;
   fc::temp_directory tmpdir;
   fork_database_t fork_db{tmpdir.path() / "fork_db"};
   const block_state_ptr root = test_block_state_accessor::make_genesis_block_state();
   const std::vector<block_state_ptr> chain = make_chain(root, 20); // blocks 11 to 30

   fork_db.reset_root(root);
   add_all(fork_db, chain);
   // a root whose block_num() matches its id, unlike the fixture root, so the room reserved is exact
   fork_db.advance_root(chain[4]->id()); // block 15
   BOOST_REQUIRE(fork_db.set_pending_savanna_lib(chain[14]->id(), chain[14]->timestamp())); // block 25
   for (const auto& [h, b] : {std::pair{chain[14], chain[9]}, std::pair{chain[19], chain[14]}}) {
      BOOST_TEST_CONTEXT("h #" << h->block_num() << ", b #" << b->block_num()) {
         const fork_database_t::branch_t branch = fork_db.fetch_branch(h->id(), b->id());
         BOOST_REQUIRE(!branch.empty());
         BOOST_TEST(branch.capacity() > branch.size());
      }
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
