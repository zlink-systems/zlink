/* SPDX-License-Identifier: Elastic-2.0 */

#include "runtime/locations/aggregate_inventory.hpp"
#include "runtime/locations/authority_aggregate_relocation.hpp"
#include "runtime/locations/authority_key_codec.hpp"
#include "runtime/locations/in_memory_location_store.hpp"
#include "runtime/locations/in_memory_store_providers.hpp"
#include "runtime/locations/provider_location_repository.hpp"
#include "../support/opaque_store_record_fixture.hpp"
#include "../support/scope_exit.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace zlink::framework;
using namespace zlink::framework::runtime;
using zlink::framework::test::opaque_store::bytes;
using namespace std::chrono_literals;

class observed_inventory_store_t final : public location_store_t
{
  public:
    task_t<store_read_result_t> read (store_key_t key) override
    {
        if (interrupted_read && key.value == *interrupted_read) {
            interrupted_read.reset ();
            co_return result_t<store_read_result_t>::failure (
              framework_error_kind_t::internal_failure, "interrupted write reconciliation");
        }
        auto row = co_await inner.read (key);
        if (pause_after_read && key.value == pause_after_read->value) {
            pause_after_read.reset ();
            read_paused.complete (result_t<void>::success ());
            co_await resume_read.task ();
        }
        co_return row;
    }

    task_t<store_scan_result_t> scan (store_scan_request_t request) override
    {
        return inner.scan (std::move (request));
    }

    task_t<store_write_result_t> write (store_write_request_t request) override
    {
        bool interrupt = false;
        for (const auto &mutation : request.mutations) {
            if (const auto *put = std::get_if<store_put_t> (&mutation);
                put && interrupt_after_put && put->key.value == *interrupt_after_put)
                interrupt = true;
            if (const auto *removed = std::get_if<store_delete_t> (&mutation);
                removed
                && (removed->key.value.starts_with ("zlink:v11:aggregate-inventory:")
                    || removed->key.value.starts_with ("zlink:v11:aggregate:")))
                deletion_order.push_back (removed->key.value);
        }
        auto written = co_await inner.write (std::move (request));
        if (interrupt && std::holds_alternative<store_write_applied_t> (written)) {
            // Simulate interruption after the Store applied the write and before
            // the repository could reconcile the missing response.
            interrupted_read = std::exchange (interrupt_after_put, std::nullopt);
            co_return result_t<store_write_result_t>::failure (
              framework_error_kind_t::internal_failure, "interrupted after aggregate write");
        }
        co_return written;
    }

    in_memory_location_store_t inner;
    std::vector<std::string> deletion_order;
    std::optional<std::string> interrupt_after_put;
    std::optional<std::string> interrupted_read;
    std::optional<store_key_t> pause_after_read;
    task_completion_source_t<void> read_paused;
    task_completion_source_t<void> resume_read;
};

class LocationAggregateInventory : public testing::Test
{
  protected:
    object_creation_target_t publish (location_repository_t &repository, const std::string &node)
    {
        const auto claim = repository.claim_owner_lease (node, 30s).result ().value ();
        const auto token = std::get<owner_lease_claimed_t> (claim).token;
        mesh_node_descriptor_t descriptor;
        descriptor.mesh_name = "inventory";
        descriptor.rid = zlink::routing_id_t::from (node);
        descriptor.lifecycle_generation = 1;
        descriptor.descriptor_revision = 1;
        descriptor.endpoint = "tcp://127.0.0.1:7001";
        descriptor.owner_id = token.owner_id;
        descriptor.lease_generation = token.lease_generation;
        descriptor.object_role = object_role_t::server;
        descriptor.state = framework_runtime_state_t::serving;
        descriptor.activation_concurrency.limit = 2;
        descriptor.security_identity = "inventory";
        descriptor.object_capabilities = {
          {placement_object_kind_t::actor, "player", maintenance_policy_kind_t::recreate, false, 0},
          {placement_object_kind_t::user_spot, "room", maintenance_policy_kind_t::snapshot, true,
           8}};
        descriptor.capacity.actors.limit = 2;
        descriptor.capacity.spots.limit = 1;
        descriptor.capacity.spot_types.push_back (
          {placement_object_kind_t::user_spot, "room", {0, 0, 1}});
        EXPECT_EQ (repository.update_mesh_node (descriptor, location_write_intent_t::new_claim)
                     .result ()
                     .value ()
                     .status,
                   location_write_status_t::stored);
        return {descriptor.mesh_name, node_rid_t::from_string (node), 1, token};
    }

    aggregate_prepare_request_t make_request (location_repository_t &repository)
    {
        source = publish (repository, "source");
        target = publish (repository, "target");
        aggregate_prepare_request_t request;
        request.aggregate_id.value[6] = std::byte{0x40};
        request.aggregate_id.value[8] = std::byte{0x80};
        request.aggregate_id.value[15] = std::byte{0x35};
        request.aggregate_generation = 1;
        request.target_descriptor = {target.mesh_name, zlink::routing_id_t::from ("target")};
        request.target_descriptor_lifecycle_generation = target.node_lifecycle_generation;
        request.target_owner = target.owner;
        request.capacity_bundle = {
          2, 1, spot_type_capacity_delta_t{placement_object_kind_t::user_spot, "room", 1}};
        for (const auto &id : {"actor-a", "actor-b", "spot"}) {
            const bool spot = std::string_view (id) == "spot";
            object_reserve_request_t reserve;
            reserve.key = {
              spot ? placement_object_kind_t::user_spot : placement_object_kind_t::actor, id};
            reserve.intent.stable_type = spot ? "room" : "player";
            reserve.target = source;
            reserve.capacity_bundle =
              spot ? placement_capacity_bundle_t{0, 1, request.capacity_bundle.spot_type}
                   : placement_capacity_bundle_t{1, 0, {}};
            const auto reserved = repository.reserve (reserve).result ().value ();
            const auto fence = std::get<object_reserved_t> (reserved).fence;
            const auto result =
              repository.commit ({reserve.key, fence, bytes ("before")}).result ().value ();
            const auto snapshot = std::get<object_committed_t> (result).ready;
            request.participants.push_back (
              {spot ? spot_authority_key (id) : actor_authority_key (id),
               snapshot.store_version,
               authority_generation_transition_t::new_owner,
               bytes ("after"),
               {}});
        }
        return request;
    }

    authority_snapshot_t current (location_repository_t &repository, const authority_key_t &key)
    {
        return std::get<authority_snapshot_t> (repository.read_authority (key).result ().value ());
    }

    void replace_progress (location_repository_t &repository,
                           aggregate_participant_t &participant,
                           authority_aggregate_codec::json_t progress)
    {
        auto snapshot = current (repository, participant.key);
        authority_put_t put{snapshot.payload};
        put.replace_aggregate = authority_aggregate_codec::replace (snapshot.aggregate, progress);
        const auto changed =
          repository
            .compare_exchange_authority (participant.key, snapshot.store_version, std::move (put))
            .result ()
            .value ();
        ASSERT_TRUE (std::holds_alternative<authority_stored_t> (changed));
        participant.expected_store_version =
          std::get<authority_stored_t> (changed).snapshot.store_version;
    }

    void verify_terminal_cleanup (bool commit, bool use_provider)
    {
        observed_inventory_store_t provider;
        provider_location_repository_t persistent (provider);
        in_memory_location_repository_t memory;
        auto &repository = use_provider ? static_cast<location_repository_t &> (persistent)
                                        : static_cast<location_repository_t &> (memory);
        auto request = make_request (repository);
        auto &first = request.participants[0];
        auto &second = request.participants[1];
        auto &representative = request.participants[2];
        const auto id = aggregate_inventory::uuid (request.aggregate_id);
        const auto position = [] (const object_creation_target_t &placement) {
            return nlohmann::json{
              {"nodeRid",
               zlink::routing_id_t::from (std::string (placement.node_rid.value ())).to_hex ()},
              {"nodeGeneration", std::to_string (placement.node_lifecycle_generation)},
              {"ownerId", placement.owner.owner_id},
              {"ownerLeaseGeneration", std::to_string (placement.owner.lease_generation)}};
        };
        for (auto *participant : {&first, &representative}) {
            auto coordinator = position (source);
            coordinator["expectedStoreVersion"] = participant->expected_store_version;
            auto destination = position (target);
            destination["attemptGeneration"] = "1";
            replace_progress (repository, *participant,
                              {{"relocationId", id},
                               {"phase", "prepared"},
                               {"source", position (source)},
                               {"target", destination},
                               {"coordinator", coordinator},
                               {"sourceInventorySha256", std::string (64, '0')},
                               {"applicationVersion", "1"}});
        }
        const auto tree = aggregate_inventory::build_tree (request.participants);
        const auto digest = tree.root.at ("digestSha256").get<std::string> ();
        ASSERT_TRUE (
          repository
            .seal_relocation_inventory ({request.aggregate_id, request.aggregate_generation},
                                        digest, request.participants)
            .result ()
            .value ());
        const auto prepared = repository.prepare_aggregate (request).result ().value ();
        ASSERT_TRUE (std::holds_alternative<aggregate_prepared_t> (prepared));
        const auto fence = std::get<aggregate_prepared_t> (prepared).fence;
        if (commit)
            ASSERT_EQ (repository.commit_aggregate (fence).result ().value (),
                       aggregate_commit_result_t::committed);
        else
            ASSERT_EQ (repository.abort_aggregate (fence).result ().value (),
                       aggregate_abort_result_t::aborted);

        replace_progress (repository, representative, nullptr);
        ASSERT_TRUE (repository.delete_relocation_inventory (fence).result ().value ());
        EXPECT_TRUE (repository.read_aggregate_participants (fence).result ().value ());
        EXPECT_TRUE (provider.deletion_order.empty ());
        const auto still_in_progress = current (repository, first.key);
        ASSERT_TRUE (still_in_progress.aggregate && still_in_progress.aggregate->relocation);
        EXPECT_EQ (still_in_progress.aggregate->relocation->relocation_id, id);

        replace_progress (repository, first, nullptr);
        std::optional<task_t<authority_read_result_t>> pending_read;
        zlink::framework::test::scope_exit_t release_read ([&] {
            if (pending_read) {
                provider.resume_read.complete (result_t<void>::success ());
                (void) pending_read->result ();
            }
        });
        if (use_provider) {
            // Observe a raw marker just before its terminal aggregate records are retired.
            provider.pause_after_read =
              store_key_t{std::string ("authority\0actor\0", 16) + "actor-b"};
            pending_read.emplace (repository.read_authority (second.key));
            provider.read_paused.task ().result ().value ();
        }
        ASSERT_TRUE (repository.delete_relocation_inventory (fence).result ().value ());
        if (pending_read) {
            release_read.run ();
            const auto observed = pending_read->result ().value ();
            ASSERT_TRUE (std::holds_alternative<authority_snapshot_t> (observed));
            EXPECT_EQ (std::get<authority_snapshot_t> (observed).payload,
                       bytes (commit ? "after" : "before"));
        }
        EXPECT_FALSE (repository.read_aggregate_participants (fence).result ().value ());
        EXPECT_FALSE (repository.read_relocation_inventory (fence, digest).result ().value ());
        for (const auto &participant : {first, second, representative}) {
            const auto snapshot = current (repository, participant.key);
            EXPECT_EQ (snapshot.owner.owner_id,
                       commit ? target.owner.owner_id : source.owner.owner_id);
            EXPECT_EQ (snapshot.payload, bytes (commit ? "after" : "before"));
            EXPECT_FALSE (snapshot.aggregate);
        }

        if (use_provider) {
            const auto suffix = aggregate_inventory::key_suffix (fence);
            const auto inventory_prefix = "zlink:v11:aggregate-inventory:" + suffix + ":";
            const auto rows = provider.scan ({inventory_prefix, {}, 10}).result ().value ();
            EXPECT_TRUE (std::get<store_scan_page_t> (rows).items.empty ());
            const auto &deletions = provider.deletion_order;
            ASSERT_EQ (deletions.size (), 9u);
            EXPECT_EQ (deletions.back (), "zlink:v11:aggregate:" + suffix);
            EXPECT_EQ (deletions[deletions.size () - 2], inventory_prefix + "root");
            for (std::size_t index = 0; index + 2 < deletions.size (); ++index)
                EXPECT_TRUE (deletions[index].starts_with (inventory_prefix));
        }
    }

    object_creation_target_t source;
    object_creation_target_t target;
};

TEST_F (LocationAggregateInventory, RetainsTerminalInventoryUntilEveryParticipantClearsProgress)
{
    for (const bool provider : {true, false}) {
        for (const bool commit : {true, false}) {
            SCOPED_TRACE (testing::Message () << "provider=" << provider << " commit=" << commit);
            verify_terminal_cleanup (commit, provider);
        }
    }
}

TEST_F (LocationAggregateInventory, SealsInventoryBeforePreparingClaim)
{
    for (const auto boundary : {"page", "root", "claim"}) {
        SCOPED_TRACE (boundary);
        observed_inventory_store_t provider;
        provider_location_repository_t repository (provider);
        const auto request = make_request (repository);
        const aggregate_fence_t fence{request.aggregate_id, request.aggregate_generation};
        const auto suffix = aggregate_inventory::key_suffix (fence);
        const store_key_t aggregate_key{"zlink:v11:aggregate:" + suffix};
        const auto inventory_prefix = "zlink:v11:aggregate-inventory:" + suffix + ":";
        const store_key_t root_key{inventory_prefix + "root"};
        const std::string_view point (boundary);
        provider.interrupt_after_put = point == "page"   ? inventory_prefix + "page:0:0"
                                       : point == "root" ? root_key.value
                                                         : aggregate_key.value;

        const auto interrupted = repository.prepare_aggregate (request).result ();
        ASSERT_FALSE (interrupted);
        const auto aggregate = provider.read (aggregate_key).result ().value ();
        const auto root = provider.read (root_key).result ().value ();
        EXPECT_EQ (std::holds_alternative<store_found_t> (aggregate), point == "claim");
        EXPECT_EQ (std::holds_alternative<store_found_t> (root), point != "page");
        if (point == "claim") {
            const auto *found = std::get_if<store_found_t> (&aggregate);
            ASSERT_NE (found, nullptr);
            EXPECT_EQ (nlohmann::json::parse (found->value.bytes).at ("state"), "preparing");
        }
        for (const auto &participant : request.participants)
            EXPECT_EQ (current (repository, participant.key).store_version,
                       participant.expected_store_version);

        provider_location_repository_t restarted (provider);
        const auto prepared = restarted.prepare_aggregate (request).result ().value ();
        ASSERT_TRUE (std::holds_alternative<aggregate_prepared_t> (prepared));
        const auto repeated = restarted.prepare_aggregate (request).result ().value ();
        EXPECT_TRUE (std::holds_alternative<aggregate_already_prepared_t> (repeated));
    }
}

TEST_F (LocationAggregateInventory, DifferentInventoryConflictsBeforeClaim)
{
    observed_inventory_store_t provider;
    provider_location_repository_t repository (provider);
    const auto first = make_request (repository);
    auto second = first;
    second.participants.front ().authority_payload = bytes ("different");
    const aggregate_fence_t fence{first.aggregate_id, first.aggregate_generation};
    const auto suffix = aggregate_inventory::key_suffix (fence);
    provider.pause_after_read = store_key_t{"zlink:v11:aggregate:" + suffix};

    provider_location_repository_t challenger (provider);
    auto pending = challenger.prepare_aggregate (second);
    zlink::framework::test::scope_exit_t release_claim ([&] {
        provider.resume_read.complete (result_t<void>::success ());
        (void) pending.result ();
    });
    provider.read_paused.task ().result ().value ();
    const auto winner = repository.prepare_aggregate (first).result ().value ();
    ASSERT_TRUE (std::holds_alternative<aggregate_prepared_t> (winner));
    release_claim.run ();
    const auto loser = pending.result ().value ();
    EXPECT_TRUE (std::holds_alternative<aggregate_prepare_conflict_t> (loser));
    const auto repeated = repository.prepare_aggregate (first).result ().value ();
    EXPECT_TRUE (std::holds_alternative<aggregate_already_prepared_t> (repeated));
}
} // namespace
