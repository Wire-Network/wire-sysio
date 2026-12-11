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

// reset_pending_savanna_lib_to_head() sets the pending savanna LIB from the best head's finality core once blocks
// whose QC claims moved it have left the fork database: lower than before, to the root when the head makes nothing
// past the root final or when only the root remains, and it requires a root.
BOOST_AUTO_TEST_CASE(reset_pending_savanna_lib_to_head_test) try {
   nonce = 0;

   // A block claiming `qc` in its header, which the fork database reads, and in its finality core.
   auto make_block_with_qc = [](block_num_type block_num, const block_state_ptr& prev, const qc_claim_t& qc) {
      auto bsp = test_block_state_accessor::make_unique_block_state(block_num, prev);
      bsp->header.qc_claim = qc;
      bsp->core = prev->core.next(prev->make_block_ref(), qc);
      return bsp;
   };

   //   root (block 10) - bsp11 - bsp12 (strong QC on 11) - bsp13 (on 12) - bsp14 (on 13) - bsp15 (on 14)
   //                   \ bsp11a - bsp12a                   (no QC claims past the root)
   block_state_ptr root   = test_block_state_accessor::make_genesis_block_state();
   block_state_ptr bsp11  = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr bsp12  = make_block_with_qc(12, bsp11, {.block_num = 11, .is_strong_qc = true});
   block_state_ptr bsp13  = make_block_with_qc(13, bsp12, {.block_num = 12, .is_strong_qc = true});
   block_state_ptr bsp14  = make_block_with_qc(14, bsp13, {.block_num = 13, .is_strong_qc = true});
   block_state_ptr bsp15  = make_block_with_qc(15, bsp14, {.block_num = 14, .is_strong_qc = true});
   block_state_ptr bsp11a = test_block_state_accessor::make_unique_block_state(11, root);
   block_state_ptr bsp12a = test_block_state_accessor::make_unique_block_state(12, bsp11a);
   BOOST_REQUIRE_EQUAL(bsp15->core.last_final_block_num(), 13u);
   BOOST_REQUIRE_EQUAL(bsp13->core.last_final_block_num(), 11u);
   // the test genesis has no previous block, so its number is the one its id carries
   BOOST_REQUIRE_EQUAL(bsp12a->core.last_final_block_num(), block_header::num_from_id(root->id()));

   fc::temp_directory tmpdir;
   fork_database_t fork_db{tmpdir.path() / "fork_db"};
   BOOST_CHECK_THROW(fork_db.reset_pending_savanna_lib_to_head(), fork_database_exception); // no root

   fork_db.reset_root(root);
   for (const auto& bsp : {bsp11, bsp12, bsp13, bsp14, bsp15, bsp11a, bsp12a})
      fork_db.add(bsp, ignore_duplicate_t::no);
   BOOST_REQUIRE(fork_db.pending_savanna_lib().first == bsp13->id()); // moved by bsp15's claim

   // with nothing removed it stays where the claims moved it
   fork_db.reset_pending_savanna_lib_to_head();
   BOOST_CHECK(fork_db.pending_savanna_lib().first == bsp13->id());
   BOOST_CHECK(fork_db.pending_savanna_lib().second == bsp13->timestamp());

   // bsp14 and bsp15 leave: the new head bsp13 makes bsp11 final, lower than before
   fork_db.remove(bsp14->id());
   BOOST_REQUIRE(fork_db.head()->id() == bsp13->id());
   fork_db.reset_pending_savanna_lib_to_head();
   BOOST_CHECK(fork_db.pending_savanna_lib().first == bsp11->id());
   BOOST_CHECK(fork_db.pending_savanna_lib().second == bsp11->timestamp());

   // the strong-QC branch leaves: the new head bsp12a makes nothing past the root final
   fork_db.remove(bsp12->id());
   BOOST_REQUIRE(fork_db.head()->id() == bsp12a->id());
   fork_db.reset_pending_savanna_lib_to_head();
   BOOST_CHECK(fork_db.pending_savanna_lib().first == root->id());
   BOOST_CHECK(fork_db.pending_savanna_lib().second == root->timestamp());

   // only the root remains, with the pending savanna LIB on a block that left
   BOOST_REQUIRE(fork_db.set_pending_savanna_lib(bsp12a->id(), bsp12a->timestamp()));
   fork_db.remove(bsp11->id());
   fork_db.remove(bsp11a->id());
   BOOST_REQUIRE_EQUAL(fork_db.size(), 0u);
   fork_db.reset_pending_savanna_lib_to_head();
   BOOST_CHECK(fork_db.pending_savanna_lib().first == root->id());
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
