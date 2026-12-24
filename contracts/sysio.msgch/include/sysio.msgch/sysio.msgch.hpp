#pragma once

#include <sysio/sysio.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/asset.hpp>
#include <sysio/crypto.hpp>
#include <sysio/system.hpp>
#include <sysio/opp/types/types.pb.hpp>
#include <sysio/slug_name.hpp>
#include <sysio.opp.common/opp_table_types.hpp>
#include <sysio.opp.common/opp_keys.hpp>
#include <magic_enum/magic_enum.hpp>

#include <optional>

namespace sysio {


   class [[sysio::contract("sysio.msgch")]] msgch : public contract {
   public:
      using contract::contract;

      // -----------------------------------------------------------------------
      //  Envelope sizing
      // -----------------------------------------------------------------------

      /// Hard cap on an encoded envelope in both directions, mirroring the Solana
      /// (`opp_outpost::MAX_ENVELOPE_BYTES`) and Ethereum (`OPP.MAX_ENVELOPE_BYTES`) caps. Ethereum is
      /// the binding constraint: delivering a near-64-KiB envelope to `OPPInbound.epochIn` exceeds the
      /// EIP-7825 per-transaction gas cap. Inbound, `deliver` rejects anything larger.
      static constexpr size_t MAX_ENVELOPE_BYTES = 32'768;

      /// Per-attestation framing `buildenv` budgets for (tags, length prefixes, type and data-size
      /// fields). Over-counts the real encoding by a few bytes.
      static constexpr size_t ATTESTATION_OVERHEAD_BYTES = 24;

      /// Envelope and message header `buildenv` budgets for, with margin for length prefixes.
      /// Over-counts the real encoding.
      static constexpr size_t ENVELOPE_BASELINE_BYTES = 512;

      /// Largest attestation `data` an otherwise empty envelope can carry. `queueout` rejects anything
      /// larger, so every READY row can ship.
      static constexpr size_t MAX_ATTESTATION_DATA_BYTES =
         MAX_ENVELOPE_BYTES - ENVELOPE_BASELINE_BYTES - ATTESTATION_OVERHEAD_BYTES;

      /// Most attestations one envelope carries, so the rows `buildenv` reads and erases per outpost
      /// per epoch stay fixed whatever their sizes. Neither outpost needs it: both resume dispatch
      /// across calls.
      static constexpr size_t MAX_ENVELOPE_ATTESTATIONS = 64;

      // -----------------------------------------------------------------------
      //  Outbound queue
      // -----------------------------------------------------------------------

      /// Most general-lane attestations an outpost's READY queue holds. `queueout` refuses another
      /// until `buildenv` ships some, so the producer's transaction fails instead of the queue growing
      /// without bound. Schedule-lane rows are exempt: `sysio.epoch` queues them inside `advance`.
      static constexpr uint32_t MAX_QUEUED_ATTESTATIONS = 512;

      /// Revised non-cancel conversion snapshots leave 10% capacity for ordinary traffic.
      static constexpr uint32_t CONVERSION_UPDATE_HEADROOM_PERCENT = 10;
      static constexpr uint32_t MAX_QUEUED_CONVERSION_UPDATES =
         MAX_QUEUED_ATTESTATIONS * (100 - CONVERSION_UPDATE_HEADROOM_PERCENT) / 100;


      /// Lane of an outbound attestation. `buildenv` ships the schedule lane first, so a backlog never
      /// delays the rosters an outpost needs to admit the next epoch's deliveries.
      enum class queue_lane : uint8_t {
         schedule = 0, ///< OPERATORS and BATCH_OPERATOR_GROUPS
         general  = 1, ///< every other type, in `queueout` order
      };

      /// The lane `type` queues in.
      static constexpr queue_lane lane_of(opp::types::AttestationType type) {
         return type == opp::types::ATTESTATION_TYPE_OPERATORS ||
                      type == opp::types::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS
                   ? queue_lane::schedule
                   : queue_lane::general;
      }

      /// Envelope bytes reserved for one epoch's schedule-lane rows, counted as `buildenv` estimates them
      /// (`data` plus ATTESTATION_OVERHEAD_BYTES each). One group's OPERATORS and BATCH_OPERATOR_GROUPS come
      /// to about 0.9 KB at seven members. The reserve matches Solana's OPERATORS payload cap and holds a
      /// general-lane row to MAX_GENERAL_ATTESTATION_DATA_BYTES (7,656 bytes).
      static constexpr size_t SCHEDULE_LANE_BYTES = 24 * 1024;

      /// Largest general-lane `data` that fits beside a full schedule lane, which every envelope carries
      /// first. `queueout` rejects anything larger, so no general row can stall the rows behind it.
      static constexpr size_t MAX_GENERAL_ATTESTATION_DATA_BYTES =
         MAX_ENVELOPE_BYTES - ENVELOPE_BASELINE_BYTES - SCHEDULE_LANE_BYTES - ATTESTATION_OVERHEAD_BYTES;

      /// `byqueue` key: outpost, then status, then lane. Rows with equal keys sort by id, so each lane
      /// is FIFO. 128 bits keep the full slug range of `chain_code` (see `opp::outpost_epoch_key`).
      static constexpr uint128_t queue_key(uint64_t chain_code, opp::types::AttestationStatus status,
                                           queue_lane lane) {
         return (static_cast<uint128_t>(chain_code) << 16) |
                (static_cast<uint128_t>(magic_enum::enum_integer(status)) << 8) |
                static_cast<uint128_t>(magic_enum::enum_integer(lane));
      }

      // -----------------------------------------------------------------------
      //  Actions
      // -----------------------------------------------------------------------

      /// Network bootstrap: run the genesis advance of every active outpost chain. Refused once the
      /// network genesis has happened, and when any active outpost has no epoch config or no seated
      /// schedule window (`sysio.epoch::schbatchgps`). Auth: sysio.msgch.
      [[sysio::action]]
      void bootstrap();

      /// Run the genesis advance of outpost `chain_code`, activated after the network genesis, so it
      /// starts its own epoch 1. Refused before the network genesis (use `bootstrap`), for a chain that
      /// is not an active outpost, and once the chain's epoch has started. Auth: sysio.msgch.
      [[sysio::action]]
      void bootchain(uint64_t chain_code);

      /// Batch operator delivers inbound OPP data for a specific outpost.
      /// Computes sha256 checksum trustlessly, stores in envelopes table,
      /// then calls evalcons inline to check consensus.
      ///
      /// `chain_code` is the originating chain's slug_name value (the underlying
      /// `uint64` of `sysio::slug_name`). The depot looks the row up directly
      /// on `sysio.chains::chains` keyed by `code.value == chain_code`; the
      /// numeric value IS the slug_name, and `sysio.epoch::advance` uses the
      /// same convention when queueing `queueout` / `buildenv` for its outpost.
      /// The envelope must be for the chain's current epoch, from a member of
      /// the chain's active group. Refused until the chain's genesis advance has
      /// opened its epoch 1, and, once the epoch has reached consensus, unless it
      /// is byte-identical to the accepted envelope. An envelope with a non-empty
      /// `envelope_hash` is refused.
      ///
      /// A late delivery, for the chain's previous epoch, is admitted only from a
      /// member of the group that served it (`sysio.epoch` `previous_group`),
      /// only within the chain's late-delivery window (`epochcfg.late_window_sec`
      /// from the current epoch's start), and only byte-identical to that epoch's
      /// accepted envelope (`winner_of`). It is stored without its bytes and never
      /// runs `evalcons`; the previous epoch's books record it as delivered when
      /// they close, and a member refused one records a miss. None is taken once
      /// they have closed. Any older epoch is refused.
      [[sysio::action]]
      void deliver(name batch_op_name, uint64_t chain_code, std::vector<char> data);

      /// Evaluate consensus on inbound envelopes for an outpost's current epoch.
      /// Called inline from deliver and chkcons. The first strict majority of the
      /// seats of the chain's group on duty (`count * 2 > seats`), counting only the
      /// deliveries of members eligible to deliver (ACTIVE and not EVICTED from the
      /// chain), decides the epoch, at any time: a slashed, evicted or inactive
      /// member keeps its seat, so it never lowers the number needed. It unpacks the
      /// envelope, stores messages + attestations, records per-outpost consensus,
      /// and slashes through `sysio.chalg::slashop` every operator whose delivery
      /// for the epoch differs from the winner. Without one, with at least two
      /// delivered versions, a `sysio.chalg` dispute opens once no version can still
      /// reach a majority with the eligible members still silent. A split that a
      /// silent member can still decide waits for its delivery, or for governance.
      ///
      /// `chain_code` is the originating chain's slug_name value
      /// (see `deliver` for the convention). No effect before the chain's
      /// genesis advance, for an epoch that is not the chain's current one, nor
      /// for an epoch that already reached consensus. An epoch with a dispute is
      /// never decided here: while it is open, every version an eligible member has
      /// delivered that is not yet a candidate joins it (`sysio.chalg::addcands`).
      /// An unsupported inbound type pins the majority winner in `inpending` and leaves dispatch
      /// incomplete. `chkcons` retries that exact envelope after an upgrade, even if its original
      /// quorum loses eligibility. No attestation effects or accepted chain tips commit meanwhile.
      /// Once an epoch is decided, `deliver` records a later delivery of the accepted
      /// bytes as delivered and refuses a differing one, in that epoch and, as a
      /// late delivery, in the next.
      [[sysio::action]]
      void evalcons(uint64_t chain_code, uint32_t epoch_index);

      /// Permissionless crank for outpost `chain_code`'s current epoch. Once the previous epoch's
      /// late-delivery window has passed with its books still open, it closes them
      /// (`sysio.epoch::closebooks`), so an idle or disputed current epoch holds none of that epoch's duty
      /// back. An undecided epoch is re-tallied (`evalcons` inline, at any time), since its eligible
      /// members can change with no new delivery; with a dispute open, the re-tally only adds candidates.
      /// A decided epoch, unless a dispute is open on it, advances once the chain is due (`sysio.epoch`
      /// `advance_due`: it has traffic, its minimum duration has passed since its epoch start, and its traffic
      /// wait since that traffic began); an idle chain stays in its decided epoch. No effect before the chain's
      /// genesis advance, which only `bootstrap` / `bootchain` run.
      [[sysio::action]]
      void chkcons(uint64_t chain_code);

      /// Batch operator `batch_op` reports outpost `chain_code`'s outbound backlog in the chain's current epoch
      /// `epoch_index`: `pending_count` messages queued on the outpost, pending since `oldest_pending_ms`
      /// (milliseconds since the Unix epoch; zero, or a time later than now, counts as now). Ethereum reports its
      /// oldest queued message; Solana does not date its backlog and reports zero. The epoch must be decided: its
      /// accepted envelope proves the outpost emitted it, so no message that left in that emit counts as a backlog.
      ///
      /// The report replaces the operator's `qreports` row for the chain, erases the chain's rows of earlier epochs
      /// and runs the tally of each group the reporter sits in: the chain's group on duty, and the group announced to
      /// take duty next (`sysio.epoch`'s `next_group`, which may share members with the group on duty; a shared
      /// member's report counts toward both), which can report for a group on duty left without a majority of
      /// eligible reporters. Once a group's eligible members as
      /// many as a strict majority of its seats (the majority `evalcons` needs) have reported in the current epoch, it
      /// records the chain's traffic since the majority-th earliest of their times (`sysio.epoch::notetraffic`, the
      /// earliest of the groups' when both have a majority), so a minority neither makes the chain due nor moves its
      /// traffic earlier than the other members report. A group's majority counts only its own members' reports.
      ///
      /// Auth: `batch_op`, a member of the chain's group on duty or its announced group, ACTIVE in sysio.opreg and a
      /// member of the chain that is not EVICTED. Refused for a chain that is not an active outpost or has not run its
      /// genesis advance, for any other epoch, for an undecided epoch (a disputed one included), and with a zero
      /// `pending_count`. A paused chain records the traffic but does not advance until it resumes.
      [[sysio::action]]
      void reportqueue(name batch_op, uint64_t chain_code, uint32_t epoch_index, uint32_t pending_count,
                       uint64_t oldest_pending_ms);

      /// Dispatch the winning envelope of a resolved OPP dispute. Called inline by
      /// `sysio.chalg::chkdispute` once the Tier-1 vote selects a canonical checksum. Locates the
      /// winning envelope's raw bytes among this (outpost, epoch)'s deliveries and runs the shared
      /// consensus path (store + dispatch attestations, audit log, record the winner on `outpcons`,
      /// slash every operator whose delivery differs from the winner, one delivered after the
      /// dispute opened included), then records the chain's traffic at the resolution
      /// (`sysio.epoch::notetraffic`), so the chain becomes due and advances to its next group.
      [[sysio::action]]
      void resolvedisp(uint64_t chain_code, uint32_t epoch_index, checksum256 winning_checksum);

      /// Queue an outbound attestation for an outpost.
      /// Writes to the attestations table with status READY. Rejects `data` larger than
      /// MAX_ATTESTATION_DATA_BYTES (MAX_GENERAL_ATTESTATION_DATA_BYTES for a general-lane row), so every
      /// READY row ships, and a general-lane row once the outpost already holds MAX_QUEUED_ATTESTATIONS
      /// of them. A general-lane row that finds the outpost's queue empty notifies sysio.epoch, which records
      /// the chain's traffic at now (`sysio.epoch::onqueueout`).
      ///
      /// `chain_code` is the destination outpost's chain slug_name value
      /// (uint64). Called by sibling system contracts that need to send
      /// targeted depot → outpost envelopes:
      ///   * `sysio.epoch::advance` — `OPERATORS`, `BATCH_OPERATOR_GROUPS`
      ///     to the outpost whose epoch closed.
      ///   * `sysio.synd::desyndicate` / `desyndorder` — `DESYNDICATE_LIQ` releases
      ///     from the destination's syndicated LIQ custody.
      ///   * `sysio.swap::emitconv` — `AUTO_CONVERT_LIQ` carries an authorized conversion snapshot.
      ///
      /// Non-cancel AUTO_CONVERT_LIQ revisions above zero retain CONVERSION_UPDATE_HEADROOM_PERCENT
      /// of general capacity; initial revision-zero requests and cancellations use ordinary admission.
      /// AUTO_CONVERT_LIQ requires an inline sysio.swap sender and its active authorization.
      /// Other types require authorization from sysio.epoch, sysio.opreg, sysio.synd or msgch itself.
      /// Each producer sends under its own {self, active} authority. The gate is required because a forged
      /// READY attestation rides out inside the next group-signed outbound
      /// envelope, which the outpost authenticates by the group signature —
      /// not per-attestation origin — so an ungated queueout would let any
      /// account inject depot-authorised outbound commands.
      [[sysio::action]]
      void queueout(uint64_t chain_code,
                    opp::types::AttestationType attest_type,
                    std::vector<char> data);

      /// Build outbound envelope from READY attestations for an outpost, stamped with the outpost's
      /// own current epoch index.
      /// Walks only this outpost's READY rows, schedule lane first, and stops at MAX_ENVELOPE_BYTES or
      /// MAX_ENVELOPE_ATTESTATIONS, so its cost does not grow with the backlog. Packs the rows into an
      /// OPP Envelope, stores it in outenvelopes and erases them. With nothing READY the envelope carries
      /// no attestations: an outpost takes the depot's epochs in sequence.
      /// Stamps the envelope's route endpoints (start = WIRE, end = the
      /// destination's `sysio.chains` `{kind, external_chain_id}`) so the
      /// receiving outpost can reject an envelope a misconfigured relay
      /// delivered to the wrong same-kind chain.
      /// When the envelope carries DESYNDICATE_LIQ attestations, sends one inline
      /// `sysio.synd::retsent` with the envelope's epoch and their request ids. When general-lane rows
      /// stay READY after the build, records traffic for the chain since the oldest of them became ready
      /// (`sysio.epoch::notetraffic`).
      [[sysio::action]]
      void buildenv(uint64_t chain_code);

      // -----------------------------------------------------------------------
      //  Tables
      // -----------------------------------------------------------------------

      /// Auto-incrementing primary key shared by id-keyed msgch tables.
      struct id_key {
         uint64_t id;
         uint64_t primary_key() const { return id; }
         SYSLIB_SERIALIZE(id_key, (id))
      };

      /// Inbound envelope delivery — one row per batch-op per outpost per epoch.
      /// Consensus is evaluated by comparing checksums across operators.
      ///
      /// Working state, not an audit trail (that is `envlog`). `deliver` prunes rows older than the
      /// current and previous epoch (`INBOUND_ENVELOPE_RETENTION_EPOCHS` in `src/sysio.msgch.cpp`).
      /// Consensus reads the current epoch's rows; `sysio.epoch` reads the previous epoch's, late
      /// deliveries included, when it closes that epoch's books (`closebooks`, or the advance after it).
      struct [[sysio::table("envelopes")]] envelope_entry {
         uint64_t                  id;
         uint64_t                  chain_code;
         uint32_t                  epoch_index;
         name                      batch_op_name;
         opp::types::ChainKind     chain_kind;
         checksum256               checksum;        ///< sha256 of the delivered bytes
         /// The delivered bytes. Cleared on the rows present when the epoch's winner is accepted and
         /// never stored for a later delivery of it, in the epoch or the next; the retention prune
         /// bounds any others.
         std::vector<char>         raw_data;
         time_point                received_at{};

         uint128_t by_outpost_epoch() const {
            return opp::outpost_epoch_key(chain_code, epoch_index);
         }

         SYSLIB_SERIALIZE(envelope_entry,
            (id)(chain_code)(epoch_index)(batch_op_name)(chain_kind)
            (checksum)(raw_data)(received_at))
      };

      using envelopes_t = sysio::kv::table<"envelopes"_n, id_key, envelope_entry,
         sysio::kv::index<"byoutepoch"_n,
            sysio::const_mem_fun<envelope_entry, uint128_t, &envelope_entry::by_outpost_epoch>>
      >;

      /// Individual message extracted from a consensus-verified envelope.
      struct [[sysio::table("messages")]] message_entry {
         uint64_t                        id;
         uint64_t                        chain_code;
         uint32_t                        epoch_index;
         checksum256                     message_id;
         checksum256                     previous_message_id;
         opp::types::MessageDirection    direction;
         opp::types::MessageStatus       status;
         std::vector<char>               raw_payload;
         time_point                      received_at{};
         time_point                      processed_at{};

         uint64_t    by_status() const { return static_cast<uint64_t>(status); }
         uint64_t    by_epoch()  const { return epoch_index; }
         checksum256 by_msg_id() const { return message_id; }

         SYSLIB_SERIALIZE(message_entry,
            (id)(chain_code)(epoch_index)(message_id)(previous_message_id)
            (direction)(status)(raw_payload)(received_at)(processed_at))
      };

      using messages_t = sysio::kv::table<"messages"_n, id_key, message_entry,
         sysio::kv::index<"bystatus"_n,
            sysio::const_mem_fun<message_entry, uint64_t, &message_entry::by_status>>,
         sysio::kv::index<"byepoch"_n,
            sysio::const_mem_fun<message_entry, uint64_t, &message_entry::by_epoch>>,
         sysio::kv::index<"bymsgid"_n,
            sysio::const_mem_fun<message_entry, checksum256, &message_entry::by_msg_id>>
      >;

      /// Attestation extracted from a consensus-verified message, or
      /// queued outbound attestation awaiting envelope packing.
      struct [[sysio::table("attestations")]] attestation_entry {
         uint64_t                        id;
         uint64_t                        chain_code;
         uint32_t                        epoch_index;
         opp::types::AttestationType     type;
         opp::types::AttestationStatus   status;
         std::vector<char>               data;
         uint64_t                        pending_timestamp;
         uint64_t                        ready_timestamp;
         uint64_t                        processed_timestamp;

         uint128_t by_queue() const { return queue_key(chain_code, status, lane_of(type)); }

         SYSLIB_SERIALIZE(attestation_entry,
            (id)(chain_code)(epoch_index)(type)(status)(data)
            (pending_timestamp)(ready_timestamp)(processed_timestamp))
      };

      using attestations_t = sysio::kv::table<"attestations"_n, id_key, attestation_entry,
         sysio::kv::index<"byqueue"_n,
            sysio::const_mem_fun<attestation_entry, uint128_t, &attestation_entry::by_queue>>
      >;

      /// Outbound envelope table. `buildenv` erases a row only once the outpost has consumed it
      /// (`outpcons.epoch_index` covers its `epoch_index`), so it is one-deep in the healthy path.
      /// The chain tip is the newest row: read it through `byoutepoch`, as `byoutpost` yields the oldest.
      ///
      /// `envelope_hash` is the canonical epoch digest: keccak256 over the canonical
      /// field-complete encoding with the in-envelope `envelope_hash` field blanked (equal to
      /// keccak256(`raw_envelope`), which is emitted in exactly that canonical form; see
      /// opp_canonical_codec.hpp). It matches the digest the receiving outpost computes
      /// (`OPPCommon.epochHash`) and is what the next emit for this outpost carries in its
      /// `previous_envelope_hash`.
      struct [[sysio::table("outenvelopes")]] outbound_envelope {
         uint64_t    id;
         uint64_t    chain_code;
         uint32_t    epoch_index;
         checksum256 envelope_hash;
         opp::types::EnvelopeStatus status;
         std::vector<char> raw_envelope;
         /// The `message_id` of the last (today: only) message in this envelope — the message
         /// stream tip for this outpost. The next `buildenv` for the outpost carries it in its
         /// header's `previous_message_id` and continues the big-endian sequence number embedded
         /// in its first 8 bytes (see opp_canonical_codec.hpp `derive_message_id`).
         checksum256 last_message_id;

         uint64_t by_outpost() const { return chain_code; }
         uint128_t by_outpost_epoch() const {
            return opp::outpost_epoch_key(chain_code, epoch_index);
         }

         SYSLIB_SERIALIZE(outbound_envelope,
            (id)(chain_code)(epoch_index)(envelope_hash)(status)(raw_envelope)(last_message_id))
      };

      using outenvelopes_t = sysio::kv::table<"outenvelopes"_n, id_key, outbound_envelope,
         sysio::kv::index<"byoutpost"_n,
            sysio::const_mem_fun<outbound_envelope, uint64_t, &outbound_envelope::by_outpost>>,
         sysio::kv::index<"byoutepoch"_n,
            sysio::const_mem_fun<outbound_envelope, uint128_t, &outbound_envelope::by_outpost_epoch>>
      >;

      /// Per-outpost consensus primary key.
      struct outpost_consensus_key {
         uint64_t chain_code;
         SYSLIB_SERIALIZE(outpost_consensus_key, (chain_code))
      };

      /// A majority-selected envelope blocked on an unsupported inbound type. The exact bytes and
      /// winner survive retries and operator eligibility changes; accepted chain tips stay unchanged
      /// until the whole envelope dispatches. At most one bounded envelope is retained per outpost.
      struct [[sysio::table("inpending")]] pending_inbound_entry {
         uint64_t chain_code;
         uint32_t epoch_index;
         checksum256 winning_checksum;
         std::vector<char> raw_data;
         SYSLIB_SERIALIZE(pending_inbound_entry, (chain_code)(epoch_index)(winning_checksum)(raw_data))
      };

      using pending_inbound_t =
         sysio::kv::table<"inpending"_n, outpost_consensus_key, pending_inbound_entry>;

      /// Per-outpost consensus tracking for the current epoch.
      /// One row per outpost. Rows reused (not erased) to avoid RAM churn.
      ///
      /// `winning_checksum` is the winning delivery checksum (sha256 of the raw delivered bytes)
      /// for `epoch_index`, recorded when consensus is reached (strict-majority path) or when
      /// a Tier-1 dispute vote resolves (via `resolvedisp`). The acceptance that records it slashes
      /// every operator whose delivery for the epoch has another checksum, and `deliver` then refuses
      /// any delivery for the epoch but the winner's bytes. Zero until a winner exists for the current
      /// epoch.
      ///
      /// `envelope_digest` is the inbound ENVELOPE chain tip: the canonical epoch digest (keccak256
      /// over the canonical field-complete encoding with `envelope_hash` blanked; see
      /// opp_canonical_codec.hpp) of the last ACCEPTED envelope from this outpost. The next
      /// accepted envelope's `previous_envelope_hash` must continue from it. Zero until the first
      /// envelope from this outpost is accepted. Unlike `epoch_index`/`winning_checksum` it is a
      /// running tip, not per-epoch state.
      ///
      /// `message_tip` is the inbound MESSAGE chain tip: the `message_id` of the last ACCEPTED
      /// message from this outpost. The next accepted message's `previous_message_id` must equal
      /// it, which — with the per-message sequence splice validated in `semantic_headers_ok` —
      /// makes the message stream strictly monotonic and non-replayable. The envelope chain orders
      /// envelopes but does not by itself bind the messages inside them, so without this a
      /// correctly envelope-chained successor could replay an earlier valid `Message` verbatim and
      /// re-dispatch its attestations. Zero until the first message from this outpost is accepted
      /// (which may lag `envelope_digest` if the first accepted envelopes are empty-message acks).
      ///
      /// `previous_epoch_index` / `previous_winning_checksum` are the epoch and winner the row held
      /// before its latest acceptance: each acceptance shifts `epoch_index` / `winning_checksum` into
      /// them. `deliver` admits a late delivery only byte-identical to that winner. Zero until the
      /// second acceptance.
      ///
      /// The previous fields follow every older one, so a reader built against the shorter row still
      /// decodes the fields it knows.
      struct [[sysio::table("outpcons")]] outpost_consensus_entry {
         uint64_t    chain_code;
         uint32_t    epoch_index;
         bool        consensus_reached;
         checksum256 winning_checksum;
         checksum256 envelope_digest;
         checksum256 message_tip;
         uint32_t    previous_epoch_index;
         checksum256 previous_winning_checksum;

         SYSLIB_SERIALIZE(outpost_consensus_entry,
            (chain_code)(epoch_index)(consensus_reached)(winning_checksum)(envelope_digest)
            (message_tip)(previous_epoch_index)(previous_winning_checksum))
      };

      using outpost_consensus_t =
         sysio::kv::table<"outpcons"_n, outpost_consensus_key, outpost_consensus_entry>;

      /// Outpost `chain_code`'s `outpcons` row on `msgch_account` when it records the accepted winner of
      /// `epoch_index` as its current epoch, else nullopt: `epoch_index` is written only on acceptance and
      /// never cleared, so a row for another epoch records no winner for this one. The current epoch is
      /// decided exactly when this holds for it. Never throws.
      static std::optional<outpost_consensus_entry> consensus_for_epoch(name msgch_account, uint64_t chain_code,
                                                                        uint32_t epoch_index) {
         std::optional<outpost_consensus_entry> consensus =
            outpost_consensus_t(msgch_account).try_get(outpost_consensus_key{chain_code});
         if (consensus && consensus->epoch_index != epoch_index) consensus.reset();
         return consensus;
      }

      /// The accepted winning checksum of outpost `chain_code`'s epoch `epoch_index` on `msgch_account`'s
      /// `outpcons` row: its current winner when the row's `epoch_index` is `epoch_index`, its previous
      /// winner when its `previous_epoch_index` is, else nullopt. Epoch 0 never has a winner. Never throws.
      static std::optional<checksum256> winner_of(name msgch_account, uint64_t chain_code, uint32_t epoch_index) {
         if (epoch_index == 0) return std::nullopt;
         const std::optional<outpost_consensus_entry> consensus =
            outpost_consensus_t(msgch_account).try_get(outpost_consensus_key{chain_code});
         if (!consensus) return std::nullopt;
         if (consensus->epoch_index == epoch_index) return consensus->winning_checksum;
         if (consensus->previous_epoch_index == epoch_index) return consensus->previous_winning_checksum;
         return std::nullopt;
      }

      /// When the oldest general-lane READY attestation queued for outpost `chain_code` on `msgch_account` became
      /// ready (its `ready_timestamp`), or nullopt while none is queued. Never throws.
      static std::optional<time_point> oldest_ready_general(name msgch_account, uint64_t chain_code) {
         attestations_t atts(msgch_account);
         auto           by_queue = atts.get_index<"byqueue"_n>();
         const auto     row      = by_queue.lower_bound(
            queue_key(chain_code, opp::types::AttestationStatus::ATTESTATION_STATUS_READY, queue_lane::general));
         if (row == by_queue.end() || row->chain_code != chain_code ||
             row->status != opp::types::AttestationStatus::ATTESTATION_STATUS_READY ||
             lane_of(row->type) != queue_lane::general)
            return std::nullopt;
         return time_point{seconds(static_cast<int64_t>(row->ready_timestamp))};
      }

      /// Per-outpost outbound queue primary key.
      struct outbound_queue_key {
         uint64_t chain_code;
         SYSLIB_SERIALIZE(outbound_queue_key, (chain_code))
      };

      /// The general-lane READY attestations queued for an outpost. `queueout` counts them in and
      /// refuses one past MAX_QUEUED_ATTESTATIONS; `buildenv` counts the shipped ones out.
      struct [[sysio::table("outqueue")]] outbound_queue_entry {
         uint64_t chain_code;
         uint32_t queued;

         SYSLIB_SERIALIZE(outbound_queue_entry, (chain_code)(queued))
      };

      using outqueue_t = sysio::kv::table<"outqueue"_n, outbound_queue_key, outbound_queue_entry>;

      /// Key of `qreports`: the outpost first, so one outpost's reports are one contiguous range.
      struct queue_report_key {
         uint64_t chain_code;
         name     account;
         SYSLIB_SERIALIZE(queue_report_key, (chain_code)(account))
      };

      /// A batch operator's latest outbound backlog report for an outpost (`reportqueue`). Each tally counts the
      /// outpost's rows of its current epoch from the eligible members of one group: its group on duty or its next
      /// group. Each report erases the outpost's rows of earlier epochs, so an outpost holds its current epoch's rows
      /// and, until its next report, its last reported epoch's: one per reporting member of those two groups, or of
      /// a group that a governance `schbatchgps` replaced mid-epoch, which the tally ignores.
      struct [[sysio::table("qreports")]] queue_report_entry {
         uint64_t   chain_code;
         name       account;
         uint32_t   epoch_index;       ///< the outpost's epoch the report was made in
         uint32_t   pending_count;     ///< messages queued on the outpost
         time_point oldest_pending_at; ///< the reported start of the backlog; the report's time when zero or later

         SYSLIB_SERIALIZE(queue_report_entry, (chain_code)(account)(epoch_index)(pending_count)(oldest_pending_at))
      };

      using qreports_t = sysio::kv::table<"qreports"_n, queue_report_key, queue_report_entry>;

      /// Singleton holding the monotonic next-attestation-id counter.
      ///
      /// Why a singleton instead of `atts.available_primary_key()`:
      /// `buildenv` erases the rows it ships for the destination
      /// `chain_code`, and that outpost's inbound `deliver()`-inserted rows,
      /// which carry `status = PROCESSED` (they go straight to dispatch).
      /// Once the atts table is empty, `available_primary_key()` resets to
      /// 0, our `std::max(1, ...)` floor bumps it to 1, reusing a prior
      /// attestation's audit identity. Monotonic ids also keep each
      /// `byqueue` lane FIFO.
      ///
      /// `att_seq` is a one-row table holding `next` — the next id to
      /// mint. `mint_att_id()` reads + bumps it atomically. Cleanup
      /// passes through.
      struct att_seq_key {
         uint64_t id;
         SYSLIB_SERIALIZE(att_seq_key, (id))
      };

      struct [[sysio::table("attseq")]] att_seq_entry {
         uint64_t id;     // always 0 (singleton row)
         uint64_t next;   // next attestation_id to mint

         SYSLIB_SERIALIZE(att_seq_entry, (id)(next))
      };

      using att_seq_t = sysio::kv::table<"attseq"_n, att_seq_key, att_seq_entry>;
      /// Tracks the first terminal registration result still owed to Ethereum.
      struct [[sysio::table("nodereplycur")]] node_reply_cursor {
         uint64_t id;     // always 0 (singleton row)
         uint64_t next;   // first node registration result sequence not yet shipped

         SYSLIB_SERIALIZE(node_reply_cursor, (id)(next))
      };

      using node_reply_cursor_t = sysio::kv::table<"nodereplycur"_n, att_seq_key, node_reply_cursor>;

      /// Audit-trail row for the durable envelope log. Pure metadata —
      /// `endpoints` (start/end ChainId pair from the inbound or outbound
      /// envelope), the `epoch_index` it corresponds to, the `checksum`
      /// (the envelope's canonical epoch digest, keccak256 per
      /// opp_canonical_codec.hpp, for outbound emits and accepted inbound
      /// envelopes alike), and the `emitted_at` timestamp. Raw payload is
      /// consumed inline by the consensus + dispatch path and never stored.
      /// Off-chain audit reconstruction is out of scope.
      ///
      /// Retention is per outpost: each outpost keeps at most
      /// `2 * epoch_retention_envelope_log_count` rows (one inbound + one
      /// outbound per epoch), and a write evicts only its own outpost's oldest
      /// rows — see `write_envelope_log` in `src/sysio.msgch.cpp`.
      struct [[sysio::table("envlog")]] envelope_log_entry {
         uint64_t        id;                ///< monotonic auto-increment PK
         uint64_t        chain_code;        ///< the outpost the envelope came from or went to
         /// This outpost's own row sequence: contiguous over its retained rows, so the newest minus the
         /// oldest plus one is its row count.
         uint64_t        chain_seq;
         opp::Endpoints  endpoints;         ///< start + end ChainId
         uint32_t        epoch_index;
         checksum256     checksum;          ///< sha256/keccak of envelope bytes
         time_point      emitted_at;

         uint64_t primary_key() const { return id; }
         uint128_t by_chain() const { return opp::outpost_sequence_key(chain_code, chain_seq); }

         SYSLIB_SERIALIZE(envelope_log_entry,
            (id)(chain_code)(chain_seq)(endpoints)(epoch_index)(checksum)(emitted_at))
      };

      using envelope_log_t = sysio::kv::table<"envlog"_n, id_key, envelope_log_entry,
         sysio::kv::index<"bychain"_n,
            sysio::const_mem_fun<envelope_log_entry, uint128_t, &envelope_log_entry::by_chain>>
      >;

   private:

      using ChainKind          = opp::types::ChainKind;
      using MessageDirection    = opp::types::MessageDirection;
      using MessageStatus       = opp::types::MessageStatus;
      using EnvelopeStatus      = opp::types::EnvelopeStatus;
      using AttestationType     = opp::types::AttestationType;
      using AttestationStatus   = opp::types::AttestationStatus;
   };

} // namespace sysio
