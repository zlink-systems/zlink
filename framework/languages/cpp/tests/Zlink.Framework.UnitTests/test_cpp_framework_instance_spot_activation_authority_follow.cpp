/* SPDX-License-Identifier: Elastic-2.0 */
#include "../support/runtime_failure_fixture.hpp"
#include "../support/location_reclaim_clock.hpp"
#include "../support/manual_deadlines.hpp"
#include "../support/telemetry_observation.hpp"
#include "metric_test_reader.hpp"
#include <zlink/framework.hpp>
#include "runtime/actors/actor_gateway_runtime.hpp"
#include "runtime/channels/channel_reply_writer.hpp"
#include "runtime/channels/channel_runtime.hpp"
#include "runtime/diagnostics/dispatch_options_access.hpp"
#include "runtime/locations/spot_address_resolvers.hpp"
#include "runtime/locations/store_location_resolvers.hpp"
#include "runtime/locations/in_memory_store_providers.hpp"
#include "runtime/locations/provider_location_repository.hpp"
#include "runtime/locations/in_memory_location_store.hpp"
#include "runtime/locations/provider_relocation_repository.hpp"
#include "runtime/stateful/public_store_adapters.hpp"
#include "runtime/mesh/mesh_metadata_codec.hpp"
#include "runtime/messaging/envelope_codec.hpp"
#include "runtime/messaging/failure_origin_wire.hpp"
#include "runtime/messaging/request_failure_mapper.hpp"
#include "runtime/messaging/request_deadline.hpp"
#include "runtime/spots/spot_runtime.hpp"
#include <gtest/gtest.h>
#include "runtime/mesh/mesh_node_host_service.hpp"
#include "runtime_context_hooks_environment.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <future>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <type_traits>
#include <typeinfo>
#include <vector>
#include "../support/instance_spot_activation_messages.hpp"
#include "../support/cpp_source_root.hpp"

using namespace framework_instance_spot_activation_fixture;

namespace
{
struct creation_gate_t
{
    void enter ()
    {
        std::unique_lock lock (mutex);
        entered = true;
        changed.notify_all ();
        changed.wait (lock, [&] { return released; });
    }

    bool wait_until_entered (std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock lock (mutex);
        return changed.wait_until (lock, deadline, [&] { return entered; });
    }

    void release ()
    {
        {
            std::lock_guard lock (mutex);
            released = true;
        }
        changed.notify_all ();
    }

    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
};

class gated_instance_spot_t final : public zlink::framework::instance_spot_t
{
  public:
    gated_instance_spot_t (zlink::framework::instance_spot_context_t context,
                           std::shared_ptr<creation_gate_t> gate,
                           std::atomic_int &initializations) :
        _context (std::move (context))
    {
        ++initializations;
        gate->enter ();
    }

    zlink::framework::instance_spot_context_t &context () noexcept override { return _context; }
    const zlink::framework::instance_spot_context_t &context () const noexcept override
    {
        return _context;
    }
    void configure () override
    {
        _context.handlers ().add_handler<&gated_instance_spot_t::on_request> ();
    }
    framework_instance_spot_activation_fixture::traced_reply_t
    on_request (const framework_instance_spot_activation_fixture::traced_request_t &request)
    {
        return {request.value + 1};
    }

  private:
    zlink::framework::instance_spot_context_t _context;
};

// Spot address messaging §9: authority following stays within one logical request.
TEST (ZLinkFrameworkInstanceSpotActivation, AuthorityFollowConformance)
{
    namespace fw = zlink::framework;
    namespace messaging = fw::runtime::messaging;
    using fw::runtime::spot_address_t;
    const auto root = zlink::framework::test::repository_root ();
    std::ifstream input (root / "framework/runtime/conformance/spot-close-v1.json");
    const auto fixture = nlohmann::json::parse (input);
    class creating_repository_t final : public fw::runtime::in_memory_location_repository_t
    {
      public:
        fw::task_t<fw::authority_read_result_t> read_authority_core (fw::authority_key_t,
                                                                     std::stop_token = {}) override
        {
            fw::authority_snapshot_t snapshot;
            snapshot.store_version = "same-attempt";
            snapshot.object_generation = 3;
            snapshot.authority_owner_generation = 4;
            snapshot.owner = {"owner", 1};
            snapshot.payload = fw::runtime::encode_instance_spot_authority_payload (
              {.state = fw::runtime::instance_spot_authority_state_t::cold_activating,
               .stable_type = "player-quest",
               .spot_id = "player-alice",
               .owner_id = "owner",
               .owner_lease_generation = 1,
               .mesh_name = "gamequest",
               .node_rid = fw::node_rid_t::from_string ("new-owner"),
               .node_generation = 3});
            snapshot.allocation.state = fw::placement_allocation_state_t::reserved;
            snapshot.allocation.object_kind = fw::placement_object_kind_t::instance_spot;
            snapshot.allocation.stable_type = "player-quest";
            snapshot.allocation.target = {"gamequest", fw::node_rid_t::from_string ("new-owner"), 3,
                                          snapshot.owner};
            snapshot.pending_creation.emplace ().reservation_id = "same-attempt";
            co_return snapshot;
        }
    };
    class authority_resolver_t final : public fw::runtime::spot_address_resolver_t
    {
      public:
        fw::task_t<std::optional<spot_address_t>> resolve_spot_address (std::string,
                                                                        std::string) override
        {
            ++reads;
            if (reads > 1 && creating) {
                creating_repository_t repository;
                fw::runtime::store_location_resolvers_t resolver (repository);
                co_return co_await resolver.resolve_spot_address ({}, "player-alice", true);
            }
            co_return reads == 1 ? cached : authority;
        }
        void invalidate_spot_address (std::string_view) override { ++invalidations; }
        void invalidate_all_routes_after_store_recovery () override {}
        std::optional<spot_address_t> cached;
        std::optional<spot_address_t> authority;
        bool creating = false;
        int reads = 0;
        int invalidations = 0;
    };
    const messaging::request_failure_mapper_t mapper;
    for (const auto &scenario : fixture.at ("authorityFollowCases")) {
        const auto failure_code = scenario.value ("failureCode", 34u);
        const auto refusal = *mapper.target_failure_reply (
          failure_code == 33 ? fw::framework_error_kind_t::invalid_operation
                             : fw::framework_error_kind_t::unavailable,
          failure_code);
        SCOPED_TRACE (scenario.at ("name").get<std::string> ());
        fw::serializer_registry_t serializers;
        auto builder = fw::test::runtime_failure_builder ();
        auto runtime = fw::detail::channel_runtime_t::from (builder.message_bus ());
        runtime.bind_serializers (serializers);
        auto resolver = std::make_shared<authority_resolver_t> ();
        resolver->cached =
          spot_address_t{"gamequest", zlink::routing_id_t::from ("old-owner"), "player-alice", 7};
        if (scenario.at ("authority") == "Ready") {
            resolver->authority = *resolver->cached;
            resolver->authority->node_rid = zlink::routing_id_t::from ("new-owner");
        }
        resolver->creating = scenario.at ("authority") == "Creating";
        runtime.bind_spot_address_resolver (resolver);
        int attempts = 0;
        const int refusals = scenario.at ("refusals");
        std::optional<std::chrono::milliseconds> previous_remaining;
        runtime.bind_instance_spot_activator (
          [] (const auto &, const auto &, const auto &, const auto &, auto, auto, const auto &,
              std::chrono::system_clock::time_point) -> fw::task_t<fw::result_t<void>> {
              co_return fw::result_t<void>::failure (fw::framework_error_kind_t::internal_failure,
                                                     "unused send");
          },
          [&] (const auto &, const auto &, const std::optional<spot_address_t> &route, std::string,
               std::type_index, auto, std::chrono::milliseconds remaining,
               auto) -> fw::request_task_t<zlink::message_t> {
              co_await fw::detail::request_admitted_t{};
              ++attempts;
              EXPECT_EQ (attempts, resolver->reads);
              if (previous_remaining)
                  EXPECT_LE (remaining, *previous_remaining);
              previous_remaining = remaining;
              if (attempts > 1 && route)
                  EXPECT_EQ (zlink::routing_id_t::from ("new-owner"), route->node_rid);
              if (refusals < 0 || attempts <= refusals)
                  co_return fw::detail::result_access_t::failure<zlink::message_t> (
                    mapper.reply_header_exception (refusal.terminal_result, refusal.failure_code,
                                                   "owner fence"));
              co_return fw::result_t<zlink::message_t>::success (
                fw::detail::encoded_payload_to_raw (
                  serializers.get<reply_t> ().serialize (reply_t{9})));
          });
        // The no-intent branch uses the ordinary direct request transport.
        runtime.bind_spot_mesh_transport (
          "gamequest",
          [] (const auto &, const auto &, std::uint64_t, auto) -> fw::task_t<fw::result_t<void>> {
              co_return fw::result_t<void>::failure (fw::framework_error_kind_t::internal_failure,
                                                     "unused send");
          },
          [&] (const auto &, const auto &, std::uint64_t, messaging::message_parts_t,
               std::chrono::milliseconds)
            -> fw::request_task_t<fw::result_t<messaging::message_parts_t>> {
              ++attempts;
              throw mapper.reply_header_exception (refusal.terminal_result, refusal.failure_code,
                                                   "owner fence");
              co_return fw::result_t<messaging::message_parts_t>::success ({});
          });
        auto call =
          builder.route_client (serializers).request_to_spot ("player-alice", request_t{1});
        if (scenario.at ("intent").get<bool> ())
            call.instance_spot ("player-quest");
        call.timeout (refusals < 0 ? std::chrono::milliseconds (20)
                                   : std::chrono::milliseconds (1000));
        const auto reply = call.async<reply_t> ().result ();
        if (scenario.at ("terminal") == "reply") {
            ASSERT_TRUE (reply);
            EXPECT_EQ (9, reply.value ().value);
            EXPECT_EQ (refusals + 1, attempts);
            EXPECT_EQ (refusals + 1, resolver->reads);
        } else {
            ASSERT_FALSE (reply);
            EXPECT_EQ (scenario.at ("terminal") == "DeadlineExceeded"
                         ? fw::framework_error_kind_t::deadline_exceeded
                         : fw::framework_error_kind_t::unavailable,
                       reply.error_kind ());
            if (refusals >= 0)
                EXPECT_EQ (1, attempts);
        }
    }
}

TEST (ZLinkFrameworkInstanceSpotActivation, ResolverPreservesPendingCreationAuthority)
{
    namespace fw = zlink::framework;
    class creating_repository_t final : public fw::runtime::in_memory_location_repository_t
    {
      public:
        fw::task_t<fw::authority_read_result_t> read_authority_core (fw::authority_key_t,
                                                                     std::stop_token = {}) override
        {
            fw::authority_snapshot_t snapshot;
            snapshot.store_version = "creating-version";
            snapshot.object_generation = 17;
            snapshot.payload = fw::runtime::encode_instance_spot_authority_payload (
              {.state = fw::runtime::instance_spot_authority_state_t::cold_activating,
               .stable_type = "player-quest",
               .spot_id = "player-alice",
               .owner_id = "creation-owner",
               .owner_lease_generation = 1,
               .mesh_name = "gamequest",
               .node_rid = fw::node_rid_t::from_string ("creation-owner"),
               .node_generation = 29});
            snapshot.allocation.state = fw::placement_allocation_state_t::reserved;
            snapshot.allocation.object_kind = fw::placement_object_kind_t::instance_spot;
            snapshot.allocation.stable_type = "player-quest";
            snapshot.allocation.target = {
              "gamequest", fw::node_rid_t::from_string ("creation-owner"), 29, {}};
            snapshot.pending_creation.emplace ().reservation_id = "creation-attempt";
            co_return snapshot;
        }
    } repository;

    fw::runtime::store_location_resolvers_t resolver (repository);
    const auto address = resolver.resolve_spot_address ({}, "player-alice", true).result ();
    ASSERT_TRUE (address);
    ASSERT_TRUE (address.value ());
    EXPECT_EQ ("creating-version", address.value ()->store_version);
    EXPECT_EQ ("player-quest", address.value ()->stable_type);
    EXPECT_EQ (fw::runtime::user_spot_authority_state_t::creating,
               address.value ()->authority_state);
    EXPECT_EQ (zlink::routing_id_t::from ("creation-owner"), address.value ()->node_rid);
    EXPECT_EQ (29u, address.value ()->node_generation);
}

TEST (ZLinkFrameworkInstanceSpotActivation, CreatingAuthorityFollowsAttemptAcrossObjectServers)
{
    using namespace std::chrono_literals;
    namespace fw = zlink::framework;
    auto store = std::make_shared<fw::runtime::in_memory_location_store_t> ();
    auto gate_a = std::make_shared<creation_gate_t> ();
    auto gate_b = std::make_shared<creation_gate_t> ();
    std::atomic_int initializations_a{0};
    std::atomic_int initializations_b{0};
    const auto make_app = [&] (std::string routing_id, const auto &gate, auto &initializations) {
        auto app = fw::app_t::create ();
        auto &options = app.add_zlink_framework ();
        options.configure_locations ().owner_lease_renew_interval = 10ms;
        options.configure_locations ().owner_lease_fencing_margin = 1s;
        options.configure_locations ().polling_interval = 5ms;
        options.add_location_store (store);
        options.add_relocation_store (
          std::make_shared<fw::runtime::in_memory_relocation_store_t> ());
        auto mesh = options.add_route_mesh ("creating-follow");
        mesh.set_object_role (fw::object_role_t::server)
          .set_routing_id (zlink::routing_id_t::from (routing_id))
          .listen ("tcp://127.0.0.1:0")
          .set_default_request_timeout (500ms)
          .add_instance_spot_factory<gated_instance_spot_t> (
            "gated-player",
            [gate, &initializations] (fw::instance_spot_context_t context) {
                return std::make_shared<gated_instance_spot_t> (std::move (context), gate,
                                                                initializations);
            },
            [] (auto &factory) { factory.disable_relocation (); });
        return app;
    };
    auto app_a = make_app ("creating-follow-a", gate_a, initializations_a);
    auto app_b = make_app ("creating-follow-b", gate_b, initializations_b);
    char command[] = "creating-follow";
    char *argv[] = {command};
    int exit_a = -1;
    int exit_b = -1;
    std::thread host_a ([&] { exit_a = app_a.run (1, argv); });
    std::thread host_b ([&] { exit_b = app_b.run (1, argv); });
    auto cleanup = std::unique_ptr<void, std::function<void (void *)>> (
      reinterpret_cast<void *> (1), [&] (void *) {
          gate_a->release ();
          gate_b->release ();
          app_a.stop ();
          app_b.stop ();
          host_a.join ();
          host_b.join ();
      });
    const auto ready_deadline = std::chrono::steady_clock::now () + 5s;
    while ((!app_a.is_ready () || !app_b.is_ready ())
           && std::chrono::steady_clock::now () < ready_deadline)
        std::this_thread::yield ();
    ASSERT_TRUE (app_a.is_ready ());
    ASSERT_TRUE (app_b.is_ready ());
    auto provider_a = app_a.advanced ().services ().build_provider ();
    auto provider_b = app_b.advanced ().services ().build_provider ();
    auto &client_a = provider_a.get_required<fw::route_client_t> ();
    auto &client_b = provider_b.get_required<fw::route_client_t> ();
    auto first = std::async (std::launch::async, [&] {
        return client_a.request_to_spot ("same-attempt", traced_request_t{8})
          .instance_spot ("gated-player")
          .in_mesh ("creating-follow")
          .timeout (5s)
          .async<traced_reply_t> ()
          .result_for (6s);
    });
    const auto gate_deadline = std::chrono::steady_clock::now () + 5s;
    bool entered_a = false;
    bool entered_b = false;
    while (std::chrono::steady_clock::now () < gate_deadline) {
        entered_a = gate_a->wait_until_entered (std::chrono::steady_clock::now ());
        entered_b = gate_b->wait_until_entered (std::chrono::steady_clock::now ());
        if (entered_a || entered_b)
            break;
        std::this_thread::yield ();
    }
    ASSERT_NE (entered_a, entered_b);
    auto second = std::async (std::launch::async, [&] {
        auto &client = entered_a ? client_b : client_a;
        return client.request_to_spot ("same-attempt", traced_request_t{8})
          .instance_spot ("gated-player")
          .in_mesh ("creating-follow")
          .timeout (5s)
          .async<traced_reply_t> ()
          .result_for (6s);
    });
    const auto second_read_deadline = std::chrono::steady_clock::now () + 1s;
    while (second.wait_for (0ms) == std::future_status::timeout
           && std::chrono::steady_clock::now () < second_read_deadline)
        std::this_thread::yield ();
    auto request_deadline = std::async (std::launch::async, [&] {
        auto &client = entered_a ? client_b : client_a;
        return client.request_to_spot ("same-attempt", traced_request_t{8})
          .instance_spot ("gated-player")
          .in_mesh ("creating-follow")
          .timeout (150ms)
          .async<traced_reply_t> ()
          .result_for (2s);
    });
    const auto request_result = request_deadline.get ();
    ASSERT_TRUE (request_result.has_value ());
    ASSERT_FALSE (*request_result);
    EXPECT_EQ (fw::framework_error_kind_t::deadline_exceeded, request_result->error_kind ());
    auto send_deadline = std::async (std::launch::async, [&] {
        auto &client = entered_a ? client_b : client_a;
        return client.send_to_spot ("same-attempt", traced_event_t{1})
          .instance_spot ("gated-player")
          .in_mesh ("creating-follow")
          .async ()
          .result_for (2s);
    });
    EXPECT_EQ (std::future_status::timeout, send_deadline.wait_for (650ms));
    gate_a->release ();
    gate_b->release ();
    const auto send_result = send_deadline.get ();
    ASSERT_TRUE (send_result.has_value ());
    ASSERT_TRUE (*send_result) << (send_result->error () ? send_result->error ()->what () : "");
    const auto first_result = first.get ();
    const auto second_result = second.get ();
    ASSERT_TRUE (first_result.has_value ());
    ASSERT_TRUE (*first_result) << (first_result->error () ? first_result->error ()->what () : "");
    ASSERT_TRUE (second_result.has_value ());
    ASSERT_TRUE (*second_result) << (second_result->error () ? second_result->error ()->what ()
                                                             : "");
    EXPECT_EQ (9, first_result->value ().value);
    EXPECT_EQ (9, second_result->value ().value);
    EXPECT_EQ (1, initializations_a + initializations_b);
}

// Spot address messaging §5: a request completes terminal-once. A fence refusal
// that failed admission is already the caller's terminal, so the operation's later
// physical terminal ends the operation instead of continuing as cold activation.
TEST (ZLinkFrameworkInstanceSpotActivation, FenceRefusalAfterPublicTerminalDoesNotColdActivate)
{
    namespace messaging = zlink::framework::runtime::messaging;
    using zlink::framework::framework_error_kind_t;
    using zlink::framework::runtime::spot_address_t;

    class missing_after_invalidate_resolver_t final
        : public zlink::framework::runtime::spot_address_resolver_t
    {
      public:
        zlink::framework::task_t<std::optional<spot_address_t>>
        resolve_spot_address (std::string, std::string) override
        {
            if (!cached)
                ++authority_reads;
            return zlink::framework::task_t<std::optional<spot_address_t>> (
              zlink::framework::result_t<std::optional<spot_address_t>>::success (cached));
        }

        void invalidate_spot_address (std::string_view) override { cached.reset (); }

        void invalidate_all_routes_after_store_recovery () override { cached.reset (); }

        std::optional<spot_address_t> cached;
        std::atomic<int> authority_reads{0};
    };

    const messaging::request_failure_mapper_t mapper;
    const auto refusal = *mapper.target_failure_reply (
      framework_error_kind_t::unavailable,
      static_cast<std::uint32_t> (
        zlink::framework::runtime::protocol::framework_error_code::spotMoving));
    const auto refused = std::make_exception_ptr (mapper.reply_header_exception (
      refusal.terminal_result, refusal.failure_code, "Instance Spot request"));

    zlink::framework::serializer_registry_t serializers;
    zlink::framework::zlink_builder_t builder = zlink::framework::test::runtime_failure_builder ();
    auto runtime = zlink::framework::detail::channel_runtime_t::from (builder.message_bus ());
    runtime.bind_serializers (serializers);
    const auto resolver = std::make_shared<missing_after_invalidate_resolver_t> ();
    resolver->cached =
      spot_address_t{"gamequest", zlink::routing_id_t::from ("quest-mission"), "player-alice", 7};
    runtime.bind_spot_address_resolver (resolver);
    zlink::framework::task_completion_source_t<zlink::message_t> physical_reply;
    std::atomic<int> activations{0};
    runtime.bind_instance_spot_activator (
      [] (const auto &, const auto &, const auto &, const auto &, auto, auto, const auto &,
          std::chrono::system_clock::time_point)
        -> zlink::framework::task_t<zlink::framework::result_t<void>> {
          co_return zlink::framework::result_t<void>::failure (
            framework_error_kind_t::internal_failure, "unused one-way activation");
      },
      [&] (const auto &, const auto &, const auto &, std::string, std::type_index, auto,
           std::chrono::milliseconds, auto) -> zlink::framework::request_task_t<zlink::message_t> {
          if (activations++ != 0)
              return zlink::framework::request_task_t<zlink::message_t> (
                zlink::framework::result_t<zlink::message_t>::success (
                  zlink::framework::detail::encoded_payload_to_raw (
                    serializers.get<reply_t> ().serialize (reply_t{9}))));
          // The owner refused the fence before admission; the physical reply stays open.
          auto admitted = std::make_shared<zlink::framework::task_completion_source_t<void>> ();
          admitted->complete (zlink::framework::detail::result_access_t::failure<void> (refused));
          return zlink::framework::request_task_t<zlink::message_t> (physical_reply.task (),
                                                                     admitted);
      });

    auto pending = builder.route_client (serializers)
                     .request_to_spot ("player-alice", request_t{1})
                     .instance_spot ("player-quest")
                     .async<reply_t> ();
    const auto reply = pending.result ();
    ASSERT_FALSE (reply);
    EXPECT_EQ (framework_error_kind_t::unavailable, reply.error_kind ());
    physical_reply.complete (
      zlink::framework::detail::result_access_t::failure<zlink::message_t> (refused));
    // Waits for the operation's own terminal (no sleep).
    (void) zlink::framework::detail::request_task_access_t::physical_reply (pending).result ();
    EXPECT_EQ (1, activations.load ()) << "cold activation ran after the public terminal";
    EXPECT_EQ (0, resolver->authority_reads.load ());
    EXPECT_FALSE (resolver->cached) << "the refused route is invalidated for the next call";
}

TEST (ZLinkFrameworkInstanceSpotActivation, RetiredOwnerRequestCompletesWithUnavailableTerminal)
{
    namespace host = zlink::framework::runtime::host;
    namespace messaging = zlink::framework::runtime::messaging;

    zlink::framework::serializer_registry_t serializers;
    zlink::framework::zlink_builder_t builder = zlink::framework::test::runtime_failure_builder ();
    auto mesh = builder.add_route_mesh ("retired-owner");
    auto runtime = zlink::framework::detail::spot_node_runtime_t::from (builder, "retired-owner");
    ASSERT_TRUE (runtime);
    zlink::framework::detail::channel_runtime_t::from (builder.message_bus ())
      .bind_serializers (serializers);
    runtime->set_route_client (builder.route_client (serializers));

    zlink::framework::service_collection_t services;
    services.add_singleton<zlink::framework::detail::actor_gateway_runtime_t> ();
    auto provider = services.build_provider ();

    const auto reply_host = std::make_shared<host::public_host_runtime_t> (host::host_options_t{
      .mesh = {.descriptor = {.mesh_name = "retired-owner",
                              .node_routing_id =
                                zlink::routing_id_t::from ("retired-owner-reply").to_bytes (),
                              .lifecycle_generation = 1,
                              .descriptor_revision = 1,
                              .advertised_endpoint = "tcp://127.0.0.1:0"},
               .runtime_failures =
                 std::make_shared<zlink::framework::runtime::runtime_failure_collector_t> ()}});
    std::vector<zlink::message_t> reply_parts;
    host::receive_record_t record{
      .kind = host::record_kind_t::spot_request,
      .domain = host::ready_domain_t::application,
      .spot_route =
        zlink::framework::runtime::protocol::spot_route_fence_t{"retired-spot", 1, {}, 1, 1, 1}};
    record.reply_token.host = reply_host;
    record.reply_token.local_reply = [&reply_parts] (const std::vector<zlink::message_t> &parts) {
        reply_parts = parts;
        return true;
    };
    const host::ready_record_t owner{.owner_kind = host::owner_kind_t::spot,
                                     .domain = host::ready_domain_t::application,
                                     .spot_id = "retired-spot"};
    messaging::envelope_codec_t codec;
    auto encoded = codec.encode_parts (
      messaging::envelope_header_t{.kind = messaging::message_kind_t::request,
                                   .channel_name = "retired-owner",
                                   .message_name = traced_request_t::packet_name,
                                   .correlation_id = "retired-request"},
      traced_request_t{7}, serializers);
    auto request_parts = std::move (encoded).take_items ();

    EXPECT_TRUE (runtime->dispatch_mesh_record (
      owner, record, request_parts,
      zlink::framework::runtime::decode_mesh_record_header (record, request_parts, false).value (),
      provider, serializers));
    ASSERT_EQ (2u, reply_parts.size ());
    const auto reply_header = codec.decode_header (messaging::message_parts_t (reply_parts));
    ASSERT_TRUE (reply_header);
    EXPECT_EQ (messaging::message_kind_t::error, reply_header.value ().kind);
    EXPECT_EQ ("unavailable", reply_header.value ().error_code.value_or (""));
    EXPECT_EQ ("Spot route owner is no longer registered",
               reply_header.value ().error_message.value_or (""));
    /* Framework-generated route errors carry the zlink.origin=framework
     * marker so callers can tell them apart from application errors. */
    const auto &reply_metadata = reply_header.value ().metadata;
    const auto origin = reply_metadata.find ("zlink.origin");
    ASSERT_NE (origin, reply_metadata.end ());
    EXPECT_EQ ("framework", origin->second);
    EXPECT_TRUE (messaging::has_framework_origin (reply_metadata));
}
} // namespace
