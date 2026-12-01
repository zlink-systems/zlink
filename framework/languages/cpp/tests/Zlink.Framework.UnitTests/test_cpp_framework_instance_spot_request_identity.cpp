/* SPDX-License-Identifier: Elastic-2.0 */

#include "../support/m6c_task.hpp"
#include "runtime/mesh/raw_mesh_node_owner.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <optional>

namespace
{
using namespace std::chrono_literals;
namespace fw = zlink::framework;
namespace mesh = fw::runtime::mesh;
namespace wire = fw::runtime::protocol;
using m6c_test::await_task;

struct test_context_t
{
    std::atomic_int failures{0};

    void require (bool condition, const char *message)
    {
        if (!condition) {
            ++failures;
            std::cerr << message << '\n';
        }
    }
};

void test_instance_spot_request_identity (test_context_t &test)
{
    mesh::raw_mesh_node_owner_t requester (mesh::raw_mesh_node_options_t{
      .descriptor = {"mesh",
                     {'c', 'l', 'i', 'e', 'n', 't'},
                     7,
                     1,
                     "tcp://127.0.0.1:0",
                     {},
                     mesh::service_node_state_t::preparing},
      .runtime_failures = std::make_shared<fw::runtime::runtime_failure_collector_t> ()});
    auto lease = std::make_shared<const fw::location_owner_token_t> (
      fw::location_owner_token_t{"client-owner", 11});
    requester.configure_request_sources (nullptr, [lease] { return lease; });
    requester.start ();
    const auto local = requester.topology ().local_descriptor ();
    wire::instance_spot_activation_header_t request;
    request.target.target_node_routing_id = local.node_routing_id;
    request.target.target_node_generation = local.lifecycle_generation;
    request.target.spot_id = "instance-spot";
    request.target.mesh_name = "mesh";
    request.target.stable_type = "spot-request";
    request.target.descriptor_version = "descriptor-1";
    request.target.deadline_unix_ms =
      static_cast<std::uint64_t> (std::chrono::duration_cast<std::chrono::milliseconds> (
                                    std::chrono::system_clock::now ().time_since_epoch () + 2s)
                                    .count ());
    request.source_node_generation = local.lifecycle_generation;
    request.source_node_routing_id = local.node_routing_id;
    request.request = true;
    request.operation = {local.lifecycle_generation, 1};
    std::promise<fw::runtime::foundation::operation_terminal_t> completion;
    auto completed = completion.get_future ();
    const auto submitted = await_task (requester.request_instance_spot_activation (
      request.target.target_node_routing_id, request, std::nullopt,
      wire::application_payload_t{"spot-request", "application/octet-stream", {1}}, 2s,
      [&] (auto value, auto) { completion.set_value (value); }));
    const wire::wire_operation_id_t operation{local.lifecycle_generation, 1};
    const auto source = requester.relocated_request_source (operation, 1);
    test.require (submitted && source && source->owner_id == lease->owner_id
                    && source->lease_generation == 11,
                  "Instance Spot request registration must retain its wire identity and lease");
    const auto replied = requester.complete_relocated_request (
      wire::reply_relay_t{operation, 1, {1, 2}, 1, {}, 1, 1, 0, wire::framework_error_code::none},
      wire::application_payload_t{"spot-reply", "application/octet-stream", {9}});
    test.require (replied && completed.wait_for (1s) == std::future_status::ready
                    && completed.get () == fw::runtime::foundation::operation_terminal_t::completed,
                  "relocated Instance Spot reply must complete the original callback");
    requester.close ();
}
} // namespace

int main ()
{
    fw::completion_owner_t completion_owner;
    test_context_t test;
    test_instance_spot_request_identity (test);
    std::cerr << "instance-spot-request-identity failures=" << test.failures << '\n';
    return test.failures == 0 ? 0 : 1;
}
