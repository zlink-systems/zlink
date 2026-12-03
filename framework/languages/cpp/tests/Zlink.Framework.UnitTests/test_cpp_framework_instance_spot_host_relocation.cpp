/* SPDX-License-Identifier: Elastic-2.0 */
#include "../support/instance_spot_activation_messages.hpp"
#include "../support/scope_exit.hpp"
#include "../support/spot_host_relocation_fixture.hpp"
#include "runtime/channels/channel_runtime.hpp"
#include "runtime/diagnostics/dispatch_options_access.hpp"
#include "runtime/locations/authority_key_codec.hpp"
#include "runtime/locations/in_memory_store_providers.hpp"
#include "runtime/locations/relocation_authority_payload.hpp"
#include "runtime/locations/relocation_completion_store.hpp"
#include "runtime/locations/store_location_resolvers.hpp"
#include "runtime/mesh/raw_mesh_node_owner.hpp"
#include "runtime/messaging/client_call_codec.hpp"
#include "runtime/spots/instance_spot_application.hpp"
#include "runtime/spots/spot_runtime.hpp"
#include <zlink/Contracts/Core/context.hpp>
#include <zlink/Contracts/Eventing/poller.hpp>
#include <zlink/Contracts/Messaging/operation_contracts.hpp>
#include <zlink/Contracts/Sockets/routed_socket_contracts.hpp>
#include <zlink/framework.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

namespace
{
namespace fw = zlink::framework;
namespace stateful = fw::runtime::stateful;
namespace wire = fw::runtime::protocol;
namespace messaging = fw::runtime::messaging;
using namespace framework_instance_spot_activation_fixture;
using namespace std::chrono_literals;

constexpr auto mesh_name = "instance-host-relocation";
constexpr auto stable_type = "player-quest";
constexpr auto source_rid = "instance-source";
constexpr auto target_rid = "instance-target";
constexpr auto spot_id = "instance-alice";
using fw::test::spot_host_relocation::host_t;
using fw::test::spot_host_relocation::observe;
using fw::test::spot_host_relocation::wait_budget;

// RouteClient assigns an operation per submission. Exercise an exact wire retry through
// a public binding peer so both submissions can carry the same operation identity.
class ready_request_peer_t
{
  public:
    void start (fw::location_repository_t &store)
    {
        _socket.set_routing_id (_rid);
        _socket.options ().linger (0ms);
        _socket.bind ("tcp://127.0.0.1:*");
        const auto lease = store.claim_owner_lease (_rid.to_string (), 15s).result ().value ();
        const auto &owner = std::get<fw::owner_lease_claimed_t> (lease).token;
        const auto nodes = store.list_mesh_nodes (mesh_name).result ().value ();
        const auto endpoint = _socket.options ().last_endpoint ();
        fw::runtime::mesh::service_node_descriptor_t hello{
          .mesh_name = mesh_name,
          .node_routing_id = _rid.to_bytes (),
          .lifecycle_generation = 1,
          .descriptor_revision = 1,
          .advertised_endpoint = endpoint,
          .state = fw::runtime::mesh::service_node_state_t::serving,
          .object_role = fw::runtime::mesh::service_object_role_t::client};
        const fw::mesh_node_descriptor_t location{.mesh_name = mesh_name,
                                                  .rid = _rid,
                                                  .lifecycle_generation =
                                                    hello.lifecycle_generation,
                                                  .descriptor_revision = hello.descriptor_revision,
                                                  .endpoint = endpoint,
                                                  .object_role = fw::object_role_t::client,
                                                  .state = fw::framework_runtime_state_t::serving,
                                                  .security_identity = hello.security_identity,
                                                  .owner_id = owner.owner_id,
                                                  .lease_generation = owner.lease_generation};
        ASSERT_EQ (store.update_mesh_node (location, fw::location_write_intent_t::new_claim)
                     .result ()
                     .value ()
                     .status,
                   fw::location_write_status_t::stored);

        zlink::poller_t poller;
        poller.add (_socket, zlink::poll_event_flag_t::pollroute, 1);
        ASSERT_EQ (nodes.items.size (), 2u);
        for (const auto &node : nodes.items) {
            _socket.options ().connect_routing_id (node.rid);
            _socket.connect (node.endpoint);
            ASSERT_TRUE (observe ([&] {
                zlink::poll_event_t event;
                (void) poller.wait (&event, 1, 0ms);
                return std::ranges::any_of (_socket.routes_snapshot (), [&] (const auto &route) {
                    return route.routing_id == node.rid && route.route_generation != 0;
                });
            }));
            auto frame = zlink::message_t::from (
              wire::encode_route_mesh_admission (wire::command::admit, hello));
            _socket.send (node.rid).message (frame).submit ();
        }
    }

    std::vector<zlink::message_t> request (const fw::authority_snapshot_t &authority)
    {
        const auto &placement = authority.allocation.target;
        const auto peer = zlink::routing_id_t::from (std::string (placement.node_rid.value ()));
        const wire::instance_spot_activation_header_t header{
          .target = {.target_node_routing_id = peer.to_bytes (),
                     .target_node_generation = placement.node_lifecycle_generation,
                     .spot_id = spot_id,
                     .object_generation = authority.object_generation,
                     .authority_owner_generation = authority.authority_owner_generation,
                     .owner_id = authority.owner.owner_id,
                     .owner_lease_generation =
                       static_cast<std::uint64_t> (authority.owner.lease_generation),
                     .store_version = authority.store_version,
                     .instance_intent = true},
          .source_node_generation = 1,
          .source_node_routing_id = _rid.to_bytes (),
          .request = true,
          .operation = {17, 29},
          .reply_route_id = reply_route};
        auto encoded =
          zlink::message_t::from (wire::encode_instance_spot_activation_header (header));
        auto body = wire::encode_application_payload_message (
          messaging::encode_instance_spot_application ({.kind = messaging::message_kind_t::request,
                                                        .message_name = request_t::packet_name,
                                                        .content_type = "application/json"},
                                                       zlink::message_t::from (R"({"value":0})")));
        return _socket.request (peer)
          .message (encoded)
          .message (body)
          .timeout (wait_budget)
          .submit ();
    }

    static constexpr std::uint64_t reply_route = 31;

  private:
    zlink::context_t _context;
    zlink::router_socket_t _socket{_context};
    zlink::routing_id_t _rid = zlink::routing_id_t::from ("instance-retry-peer");
};

class counted_location_store_t final : public fw::location_store_t
{
  public:
    fw::task_t<fw::store_read_result_t> read (fw::store_key_t key) override
    {
        if (key.value == authority_key.value)
            authority_reads.fetch_add (1, std::memory_order_relaxed);
        return inner.read (std::move (key));
    }

    fw::task_t<fw::store_write_result_t> write (fw::store_write_request_t request) override
    {
        if (pause_target_commit && std::ranges::any_of (request.mutations, [] (const auto &entry) {
                const auto *put = std::get_if<fw::store_put_t> (&entry);
                return put
                       && put->key.value.starts_with (
                         fw::runtime::relocation_completion::key_prefix);
            }))
            return write_after_preserve (std::move (request));
        if (remove_after_prepared && !prepared_authority_removed.load ()
            && std::ranges::any_of (request.mutations, [this] (const auto &mutation) {
                   const auto *put = std::get_if<fw::store_put_t> (&mutation);
                   if (!put || put->key.value != authority_key.value)
                       return false;
                   const auto record = nlohmann::json::parse (put->bytes);
                   const auto aggregate = record.find ("aggregate");
                   if (aggregate == record.end ())
                       return false;
                   const auto relocation = aggregate->find ("relocation");
                   return relocation != aggregate->end ()
                          && relocation->value ("phase", "") == "prepared";
               }))
            return write_prepared_then_remove (std::move (request));
        return inner.write (std::move (request));
    }

    fw::task_t<fw::store_scan_result_t> scan (fw::store_scan_request_t request) override
    {
        return inner.scan (std::move (request));
    }

    fw::task_t<fw::store_write_result_t> remove_owner_lease (const std::string &owner_id)
    {
        fw::store_write_request_t remove;
        remove.mutations.emplace_back (
          fw::store_delete_t{{std::string ("owner-lease") + '\0' + owner_id}});
        return inner.write (std::move (remove));
    }

    std::atomic<unsigned> authority_reads{0};
    bool pause_target_commit = false;
    fw::task_completion_source_t<void> target_commit_waiting;
    fw::task_completion_source_t<void> release_target_commit;
    fw::task_completion_source_t<bool> target_commit_applied;
    bool remove_after_prepared = false;
    std::atomic<bool> prepared_authority_removed{false};

  private:
    fw::task_t<fw::store_write_result_t> write_after_preserve (fw::store_write_request_t request)
    {
        target_commit_waiting.complete (fw::result_t<void>::success ());
        co_await release_target_commit.task ();
        auto result = co_await inner.write (std::move (request));
        target_commit_applied.complete (
          fw::result_t<bool>::success (std::holds_alternative<fw::store_write_applied_t> (result)));
        co_return std::move (result);
    }

    fw::task_t<fw::store_write_result_t>
    write_prepared_then_remove (fw::store_write_request_t request)
    {
        auto result = co_await inner.write (std::move (request));
        if (const auto *applied = std::get_if<fw::store_write_applied_t> (&result)) {
            for (const auto &put : applied->put_versions) {
                if (put.key.value != authority_key.value)
                    continue;
                // Target receives a successful Prepared CAS. Its commit and source
                // settlement then see the missing authority.
                fw::store_write_request_t remove;
                remove.conditions.emplace_back (
                  fw::store_version_condition_t{authority_key, put.version});
                remove.mutations.emplace_back (fw::store_delete_t{authority_key});
                const auto removed = co_await inner.write (std::move (remove));
                prepared_authority_removed =
                  std::holds_alternative<fw::store_write_applied_t> (removed);
                break;
            }
        }
        co_return std::move (result);
    }

    // The location repository passes a NUL-delimited authority preimage to the Store.
    const fw::store_key_t authority_key{
      std::string (std::string_view{"authority\0spot\0", sizeof ("authority\0spot\0") - 1})
      + spot_id};
    fw::runtime::in_memory_location_store_t inner;
};

class instance_t final : public fw::instance_spot_t
{
  public:
    instance_t (fw::instance_spot_context_t context, std::atomic<unsigned> &restores) :
        restores (restores), _context (std::move (context))
    {
    }
    fw::instance_spot_context_t &context () noexcept override { return _context; }
    const fw::instance_spot_context_t &context () const noexcept override { return _context; }

    void configure () override
    {
        _context.handlers ().add_handler<&instance_t::add> ();
        _context.handlers ().add_handler<&instance_t::read> ();
    }

    fw::task_t<void> on_closing (const fw::spot_closing_context_t &, std::stop_token) override
    {
        if (closing)
            co_await closing ();
    }

    std::function<fw::task_t<void> ()> closing;
    std::function<fw::task_t<void> ()> restoring;

    void add (fw::message_context_t &context, const event_t &event)
    {
        value = value * 10 + event.value;
        if (context.metadata.find ("relay") == "send")
            ++tagged_sends;
        ++sends;
    }
    reply_t read (fw::message_context_t &context, const request_t &)
    {
        if (context.metadata.find ("relay") == "request")
            ++tagged_requests;
        ++requests;
        return {value};
    }

    std::atomic<unsigned> sends = 0;
    std::atomic<unsigned> requests = 0;
    std::atomic<unsigned> tagged_sends = 0;
    std::atomic<unsigned> tagged_requests = 0;

    int value = 0;
    std::atomic<unsigned> &restores;

  private:
    fw::instance_spot_context_t _context;
};

class instance_adapter_t final : public fw::spot_relocation_adapter_t<instance_t>
{
  public:
    fw::task_t<std::vector<std::byte>> capture (instance_t &spot, std::stop_token) override
    {
        co_return std::vector<std::byte>{static_cast<std::byte> (spot.value)};
    }

    fw::task_t<void>
    restore (instance_t &spot, std::vector<std::byte> state, std::stop_token) override
    {
        if (spot.restoring)
            co_await spot.restoring ();
        spot.value = std::to_integer<int> (state.at (0));
        ++spot.restores;
        co_return;
    }
};

struct temporary_flow_files_t
{
    std::vector<std::filesystem::path> paths;
    ~temporary_flow_files_t ()
    {
        if (::testing::Test::HasFailure ())
            return;
        for (const auto &path : paths) {
            std::error_code error;
            std::filesystem::remove (path, error);
        }
    }
};

class InstanceSpotHostRelocation : public ::testing::Test
{
  protected:
    void configure (host_t &host, const char *rid)
    {
        auto &options = host.app.add_zlink_framework ();
        options.add_location_store (locations);
        options.add_relocation_store (relocations);
        options.configure_locations ().owner_lease_renew_interval = 10ms;
        options.configure_locations ().owner_lease_fencing_margin = 1ms;
        auto &dispatch =
          options.configure_dispatch ().message_flow (fw::message_flow_log_mode_t::normal);
        if (std::string_view (rid) == target_rid) {
            fw::detail::dispatch_options_access_t::set_observer_for_tests (
              dispatch, [this] (const fw::message_flow_event_t &event) {
                  if (observe_target_flow)
                      observe_target_flow (event);
                  if (event.outcome == fw::message_flow_outcome_t::admitted
                      && event.spot_id == spot_id) {
                      if (event.message_kind == fw::dispatch_message_kind_t::send)
                          ++target_admitted_sends;
                      if (event.message_kind == fw::dispatch_message_kind_t::request)
                          ++target_admitted_requests;
                  }
                  if (event.outcome != fw::message_flow_outcome_t::reply_received
                      || event.target_rid != source_rid)
                      return;
                  const auto failure = fw::detail::framework_error (event.exception);
                  if (failure && failure->kind () == fw::framework_error_kind_t::unavailable)
                      ++unavailable_replies;
              });
        }
        static std::atomic<std::uint64_t> next_flow{0};
        const auto unique =
          std::chrono::steady_clock::now ().time_since_epoch ().count () + next_flow.fetch_add (1);
        const auto flow =
          std::filesystem::temp_directory_path ()
          / ("zlink-instance-host-relocation-" + std::to_string (unique) + "-" + rid + ".flow");
        flow_paths.paths.push_back (flow);
        host.app.logging ().use_file (flow.string ());
        options.add_route_mesh (mesh_name)
          .set_object_role (fw::object_role_t::server)
          .set_routing_id (zlink::routing_id_t::from (rid))
          .listen ("tcp://127.0.0.1:0")
          .add_instance_spot_factory<instance_t> (
            stable_type,
            [this, rid] (fw::instance_spot_context_t context) {
                auto spot = std::make_shared<instance_t> (std::move (context), restores);
                if (std::string_view (rid) == source_rid) {
                    source_spot = spot;
                } else {
                    ++target_activations;
                    spot->restoring = restoring;
                    target_spot = spot;
                }
                return spot;
            },
            [] (auto &factory) { factory.template preserve_state_with<instance_adapter_t> (); });
    }

    void start_source ()
    {
        configure (source, source_rid);
        ASSERT_TRUE (source.start ());
        auto services = source.app.advanced ().services ().build_provider ();
        auto client = source.app.advanced ().zlink ().route_client (
          services.get_required<fw::serializer_registry_t> ());
        const auto activated = client.request_to_spot (spot_id, request_t{})
                                 .instance_spot (stable_type)
                                 .timeout (wait_budget)
                                 .async<reply_t> ()
                                 .result ();
        ASSERT_TRUE (activated) << (activated.error () ? activated.error ()->what () : "");
        ASSERT_EQ (activated.value ().value, 0);
        ASSERT_TRUE (source_spot);
    }

    void start_target ()
    {
        configure (target, target_rid);
        ASSERT_TRUE (target.start ());
        auto services = source.app.advanced ().services ().build_provider ();
        auto &routes = services.get_required<fw::route_mesh_runtime_t> ();
        ASSERT_TRUE (observe ([&] { return routes.snapshot (mesh_name).ready_peer_count == 1; }));
    }

    fw::authority_read_result_t read_authority ()
    {
        auto services = source.app.advanced ().services ().build_provider ();
        return services.get_required<fw::location_repository_t> ()
          .read_authority (fw::runtime::spot_authority_key (spot_id))
          .result ()
          .value ();
    }

    void check_ready_command_during_restore (bool commit, bool relay_send, bool reject_request);

    void relocate ()
    {
        const auto moved = source.app
                             .relocate ({.mode = fw::relocation_mode_t::planned_maintenance,
                                         .deadline = wait_budget})
                             .result ();
        ASSERT_TRUE (moved);
        ASSERT_EQ (moved.value ().outcome, fw::relocation_outcome_t::relocated)
          << "reason=" << static_cast<int> (moved.value ().reason);
    }

    std::atomic<unsigned> restores = 0;
    std::atomic<unsigned> target_activations = 0;
    std::atomic<unsigned> unavailable_replies = 0;
    std::atomic<unsigned> target_admitted_sends = 0;
    std::atomic<unsigned> target_admitted_requests = 0;
    std::function<fw::task_t<void> ()> restoring;
    std::function<void (const fw::message_flow_event_t &)> observe_target_flow;
    std::shared_ptr<instance_t> source_spot;
    std::shared_ptr<instance_t> target_spot;
    std::shared_ptr<counted_location_store_t> locations =
      std::make_shared<counted_location_store_t> ();
    std::shared_ptr<fw::runtime::in_memory_relocation_store_t> relocations =
      std::make_shared<fw::runtime::in_memory_relocation_store_t> ();
    temporary_flow_files_t flow_paths;
    host_t source;
    host_t target;
};

void InstanceSpotHostRelocation::check_ready_command_during_restore (bool commit,
                                                                     bool relay_send,
                                                                     bool reject_request)
{
    auto restore_started = std::make_shared<fw::task_completion_source_t<void>> ();
    auto restore_result = std::make_shared<fw::task_completion_source_t<void>> ();
    restoring = [restore_started, restore_result] () -> fw::task_t<void> {
        restore_started->complete (fw::result_t<void>::success ());
        co_await restore_result->task ();
    };
    locations->pause_target_commit = true;
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());
    fw::test::scope_exit_t release ([&] {
        restore_result->complete (fw::result_t<void>::success ());
        locations->release_target_commit.complete (fw::result_t<void>::success ());
    });

    auto services = target.app.advanced ().services ().build_provider ();
    auto client = target.app.advanced ().zlink ().route_client (
      services.get_required<fw::serializer_registry_t> ());
    const auto send = [&] (int value, bool tagged = false) {
        auto call = client.send_to_spot (spot_id, event_t{value});
        if (tagged)
            call.metadata ("relay", "send");
        return call.instance_spot (stable_type).async ().result ();
    };
    const auto read = [&] (bool tagged = false) {
        auto call = client.request_to_spot (spot_id, request_t{});
        if (tagged)
            call.metadata ("relay", "request");
        return call.instance_spot (stable_type).timeout (wait_budget).async<reply_t> ();
    };
    ASSERT_TRUE (send (1));
    const auto seed = read ().result ();
    ASSERT_TRUE (seed) << (seed.error () ? seed.error ()->what () : "");
    ASSERT_EQ (seed.value ().value, 1);
    const auto source_sends = source_spot->sends.load ();
    const auto source_requests = source_spot->requests.load ();
    std::optional<ready_request_peer_t> wire_retry;
    if (commit && reject_request) {
        wire_retry.emplace ();
        ASSERT_NO_FATAL_FAILURE (
          wire_retry->start (services.get_required<fw::location_repository_t> ()));
    }

    const auto runtime =
      fw::detail::spot_node_runtime_t::from (source.app.advanced ().zlink (), mesh_name);
    auto native = runtime->native_node ();
    const auto owner = native->objects ().find (stateful::object_kind_t::instance_spot, spot_id);
    ASSERT_TRUE (owner);
    auto relocation = source.app.relocate (
      {.mode = fw::relocation_mode_t::planned_maintenance, .deadline = commit ? wait_budget : 2s});
    ASSERT_TRUE (observe ([&] { return restore_started->task ().await_ready (); }));
    const auto sealed = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_TRUE (send (2));
    ASSERT_TRUE (observe ([&] {
        return native->objects ().pending (*owner, stateful::turn_domain_t::application) == 1;
    }))
      << "Ready send did not enter the source ingress hold";
    auto reply = read ();
    ASSERT_TRUE (observe ([&] {
        return native->objects ().pending (*owner, stateful::turn_domain_t::application) == 2;
    }))
      << "Ready request did not enter the source ingress hold";
    EXPECT_FALSE (reply.await_ready ());

    restore_result->complete (fw::result_t<void>::success ());
    // The CAS includes the pre-boundary request's reply row. Pause it after
    // the target has verified cutover, with the source still owning the Spot.
    ASSERT_TRUE (observe ([&] { return locations->target_commit_waiting.task ().await_ready (); }));
    ASSERT_EQ (restores.load (), 1u);
    const auto staged_sends = target_admitted_sends.load ();
    const auto staged_requests = target_admitted_requests.load ();
    ASSERT_EQ (staged_sends, 1u);
    ASSERT_EQ (staged_requests, 1u);

    if (relay_send)
        ASSERT_TRUE (send (3, true));
    auto rejected_reply = reject_request ? std::optional{read (true)} : std::nullopt;
    if (relay_send) {
        ASSERT_TRUE (observe ([&] { return target_admitted_sends.load () == staged_sends + 1u; }))
          << "The target attempt must accept the Ready send before owner CAS";
    }
    if (rejected_reply) {
        const auto rejected = rejected_reply->result_for (wait_budget);
        ASSERT_TRUE (rejected && !*rejected && rejected->error ()
                     && rejected->error ()->kind () == fw::framework_error_kind_t::unavailable);
    }
    if (wire_retry) {
        const auto original = wire_retry->request (sealed);
        ASSERT_EQ (original.size (), 1u);
        const auto terminal = wire::decode_reply_header (wire::message_bytes (original.front ()));
        EXPECT_EQ (terminal.correlation, ready_request_peer_t::reply_route);
        EXPECT_EQ (
          messaging::request_failure_mapper_t{}
            .reply_header_exception (terminal.terminal_result, terminal.failure_code, "wire retry")
            .kind (),
          fw::framework_error_kind_t::unavailable);
    }
    ASSERT_TRUE (target_spot);
    std::this_thread::sleep_for (100ms);
    EXPECT_EQ (native->objects ().pending (*owner, stateful::turn_domain_t::application),
               relay_send ? 3u : 2u)
      << "The source must retain the Ready send until authority settles";
    EXPECT_EQ (target_admitted_sends.load (), staged_sends + (relay_send ? 1u : 0u))
      << "The target attempt must admit exactly the expected Ready sends before owner CAS";
    EXPECT_EQ (target_admitted_requests.load (), staged_requests);
    EXPECT_FALSE (reply.await_ready ());
    EXPECT_EQ (target_spot->sends.load (), 0u);
    EXPECT_EQ (target_spot->requests.load (), 0u);
    if (commit)
        locations->release_target_commit.complete (fw::result_t<void>::success ());
    const auto moved = relocation.result_for (wait_budget);
    ASSERT_TRUE (moved && *moved);
    ASSERT_EQ (moved->value ().outcome,
               commit ? fw::relocation_outcome_t::relocated : fw::relocation_outcome_t::blocked);
    if (!commit)
        locations->release_target_commit.complete (fw::result_t<void>::success ());
    const auto received = reply.result ();
    ASSERT_TRUE (received) << (received.error () ? received.error ()->what () : "");
    EXPECT_EQ (received.value ().value, 12);
    const auto &reply_owner = commit ? target_spot : source_spot;
    if (relay_send)
        EXPECT_TRUE (observe ([&] { return reply_owner->tagged_sends.load () == 1u; }));
    EXPECT_EQ (source_spot->sends.load (), source_sends + (commit ? 0u : (relay_send ? 2u : 1u)));
    EXPECT_EQ (source_spot->requests.load (), source_requests + (commit ? 0u : 1u));
    EXPECT_EQ (target_spot->sends.load (), commit ? (relay_send ? 2u : 1u) : 0u);
    EXPECT_EQ (target_spot->requests.load (), commit ? 1u : 0u);
    EXPECT_EQ (reply_owner->tagged_sends.load (), relay_send ? 1u : 0u);
    EXPECT_EQ (source_spot->tagged_requests.load (), 0u);
    EXPECT_EQ (target_spot->tagged_requests.load (), 0u);
    EXPECT_EQ (unavailable_replies.load (), reject_request ? 1u : 0u);
    const auto current = std::get<fw::authority_snapshot_t> (read_authority ());
    EXPECT_EQ (current.allocation.target.node_rid.value (), commit ? target_rid : source_rid);
    if (commit && reject_request) {
        const auto retry = read (true).result ();
        ASSERT_TRUE (retry) << (retry.error () ? retry.error ()->what () : "");
        EXPECT_EQ (retry.value ().value, relay_send ? 123 : 12);
        EXPECT_EQ (target_spot->tagged_requests.load (), 1u);
        ASSERT_TRUE (wire_retry);
        const auto replay = wire_retry->request (current);
        ASSERT_EQ (replay.size (), 2u);
        const auto terminal = wire::decode_reply_header (wire::message_bytes (replay.front ()));
        EXPECT_EQ (terminal.correlation, ready_request_peer_t::reply_route);
        EXPECT_EQ (terminal.terminal_result, 0u);
        EXPECT_EQ (target_spot->requests.load (), 3u);
    }
    if (!commit) {
        EXPECT_TRUE (current.same_incarnation (sealed));
        EXPECT_NE (current.store_version, sealed.store_version);
        const auto applied = locations->target_commit_applied.task ().result_for (wait_budget);
        ASSERT_TRUE (applied && *applied);
        EXPECT_FALSE (applied->value ());
        const auto after = read ().result ();
        ASSERT_TRUE (after);
        EXPECT_EQ (after.value ().value, 123);
    }
}

TEST_F (InstanceSpotHostRelocation, RelaysReadySendAfterSourceSeal)
{
    check_ready_command_during_restore (true, true, false);
}

TEST_F (InstanceSpotHostRelocation, RejectsReadyRequestAfterSourceSeal)
{
    check_ready_command_during_restore (true, false, true);
}

TEST_F (InstanceSpotHostRelocation, ResumesReadyCommandsAfterSourcePreserve)
{
    check_ready_command_during_restore (false, true, true);
}

TEST_F (InstanceSpotHostRelocation, RequestsTheRestoredReadyInstance)
{
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());

    auto services = target.app.advanced ().services ().build_provider ();
    auto client = target.app.advanced ().zlink ().route_client (
      services.get_required<fw::serializer_registry_t> ());
    const auto request = [&] {
        return client.request_to_spot (spot_id, request_t{})
          .instance_spot (stable_type)
          .timeout (wait_budget)
          .async<reply_t> ()
          .result ();
    };
    ASSERT_TRUE (client.send_to_spot (spot_id, event_t{7}).async ().result ());
    const auto seeded = request ();
    ASSERT_TRUE (seeded) << (seeded.error () ? seeded.error ()->what () : "");
    ASSERT_EQ (seeded.value ().value, 7);
    ASSERT_NO_FATAL_FAILURE (relocate ());

    const auto authority = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_EQ (authority.allocation.target.node_rid.value (), target_rid);
    ASSERT_EQ (restores.load (), 1u);
    ASSERT_TRUE (target_spot);
    const auto restored = target_spot;
    const auto reply = request ();
    ASSERT_TRUE (reply) << (reply.error () ? reply.error ()->what () : "") << " failure_code="
                        << (reply.error () ? fw::detail::failure_code (*reply.error ()) : 0);
    EXPECT_EQ (reply.value ().value, 7);
    EXPECT_EQ (restored->requests.load (), 1u);
    EXPECT_EQ (target_activations.load (), 1u);
    EXPECT_EQ (source_spot->requests.load (), 2u);
}

TEST_F (InstanceSpotHostRelocation, MovesAnInstanceOnlyHost)
{
    ASSERT_NO_FATAL_FAILURE (start_source ());
    const auto before = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_NO_FATAL_FAILURE (start_target ());
    auto services = target.app.advanced ().services ().build_provider ();
    auto &serializers = services.get_required<fw::serializer_registry_t> ();
    auto client = target.app.advanced ().zlink ().route_client (serializers);
    const auto read = [&] {
        return client.request_to_spot (spot_id, request_t{})
          .timeout (wait_budget)
          .async<reply_t> ()
          .result ();
    };
    ASSERT_TRUE (client.send_to_spot (spot_id, event_t{7}).async ().result ());
    const auto seeded = read ();
    ASSERT_TRUE (seeded) << (seeded.error () ? seeded.error ()->what () : "");
    ASSERT_EQ (seeded.value ().value, 7);
    ASSERT_NO_FATAL_FAILURE (relocate ());

    const auto after = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_EQ (after.allocation.target.node_rid.value (), target_rid);
    EXPECT_EQ (after.object_generation, before.object_generation);
    EXPECT_GT (after.authority_owner_generation, before.authority_owner_generation);
    auto application = after;
    fw::runtime::stateful::authority_relocation_payload_codec_t::project_application_payload (
      application);
    const auto ready = fw::runtime::decode_instance_spot_authority_payload (application.payload);
    ASSERT_TRUE (ready);
    EXPECT_EQ (ready->state, fw::runtime::instance_spot_authority_state_t::ready);
    EXPECT_EQ (ready->spot_id, spot_id);
    EXPECT_EQ (ready->stable_type, stable_type);
    EXPECT_EQ (ready->owner_id, after.owner.owner_id);
    EXPECT_EQ (ready->owner_lease_generation, after.owner.lease_generation);
    EXPECT_EQ (ready->node_rid.value (), target_rid);
    EXPECT_EQ (ready->node_generation, after.allocation.target.node_lifecycle_generation);
    EXPECT_EQ (restores.load (), 1u);

    // Submit against the captured fence to exercise packets that were already
    // addressed to the previous owner when the Store changed.
    const auto runtime =
      fw::detail::spot_node_runtime_t::from (target.app.advanced ().zlink (), mesh_name);
    ASSERT_TRUE (runtime);
    const auto native = runtime->native_node ();
    ASSERT_TRUE (native);
    auto &transport = native->transport ();
    const auto caller_spot = native->entry_spot ().spot_id ();
    const auto old_rid = zlink::routing_id_t::from (source_rid).to_bytes ();
    const wire::spot_route_fence_t old_fence{
      spot_id,
      before.object_generation,
      old_rid,
      before.allocation.target.node_lifecycle_generation,
      before.authority_owner_generation,
      static_cast<std::uint64_t> (before.owner.lease_generation)};
    const messaging::client_call_codec_t codec;
    const auto encode = [&]<typename T> (messaging::message_kind_t kind, const T &message) {
        const auto envelope = codec.create_envelope (kind, mesh_name, T::packet_name, wait_budget);
        return codec.encode_envelope_parts (envelope, message, serializers)
          .take_application_payload ();
    };
    const auto sent =
      transport
        .send_to_spot_result (old_rid, caller_spot, old_fence,
                              encode (messaging::message_kind_t::command, event_t{8}))
        .result ();
    ASSERT_TRUE (sent) << (sent.error () ? sent.error ()->what () : "");
    ASSERT_EQ (sent.value (), zlink::submit_result_t::ok);

    using terminal_t = fw::runtime::foundation::operation_terminal_t;
    using response_t = std::pair<terminal_t, fw::result_t<zlink::message_t>>;
    const auto response = std::make_shared<fw::task_completion_source_t<response_t>> ();
    const auto submitted =
      transport
        .request_to_spot (old_rid, caller_spot, old_fence,
                          encode (messaging::message_kind_t::request, request_t{}), wait_budget,
                          [response] (terminal_t terminal, fw::result_t<zlink::message_t> payload) {
                              response->complete (fw::result_t<response_t>::success (
                                {terminal, std::move (payload)}));
                          })
        .result ();
    ASSERT_TRUE (submitted && submitted.value ())
      << (submitted.error () ? submitted.error ()->what () : "");
    const auto received = response->task ().result_for (wait_budget);
    ASSERT_TRUE (received && *received);
    const auto &[terminal, payload] = received->value ();
    ASSERT_EQ (terminal, terminal_t::completed);
    ASSERT_TRUE (payload) << (payload.error () ? payload.error ()->what () : "");
    const auto parts = wire::decode_application_parts (
      wire::decode_application_payload (wire::message_bytes (payload.value ())));
    const auto reply = codec.decode_envelope_reply<reply_t> (messaging::message_parts_t (parts),
                                                             serializers, "Empty Spot reply",
                                                             "Invalid Spot reply", "Spot request");
    ASSERT_TRUE (reply) << (reply.error () ? reply.error ()->what () : "");
    EXPECT_EQ (reply.value ().value, 78);
    const auto late_close = source_spot->context ().close ().result ();
    ASSERT_FALSE (late_close);
    EXPECT_EQ (late_close.error_kind (), fw::framework_error_kind_t::unavailable);
    EXPECT_EQ (
      fw::detail::failure_code (*late_close.error ()),
      static_cast<std::uint32_t> (fw::runtime::protocol::framework_error_code::spotMoving));
    const auto after_close = std::get<fw::authority_snapshot_t> (read_authority ());
    EXPECT_TRUE (after_close.same_incarnation (after));
}

TEST_F (InstanceSpotHostRelocation, RestoresHeldDirectMessagesAndLogicalTimerAfterCommit)
{
    auto restoring_started = std::make_shared<fw::task_completion_source_t<void>> ();
    auto continue_restore = std::make_shared<fw::task_completion_source_t<void>> ();
    restoring = [restoring_started, continue_restore] () -> fw::task_t<void> {
        restoring_started->complete (fw::result_t<void>::success ());
        co_await continue_restore->task ();
    };
    const auto release = std::shared_ptr<void> (nullptr, [continue_restore] (void *) {
        if (!continue_restore->task ().await_ready ())
            continue_restore->complete (fw::result_t<void>::success ());
    });
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());

    const auto source_runtime =
      fw::detail::spot_node_runtime_t::from (source.app.advanced ().zlink (), mesh_name);
    const auto target_runtime =
      fw::detail::spot_node_runtime_t::from (target.app.advanced ().zlink (), mesh_name);
    ASSERT_TRUE (source_runtime);
    ASSERT_TRUE (target_runtime);
    auto source_native = source_runtime->native_node ();
    auto target_native = target_runtime->native_node ();
    const auto owner =
      source_native->objects ().find (stateful::object_kind_t::instance_spot, spot_id);
    ASSERT_TRUE (owner);
    constexpr std::uint64_t next_due = 2000000000000ULL;
    const stateful::logical_timer_t timer{
      .timer_id = 1,
      .due_after_milliseconds = next_due,
      .period_milliseconds = 1000,
      .next_tick_sequence = 2,
      .name = "pulse",
      .handler_type = "test.pulse",
      .overrun_policy = 2,
      .max_catch_up_ticks = 2,
      .last_completed_delivery_index = 1,
      .last_completed_scheduled_index = 1,
      .next_scheduled_at_unix_milliseconds = next_due,
      .pending_ticks = {{2, 2, next_due - 2000, 0}, {3, 3, next_due - 1000, 0}}};
    ASSERT_EQ (source_native->objects ().register_timer (*owner, timer),
               stateful::stateful_error_t::none);

    auto services = target.app.advanced ().services ().build_provider ();
    auto client = target.app.advanced ().zlink ().route_client (
      services.get_required<fw::serializer_registry_t> ());
    ASSERT_TRUE (client.request_to_spot (spot_id, request_t{})
                   .timeout (wait_budget)
                   .async<reply_t> ()
                   .result ());
    const auto moving = source.app.relocate (
      {.mode = fw::relocation_mode_t::planned_maintenance, .deadline = wait_budget});
    ASSERT_TRUE (observe ([&] { return restoring_started->task ().await_ready (); }));
    const auto precommit = std::get<fw::authority_snapshot_t> (read_authority ());
    EXPECT_EQ (precommit.allocation.target.node_rid.value (), source_rid);
    EXPECT_FALSE (target_native->objects ().find (stateful::object_kind_t::instance_spot, spot_id,
                                                  stateful::object_state_t::ready));
    for (int value : {1, 2})
        ASSERT_TRUE (client.send_to_spot (spot_id, event_t{value}).async ().result ());
    ASSERT_TRUE (observe ([&] {
        return source_native->objects ().pending (*owner, stateful::turn_domain_t::application)
               == 2;
    }));

    continue_restore->complete (fw::result_t<void>::success ());
    const auto moved = moving.result ();
    ASSERT_TRUE (moved);
    ASSERT_EQ (moved.value ().outcome, fw::relocation_outcome_t::relocated)
      << "reason=" << static_cast<int> (moved.value ().reason);
    const auto replayed = client.request_to_spot (spot_id, request_t{})
                            .timeout (wait_budget)
                            .async<reply_t> ()
                            .result ();
    ASSERT_TRUE (replayed) << (replayed.error () ? replayed.error ()->what () : "");
    EXPECT_EQ (replayed.value ().value, 12);
    EXPECT_EQ (restores.load (), 1u);
    const auto relocated =
      target_native->objects ().find (stateful::object_kind_t::instance_spot, spot_id);
    ASSERT_TRUE (relocated);
    EXPECT_EQ (target_native->objects ().timers (*relocated),
               std::vector<stateful::logical_timer_t>{timer});
}

TEST_F (InstanceSpotHostRelocation, DoesNotActivateAnInstanceMissingFromTheSourceRegistry)
{
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());
    const auto before = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_EQ (before.allocation.target.node_rid.value (), source_rid);

    const auto source_runtime =
      fw::detail::spot_node_runtime_t::from (source.app.advanced ().zlink (), mesh_name);
    const auto target_runtime =
      fw::detail::spot_node_runtime_t::from (target.app.advanced ().zlink (), mesh_name);
    ASSERT_TRUE (source_runtime);
    ASSERT_TRUE (target_runtime);
    const auto source_native = source_runtime->native_node ();
    const auto target_native = target_runtime->native_node ();
    ASSERT_TRUE (source_native);
    ASSERT_TRUE (target_native);

    // Remove only the native record, leaving the host inventory and Store authority intact.
    const auto owner = source_native->resolve_spot_async (spot_id).result ().value ();
    ASSERT_TRUE (owner);
    const auto [error, removed] = source_native->objects ().close_spot (*owner);
    ASSERT_EQ (error, stateful::stateful_error_t::none);
    ASSERT_TRUE (removed);
    ASSERT_FALSE (source_native->resolve_spot_async (spot_id).result ().value ());
    const auto inventory = source_runtime->read_relocation_units ().result ().value ();
    ASSERT_EQ (inventory.spots.size (), 1u);
    ASSERT_EQ (inventory.spots.front ().spot_id, spot_id);
    ASSERT_EQ (inventory.spots.front ().kind, fw::placement_object_kind_t::instance_spot);
    ASSERT_EQ (inventory.spots.front ().object_generation, before.object_generation);

    const auto moved =
      source.app
        .relocate ({.mode = fw::relocation_mode_t::planned_maintenance, .deadline = wait_budget})
        .result ();
    ASSERT_TRUE (moved);
    EXPECT_EQ (moved.value ().outcome, fw::relocation_outcome_t::blocked);
    EXPECT_EQ (moved.value ().reason, fw::relocation_reason_t::state_incompatible);

    EXPECT_FALSE (target_native->resolve_spot_async (spot_id).result ().value ());
    const auto authority = read_authority ();
    const auto *after = std::get_if<fw::authority_snapshot_t> (&authority);
    ASSERT_TRUE (after);
    EXPECT_TRUE (after->same_incarnation (before));
    EXPECT_EQ (target_activations.load (), 0u);
}

TEST_F (InstanceSpotHostRelocation, SkipsAnInstanceWhoseClosingFenceCommittedFirst)
{
    ASSERT_NO_FATAL_FAILURE (start_source ());
    auto closing_started = std::make_shared<fw::task_completion_source_t<void>> ();
    auto continue_close = std::make_shared<fw::task_completion_source_t<void>> ();
    source_spot->closing = [closing_started, continue_close] () -> fw::task_t<void> {
        closing_started->complete (fw::result_t<void>::success ());
        co_await continue_close->task ();
    };
    const auto release = std::shared_ptr<void> (nullptr, [continue_close] (void *) {
        if (!continue_close->task ().await_ready ())
            continue_close->complete (fw::result_t<void>::success ());
    });
    const auto closing = source_spot->context ().close ();
    ASSERT_TRUE (observe ([&] { return closing_started->task ().await_ready (); }));
    const auto reads_before_observation = locations->authority_reads.load ();
    const auto current = std::get<fw::authority_snapshot_t> (read_authority ());
    ASSERT_TRUE (fw::runtime::decode_instance_closing_state (current.payload));
    const auto reads_after_closing_observed = locations->authority_reads.load ();
    ASSERT_EQ (reads_after_closing_observed, reads_before_observation + 1);

    ASSERT_NO_FATAL_FAILURE (relocate ());
    EXPECT_EQ (locations->authority_reads.load (), reads_after_closing_observed)
      << "relocation must use the authority settlement result instead of rereading Store";
    const auto during_close = std::get<fw::authority_snapshot_t> (read_authority ());
    EXPECT_EQ (during_close.store_version, current.store_version);
    EXPECT_EQ (restores.load (), 0u);

    continue_close->complete (fw::result_t<void>::success ());
    const auto closed = closing.result ();
    ASSERT_TRUE (closed);
    ASSERT_TRUE (closed.value ());
    EXPECT_TRUE (std::holds_alternative<fw::authority_missing_t> (read_authority ()));
}

TEST_F (InstanceSpotHostRelocation, MissingAuthorityDuringSettlementFailsRelocation)
{
    locations->remove_after_prepared = true;
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());
    auto services = target.app.advanced ().services ().build_provider ();
    auto &repository = services.get_required<fw::location_repository_t> ();
    const auto descriptors = repository.list_mesh_nodes (mesh_name).result ();
    ASSERT_TRUE (descriptors);
    const auto &nodes = descriptors.value ().items;
    const auto target_node = std::ranges::find_if (
      nodes, [] (const auto &node) { return node.rid.to_string () == target_rid; });
    ASSERT_NE (target_node, nodes.end ());
    // After checking the source result, let the target discard its staging on lease loss.
    const auto release =
      std::shared_ptr<void> (nullptr, [this, owner_id = target_node->owner_id] (void *) {
          const auto removed = locations->remove_owner_lease (owner_id).result ();
          EXPECT_TRUE (removed
                       && std::holds_alternative<fw::store_write_applied_t> (removed.value ()));
      });

    const auto moved =
      source.app
        .relocate ({.mode = fw::relocation_mode_t::planned_maintenance, .deadline = wait_budget})
        .result ();
    ASSERT_TRUE (moved);
    ASSERT_TRUE (locations->prepared_authority_removed.load ());
    EXPECT_EQ (restores.load (), 1u);
    EXPECT_EQ (moved.value ().outcome, fw::relocation_outcome_t::blocked);
    EXPECT_EQ (moved.value ().reason, fw::relocation_reason_t::relocation_failed);
    EXPECT_EQ (source.app.runtime_state (), fw::framework_runtime_state_t::error);
    EXPECT_TRUE (std::holds_alternative<fw::authority_missing_t> (read_authority ()));
}

class stale_instance_route_t final : public fw::runtime::spot_address_resolver_t
{
  public:
    stale_instance_route_t (fw::runtime::spot_address_resolver_t &authority,
                            fw::runtime::spot_address_t stale) :
        _authority (authority), _stale (std::move (stale))
    {
    }

    fw::task_t<std::optional<fw::runtime::spot_address_t>>
    resolve_spot_address (std::string mesh, std::string spot) override
    {
        if (_stale)
            co_return _stale;
        ++refreshes;
        if (hold_refresh)
            co_await release_refresh.task ();
        co_return co_await _authority.resolve_spot_address (std::move (mesh), std::move (spot),
                                                            true);
    }

    void invalidate_spot_address (std::string_view spot) override
    {
        _stale.reset ();
        _authority.invalidate_spot_address (spot);
    }

    void invalidate_all_routes_after_store_recovery () override
    {
        _authority.invalidate_all_routes_after_store_recovery ();
    }

    std::atomic<unsigned> refreshes{0};
    bool hold_refresh = false;
    fw::task_completion_source_t<void> release_refresh;

  private:
    fw::runtime::spot_address_resolver_t &_authority;
    std::optional<fw::runtime::spot_address_t> _stale;
};

TEST_F (InstanceSpotHostRelocation, InstanceRequestFollowsStaleAuthorityWithOriginalOperation)
{
    struct observation_t
    {
        std::mutex mutex;
        std::vector<std::pair<std::string, std::string>> sends;
        std::vector<std::uint32_t> failures;
    };
    const auto observation = std::make_shared<observation_t> ();
    observe_target_flow = [observation] (const fw::message_flow_event_t &event) {
        if (event.spot_id != spot_id || event.message_kind != fw::dispatch_message_kind_t::request)
            return;
        const std::lock_guard lock (observation->mutex);
        if (event.outcome == fw::message_flow_outcome_t::sent && event.target_rid
            && event.correlation_id)
            observation->sends.emplace_back (*event.target_rid, *event.correlation_id);
        if (event.outcome == fw::message_flow_outcome_t::reply_received) {
            if (const auto error = fw::detail::framework_error (event.exception))
                observation->failures.push_back (fw::detail::failure_code (*error));
        }
    };
    ASSERT_NO_FATAL_FAILURE (start_source ());
    ASSERT_NO_FATAL_FAILURE (start_target ());
    auto services = target.app.advanced ().services ().build_provider ();
    auto &routes = services.get_required<fw::route_mesh_runtime_t> ();
    ASSERT_TRUE (observe ([&] { return routes.snapshot (mesh_name).ready_peer_count == 1; }));
    auto &authority = services.get_required<fw::runtime::store_location_resolvers_t> ();
    auto ready = authority.resolve_spot_address ({}, spot_id, true).result ().value ();
    ASSERT_TRUE (ready);
    ASSERT_EQ (ready->node_rid.to_string (), source_rid);
    auto stale = *ready;
    stale.node_rid = zlink::routing_id_t::from (target_rid);
    const auto runtime =
      fw::detail::spot_node_runtime_t::from (target.app.advanced ().zlink (), mesh_name);
    stale.node_generation =
      runtime->native_node ()->transport ().topology ().local_descriptor ().lifecycle_generation;
    auto channel =
      fw::detail::channel_runtime_t::from (target.app.advanced ().zlink ().message_bus ());
    auto client = target.app.advanced ().zlink ().route_client (
      services.get_required<fw::serializer_registry_t> ());
    auto resolver = std::make_shared<stale_instance_route_t> (authority, stale);
    channel.bind_spot_address_resolver (resolver);

    const auto reply = client.request_to_spot (spot_id, request_t{})
                         .instance_spot (stable_type)
                         .timeout (wait_budget)
                         .async<reply_t> ()
                         .result ();
    ASSERT_TRUE (reply) << (reply.error () ? reply.error ()->what () : "");
    EXPECT_EQ (1u, resolver->refreshes.load ());
    EXPECT_EQ (0u, target_admitted_requests.load ());
    EXPECT_EQ (2u, source_spot->requests.load ());
    ASSERT_TRUE (observe ([&] {
        const std::lock_guard lock (observation->mutex);
        return !observation->failures.empty ();
    }));
    {
        const std::lock_guard lock (observation->mutex);
        ASSERT_EQ (observation->failures.size (), 1u);
        EXPECT_EQ (observation->failures.front (),
                   static_cast<std::uint32_t> (wire::framework_error_code::spotMoving));
        ASSERT_EQ (observation->sends.size (), 2u);
        EXPECT_EQ (observation->sends.front ().first, target_rid);
        EXPECT_EQ (observation->sends.back ().first, source_rid);
        EXPECT_EQ (observation->sends.front ().second, observation->sends.back ().second);
    }

    auto held = std::make_shared<stale_instance_route_t> (authority, stale);
    held->hold_refresh = true;
    channel.bind_spot_address_resolver (held);
    const fw::test::scope_exit_t release (
      [held] { held->release_refresh.complete (fw::result_t<void>::success ()); });
    auto expiring = client.request_to_spot (spot_id, request_t{})
                      .instance_spot (stable_type)
                      .timeout (1s)
                      .async<reply_t> ();
    ASSERT_TRUE (observe ([&] { return held->refreshes == 1; }));
    const auto expired = expiring.result ();
    ASSERT_FALSE (expired);
    EXPECT_EQ (fw::framework_error_kind_t::deadline_exceeded, expired.error_kind ());
    {
        const std::lock_guard lock (observation->mutex);
        ASSERT_EQ (observation->sends.size (), 3u);
        EXPECT_EQ (observation->sends.back ().first, target_rid);
    }
}
}
