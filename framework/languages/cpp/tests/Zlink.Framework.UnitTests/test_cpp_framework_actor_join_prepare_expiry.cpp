/* SPDX-License-Identifier: Elastic-2.0 */

#include "../support/actor_maintenance_join_host_fixture.hpp"
#include "../support/actor_maintenance_join_packets.hpp"
#include "../support/scope_exit.hpp"
#include "runtime/locations/in_memory_store_providers.hpp"
#include "runtime/mesh/mesh_node_runtime.hpp"
#include "runtime/spots/spot_runtime.hpp"
#include <gtest/gtest.h>
#include <chrono>
#include <variant>

namespace zlink::framework::test::actor_maintenance_join
{
TEST (ActorJoinPrepareExpiry, SourceJoinFailsUnavailableAfterTargetPreparationExpires)
{
    auto evidence = std::make_shared<observations_t> ();
    auto store = std::make_shared<fw::runtime::in_memory_location_store_t> ();
    auto relocations = std::make_shared<fw::runtime::in_memory_relocation_store_t> ();
    auto capture = evidence->actor_capture = std::make_shared<actor_relocation_gate_t> ();
    host_t source, target;
    release_callbacks_t release{*evidence};
    configure (source, evidence, first_rid, store, relocations);
    source.start ();
    ASSERT_TRUE (ready (source));
    auto source_services = source.app.advanced ().services ().build_provider ();
    ASSERT_TRUE (source_services.get_required<fw::actor_manager_t> ()
                   .get_or_create (fw::actor_id_t (actor_id), actor_type)
                   .timeout (wait_budget)
                   .async ()
                   .result ());

    configure (target, evidence, second_rid, store, relocations);
    target.start ();
    ASSERT_TRUE (ready (target));
    auto target_services = target.app.advanced ().services ().build_provider ();
    ASSERT_TRUE (
      peer_ready (source_services.get_required<fw::route_mesh_runtime_t> (), second_rid));
    ASSERT_TRUE (set_published_placement_weight (source_services, 0, &target_services));
    ASSERT_TRUE (target_services.get_required<fw::spot_manager_t> ()
                   .get_or_create (fw::spot_id_t (current_spot), room_type)
                   .timeout (wait_budget)
                   .async ()
                   .result ());

    const auto target_state =
      fw::detail::mesh_node_runtime_t::registrations (target.app.advanced ().zlink ())
        .front ()
        ->spot_state;
    fw::detail::spot_node_runtime_t target_spots (target_state);
    scope_exit_t release_capture (
      [&] { capture->release.complete (fw::result_t<void>::success ()); });
    auto &client = source_services.get_required<fw::actor_client_t> ();
    ASSERT_TRUE (client.send (fw::actor_id_t (actor_id), move_t{current_spot}).async ().result ());
    const auto captured = capture->entered.task ().result_for (wait_budget);
    ASSERT_TRUE (captured && *captured);
    ASSERT_EQ (target_state->actor_transfer_coordinator->pending_count (), 1u);
    const auto expiry = target_state->actor_transfer_coordinator->next_activity ();
    ASSERT_TRUE (expiry);
    EXPECT_EQ (target_spots.cleanup_expired_actor_admissions_at (*expiry), 1u);
    EXPECT_EQ (target_state->actor_transfer_coordinator->pending_count (), 0u);
    release_capture.run ();

    std::unique_lock lock (evidence->mutex);
    ASSERT_TRUE (evidence->changed.wait_for (lock, wait_budget,
                                             [&] { return !evidence->completions.empty (); }));
    ASSERT_EQ (evidence->completions.size (), 1u);
    const auto *failure = std::get_if<fw::actor_join_failed_t> (&evidence->completions.front ());
    ASSERT_NE (failure, nullptr);
    EXPECT_EQ (failure->error_kind, fw::framework_error_kind_t::unavailable);
    EXPECT_EQ (evidence->completion_owners.front (), first_rid);
}
} // namespace zlink::framework::test::actor_maintenance_join
