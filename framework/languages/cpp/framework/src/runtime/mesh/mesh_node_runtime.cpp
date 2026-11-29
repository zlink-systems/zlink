/* SPDX-License-Identifier: Elastic-2.0 */

#include "runtime/mesh/mesh_node_runtime.hpp"
#include "runtime/mesh/service_channel_membership.hpp"
#include "runtime/timers/async_delay.hpp"
#include "runtime/actors/actor_gateway_runtime.hpp"
#include "runtime/locations/actor_authority_payload.hpp"
#include "runtime/locations/authority_aggregate_relocation.hpp"
#include "runtime/locations/live_location_reader.hpp"
#include <zlink/framework/contracts/configuration/detail/framework_options_state.hpp>
#include <runtime/locations/location_repository.hpp>
#include "runtime/locations/sha256.hpp"
#include "runtime/locations/authority_key_codec.hpp"

#include "runtime/channels/channel_runtime.hpp"
#include "runtime/diagnostics/message_flow_tracer.hpp"
#include "runtime/mesh/mesh_metadata_codec.hpp"
#include "runtime/messaging/client_call_codec.hpp"
#include "runtime/messaging/envelope_codec.hpp"
#include "runtime/messaging/failure_origin_wire.hpp"
#include "runtime/messaging/request_failure_mapper.hpp"
#include "runtime/messaging/request_deadline.hpp"
#include "runtime/messaging/submit_result_mapper.hpp"
#include "runtime/spots/spot_route_packets.hpp"
#include "runtime/transport/endpoint_notation.hpp"
#include "runtime/utils/weak_runtime_owner.hpp"
#include "runtime/utils/relocation_id_generator.hpp"

#include <zlink/framework/contracts/configuration/zlink_builder.hpp>
#include <zlink/framework/contracts/errors/error.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <random>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>


namespace mesh_endpoint_notation = zlink::framework::runtime::transport;

namespace zlink::framework::detail
{
namespace
{
task_t<bool>
send_relocation_data_task (std::shared_ptr<runtime::host::public_host_runtime_t> node,
                           std::vector<std::uint8_t> target,
                           const std::vector<runtime::protocol::relocation_data_t> &records)
{
    for (const auto &record : records) {
        if (!co_await node->transport ().send_relocation_control (target, record))
            co_return false;
    }
    co_return true;
}
}

struct mesh_node_runtime_t::message_follow_subscription_state_t
{
    struct dispatch_frame_t
    {
        message_follow_subscription_state_t *state = nullptr;
        dispatch_frame_t *previous = nullptr;
    };

    explicit message_follow_subscription_state_t (
      std::function<void (const runtime::protocol::message_follow_notice_t &)> callback) :
        handler (std::move (callback))
    {
    }

    bool begin_dispatch () noexcept
    {
        std::lock_guard lock (mutex);
        if (!active)
            return false;
        ++in_flight;
        return true;
    }

    void finish_dispatch () noexcept
    {
        std::function<void (const runtime::protocol::message_follow_notice_t &)> retired_handler;
        {
            std::lock_guard lock (mutex);
            assert (in_flight != 0);
            if (!active && in_flight == 1) {
                retired_handler = std::move (handler);
            } else {
                --in_flight;
                terminal.notify_all ();
                return;
            }
        }
        retired_handler = nullptr;
        std::lock_guard lock (mutex);
        --in_flight;
        terminal.notify_all ();
    }

    void deactivate_and_wait () noexcept
    {
        std::size_t current_thread_dispatches = 0;
        for (auto *frame = current_dispatch; frame != nullptr; frame = frame->previous) {
            if (frame->state == this)
                ++current_thread_dispatches;
        }
        std::function<void (const runtime::protocol::message_follow_notice_t &)> retired_handler;
        {
            std::unique_lock lock (mutex);
            active = false;
            terminal.wait (lock, [this, current_thread_dispatches] {
                return in_flight <= current_thread_dispatches;
            });
            if (in_flight == 0)
                retired_handler = std::move (handler);
        }
    }

    std::mutex mutex;
    std::condition_variable terminal;
    bool active = true;
    std::size_t in_flight = 0;
    std::function<void (const runtime::protocol::message_follow_notice_t &)> handler;
    static thread_local dispatch_frame_t *current_dispatch;
};

thread_local mesh_node_runtime_t::message_follow_subscription_state_t::dispatch_frame_t
  *mesh_node_runtime_t::message_follow_subscription_state_t::current_dispatch = nullptr;

std::string canonical_actor_join_handoff_id (const std::vector<std::uint8_t> &source_actor_node_rid,
                                             std::string_view actor_id,
                                             std::uint64_t actor_generation,
                                             std::uint64_t source_actor_node_generation,
                                             std::uint64_t correlation)
{
    std::vector<std::byte> material;
    material.reserve (source_actor_node_rid.size () + sizeof (std::uint16_t) + actor_id.size ()
                      + sizeof (std::uint64_t) * 3);
    for (const auto byte : source_actor_node_rid)
        material.push_back (static_cast<std::byte> (byte));
    material.push_back (static_cast<std::byte> ((actor_id.size () >> 8u) & 0xffu));
    material.push_back (static_cast<std::byte> (actor_id.size () & 0xffu));
    for (const auto byte : actor_id)
        material.push_back (static_cast<std::byte> (static_cast<unsigned char> (byte)));
    const auto append_u64 = [&material] (std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            material.push_back (static_cast<std::byte> ((value >> shift) & 0xffu));
    };
    append_u64 (actor_generation);
    append_u64 (source_actor_node_generation);
    append_u64 (correlation);

    const auto hash = runtime::sha256 (material);
    static constexpr std::array<std::size_t, 16> guid_text_order{3, 2, 1,  0,  5,  4,  7,  6,
                                                                 8, 9, 10, 11, 12, 13, 14, 15};
    static constexpr char hex_digits[] = "0123456789abcdef";
    std::string handoff_id;
    handoff_id.reserve (32);
    for (const auto index : guid_text_order) {
        const auto byte = std::to_integer<std::uint8_t> (hash[index]);
        handoff_id += hex_digits[(byte >> 4u) & 0x0fu];
        handoff_id += hex_digits[byte & 0x0fu];
    }
    return handoff_id;
}

std::optional<runtime::protocol::application_payload_t> canonical_actor_join_application_payload (
  const std::string &packet_name, const std::string &content_type, const zlink::message_t &payload)
{
    if (packet_name.empty () || content_type.empty ())
        return std::nullopt;
    return runtime::protocol::application_payload_t{packet_name, content_type, payload.to_bytes ()};
}

namespace
{

result_t<std::optional<runtime::protocol::application_payload_t>>
canonical_actor_join_application_reply (const std::optional<message_t> &reply,
                                        serializer_registry_t *serializers)
{
    if (!reply)
        return result_t<std::optional<runtime::protocol::application_payload_t>>::success (
          std::nullopt);
    if (serializers == nullptr) {
        return result_t<std::optional<runtime::protocol::application_payload_t>>::failure (
          framework_error_kind_t::protocol_error, "MeshNode serializers are not configured");
    }
    const auto raw = detail::message_to_raw (*reply, *serializers);
    const auto bytes = raw.to_bytes ();
    if (bytes.size () > std::numeric_limits<std::uint32_t>::max () - sizeof (std::uint32_t) * 2)
        throw std::length_error ("Actor join application reply is too large");
    std::vector<std::uint8_t> multipart;
    multipart.reserve (sizeof (std::uint32_t) * 2 + bytes.size ());
    const auto append_u32 = [&multipart] (std::uint32_t value) {
        multipart.push_back (static_cast<std::uint8_t> ((value >> 24u) & 0xffu));
        multipart.push_back (static_cast<std::uint8_t> ((value >> 16u) & 0xffu));
        multipart.push_back (static_cast<std::uint8_t> ((value >> 8u) & 0xffu));
        multipart.push_back (static_cast<std::uint8_t> (value & 0xffu));
    };
    append_u32 (1);
    append_u32 (static_cast<std::uint32_t> (bytes.size ()));
    multipart.insert (multipart.end (), bytes.begin (), bytes.end ());
    return result_t<std::optional<runtime::protocol::application_payload_t>>::success (
      runtime::protocol::application_payload_t{
        std::string (runtime::protocol::framework_multipart_packet_name),
        std::string (runtime::protocol::framework_multipart_content_type), std::move (multipart)});
}

std::vector<std::uint8_t> unwrap_canonical_actor_join_application_reply_impl (
  const runtime::protocol::application_payload_t &payload)
{
    if (payload.packet_name () != runtime::protocol::framework_multipart_packet_name
        || payload.content_type () != runtime::protocol::framework_multipart_content_type)
        return payload.payload_bytes ();

    const auto &encoded = payload.payload_bytes ();
    std::size_t offset = 0;
    const auto read_u32 = [&] {
        if (encoded.size () - offset < sizeof (std::uint32_t))
            throw runtime::protocol::service_wire_error_t (
              "Actor join application reply multipart payload is truncated");
        const auto value = (static_cast<std::uint32_t> (encoded[offset]) << 24u)
                           | (static_cast<std::uint32_t> (encoded[offset + 1]) << 16u)
                           | (static_cast<std::uint32_t> (encoded[offset + 2]) << 8u)
                           | static_cast<std::uint32_t> (encoded[offset + 3]);
        offset += sizeof (std::uint32_t);
        return value;
    };
    const auto count = read_u32 ();
    if (count == 0 || count > (encoded.size () - offset) / sizeof (std::uint32_t))
        throw runtime::protocol::service_wire_error_t (
          "Actor join application reply multipart part count is invalid");

    std::vector<std::uint8_t> first;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto size = read_u32 ();
        if (size > encoded.size () - offset)
            throw runtime::protocol::service_wire_error_t (
              "Actor join application reply multipart part is truncated");
        if (index == 0) {
            first.assign (encoded.begin () + static_cast<std::ptrdiff_t> (offset),
                          encoded.begin () + static_cast<std::ptrdiff_t> (offset + size));
        }
        offset += size;
    }
    if (offset != encoded.size ())
        throw runtime::protocol::service_wire_error_t (
          "Actor join application reply multipart payload has trailing bytes");
    return first;
}

std::uint64_t make_lifecycle_generation ()
{
    static std::atomic_uint64_t counter{1};
    const auto random = (static_cast<std::uint64_t> (std::random_device{}()) << 32u)
                        ^ static_cast<std::uint64_t> (std::random_device{}());
    const auto time =
      static_cast<std::uint64_t> (std::chrono::steady_clock::now ().time_since_epoch ().count ());
    // Deferred Join completion IDs reserve bit 63, so generated MeshNode generations fit in 63 bits.
    auto value = (random ^ time ^ counter.fetch_add (1, std::memory_order_relaxed))
                 & static_cast<std::uint64_t> (std::numeric_limits<std::int64_t>::max ());
    return value == 0 ? 1 : value;
}

runtime::relocation_id_generator_t &relocation_ids ()
{
    static runtime::relocation_id_generator_t value;
    return value;
}

std::size_t message_follow_payload_bytes (const runtime::messaging::envelope_header_t &header,
                                          const zlink::message_t &payload)
{
    auto total =
      payload.bytes ().size () + header.message_name.size () + header.content_type.size ();
    for (const auto &[key, value] : header.metadata)
        total += key.size () + value.size ();
    return total;
}

inline constexpr std::string_view message_follow_path_key = "__zlink.messageFollowVisitedNodes";
inline constexpr std::size_t message_follow_authority_path_bytes = 21;

struct message_follow_path_t
{
    std::string encoded;
    std::set<std::string> visited;
};

result_t<message_follow_path_t>
advance_message_follow_path (const std::map<std::string, std::string> &metadata,
                             std::string local_node,
                             std::uint64_t local_authority_owner_generation)
{
    if (local_node.empty () || local_authority_owner_generation == 0) {
        return result_t<message_follow_path_t>::failure (
          framework_error_kind_t::protocol_error,
          "Actor Message Follow source fence is incomplete");
    }
    local_node.push_back ('@');
    local_node += std::to_string (local_authority_owner_generation);
    message_follow_path_t path;
    if (const auto found = metadata.find (std::string (message_follow_path_key));
        found != metadata.end ()) {
        path.encoded = found->second;
        if (path.encoded.empty ()) {
            return result_t<message_follow_path_t>::failure (
              framework_error_kind_t::protocol_error,
              "Actor Message Follow visited-fence path is empty");
        }
        std::size_t offset = 0;
        while (offset < path.encoded.size ()) {
            const auto separator = path.encoded.find (',', offset);
            const auto token = path.encoded.substr (
              offset, separator == std::string::npos ? std::string::npos : separator - offset);
            if (token.empty () || token.size () > 128) {
                return result_t<message_follow_path_t>::failure (
                  framework_error_kind_t::protocol_error,
                  "Actor Message Follow visited-fence path is malformed");
            }
            if (!path.visited.insert (token).second) {
                return result_t<message_follow_path_t>::failure (
                  framework_error_kind_t::unavailable,
                  "Actor Message Follow route contains a repeated authority fence");
            }
            if (separator == std::string::npos)
                break;
            offset = separator + 1;
            if (offset == path.encoded.size ()) {
                return result_t<message_follow_path_t>::failure (
                  framework_error_kind_t::protocol_error,
                  "Actor Message Follow visited-fence path has an empty entry");
            }
        }
    }
    if (path.visited.size () >= runtime::protocol::messageFollowHopCount
        || path.visited.contains (local_node)) {
        return result_t<message_follow_path_t>::failure (
          framework_error_kind_t::unavailable,
          "Actor Message Follow returned to a visited authority fence");
    }
    path.visited.insert (local_node);
    if (!path.encoded.empty ())
        path.encoded.push_back (',');
    path.encoded += local_node;
    return result_t<message_follow_path_t>::success (std::move (path));
}

class actor_message_follow_lease_t
{
  public:
    actor_message_follow_lease_t (spot_node_runtime_t runtime,
                                  actor_ref_t actor,
                                  runtime::protocol::actor_route_fence_t source_fence,
                                  std::size_t payload_bytes) :
        _runtime (std::move (runtime)),
        _actor (std::move (actor)),
        _source_fence (std::move (source_fence)),
        _payload_bytes (payload_bytes)
    {
    }

    ~actor_message_follow_lease_t ()
    {
        _runtime.release_actor_message_follow (_actor, _source_fence, _payload_bytes);
    }

  private:
    spot_node_runtime_t _runtime;
    actor_ref_t _actor;
    runtime::protocol::actor_route_fence_t _source_fence;
    std::size_t _payload_bytes;
};

std::string node_submit_target (const zlink::routing_id_t &node)
{
    return "mesh:node:" + node.to_hex ();
}

std::string channel_submit_target (const std::string &channel)
{
    return "mesh:channel:" + channel;
}

std::string spot_submit_target (const zlink::routing_id_t &node, const std::string &spot)
{
    return "mesh:spot:" + node.to_hex () + ":" + spot;
}

std::string actor_submit_target (const actor_ref_t &actor)
{
    return "mesh:actor:" + std::string (actor.node_rid ().value ()) + ":"
           + std::string (actor.actor_id ().value ()) + ":"
           + std::to_string (actor.object_generation ());
}

std::string send_ready_target (const host::send_ready_data_t &ready)
{
    using kind_t = host::send_ready_data_t::destination_kind_t;
    switch (ready.destination_kind) {
        case kind_t::node:
            return node_submit_target (ready.target_node_rid);
        case kind_t::channel:
            return channel_submit_target (ready.channel_name);
        case kind_t::spot:
            return spot_submit_target (ready.target_node_rid, ready.target_spot_id);
        case kind_t::actor:
        case kind_t::bound_session:
            return actor_submit_target (ready.target_actor);
    }
    return {};
}

} // namespace

std::vector<std::uint8_t> unwrap_canonical_actor_join_application_reply (
  const runtime::protocol::application_payload_t &payload)
{
    return unwrap_canonical_actor_join_application_reply_impl (payload);
}

namespace
{

framework_exception_t configuration_error (std::string message)
{
    return framework_exception_t (framework_error_kind_t::protocol_error, std::move (message));
}

} // namespace

mesh_node_builder_state_t::mesh_node_builder_state_t (std::string name) :
    mesh_name (name),
    spot_state (std::make_shared<spot_node_builder_state_t> (name)),
    spot_builder (spot_state)
{
    listen_port = 0;
    listen_endpoint = mesh_endpoint_notation::normalize_endpoint (
      "tcp://" + mesh_endpoint_notation::bracket_ipv6_host (bind_host) + ":0");
}

mesh_node_runtime_t::mesh_node_runtime_t (std::shared_ptr<mesh_node_builder_state_t> state) :
    _state (std::move (state))
{
    if (!_state) {
        throw configuration_error ("MeshNode registration is required");
    }
}

mesh_node_runtime_t::~mesh_node_runtime_t ()
{
    if (!_node && _spots.empty ())
        return;
    auto failures = _state->spot_state->runtime_failures ();
    if (!failures->capture ([&] { stop (); }))
        failures->retain ([node = std::move (_node), spots = std::move (_spots),
                           state = _state->spot_state] () mutable {
            runtime::runtime_failure_collector_t failures;
            for (auto &[_, spot] : spots)
                failures.capture ([&] { (void) spot.close (); });
            failures.capture (
              [&] { runtime::runtime_failure_collector_t::close_resources (node); });
            failures.rethrow_if_failed ();
            spots.clear ();
            spot_node_runtime_t runtime (state);
            runtime.detach_native_node ();
            runtime.release_native_handles ();
        });
}

void mesh_node_runtime_t::bind_serializers (serializer_registry_t &serializers) noexcept
{
    _serializers = &serializers;
}

void mesh_node_runtime_t::bind_descriptor_publisher (
  std::function<void (const std::map<std::string, int> &, int, std::uint64_t)> publisher)
{
    _state->lane.run ([&] { _descriptor_publisher = std::move (publisher); }).get ();
}

host::actor_join_operation_result_t actor_join_typed_terminal (framework_error_kind_t kind,
                                                               std::uint32_t cause_code = 0)
{
    host::actor_join_operation_result_t result;
    const auto failure =
      runtime::messaging::request_failure_mapper_t{}.target_failure_reply (kind, cause_code);
    result.terminal_result = failure->terminal_result;
    result.failure_code = failure->failure_code;
    return result;
}

host::actor_join_operation_result_t
admit_wire_actor_join (const std::shared_ptr<spot_node_builder_state_t> &spot_state,
                       const zlink::routing_id_t &local_node_rid,
                       const runtime::protocol::actor_join_request_t &request,
                       const std::optional<runtime::protocol::application_payload_t> &payload,
                       serializer_registry_t *serializers)
{
    host::actor_join_operation_result_t rejected;

    try {
        spot_node_runtime_t spot (spot_state);
        const auto valid_identifier = [] (std::string_view value) {
            return !value.empty () && value.find ('\0') == std::string_view::npos
                   && std::any_of (value.begin (), value.end (),
                                   [] (unsigned char ch) { return !std::isspace (ch); });
        };
        // Keep malformed canonical records out of the Store and return a
        // command-20 typed terminal. actor_id_t additionally verifies UTF-8.
        if (!detail::is_valid_actor_id (request.actor.actor_id)
            || !valid_identifier (request.actor.actor_id)
            || !valid_identifier (request.target_spot.spot_id)) {
            return actor_join_typed_terminal (framework_error_kind_t::protocol_error);
        }
        const auto target =
          spot.resolve_wire_actor_join_target (request.target_spot, request.entry);
        if (!target)
            return actor_join_typed_terminal (target.error_kind (),
                                              detail::failure_code (*target.error ()));
        if (request.target_spot.target_node_routing_id != local_node_rid.to_bytes ())
            return actor_join_typed_terminal (framework_error_kind_t::protocol_error);
        // The actor fence's node coordinates name the CURRENT owner — the
        // source node originating this proposal.
        // actorJoin(28) supplies no type; the empty marker is intentional.
        // admit_remote_actor_to_spot performs the one authoritative Store
        // fence/type resolution and rebuilds this ActorRef with the stable
        // type from the Authority row before it can mutate admission state.
        const auto actor_ref = ::zlink::framework::detail::actor_ref_access_t::make (
          node_rid_t::from_string (
            zlink::routing_id_t::from (request.actor.target_node_routing_id).to_string ()),
          {}, request.actor.actor_id, request.actor.object_generation);
        const auto payload_message =
          payload ? zlink::message_t::from (payload->payload_bytes ()) : zlink::message_t{};
        spot_id_t target_spot_id;
        if (request.entry) {
            const auto entry_spot_id = spot.resolve_entry_spot_id ();
            if (!entry_spot_id)
                return actor_join_typed_terminal (framework_error_kind_t::not_found);
            target_spot_id = *entry_spot_id;
        } else {
            target_spot_id = spot_id_t (request.target_spot.spot_id);
        }
        if (target_spot_id != request.target_spot.spot_id)
            return actor_join_typed_terminal (framework_error_kind_t::protocol_error);
        std::optional<runtime::protocol::application_payload_t> result_application_reply;
        {
            // Approval-only admission (spec 15 §478-527): run the
            // application admission callback and register the relocation
            // temporary queue (identity-keyed pending admission) with the
            // prepared factory — nothing else. Spec 51 §9: a transfer id
            // never travels on this wire body; the runtime derives one
            // locally from the exact attempt identity (source node RID,
            // Actor ID/generation, source node generation, and correlation),
            // so a duplicate resend of the same attempt parks against the
            // existing preparation while a NEWER attempt (fresh correlation)
            // gets a distinct id and evicts the parked older attempt
            // (later-attempt-wins, try_add_admission).
            auto transfer_id = canonical_actor_join_handoff_id (
              request.actor.target_node_routing_id, request.actor.actor_id,
              request.actor.object_generation, request.actor.target_node_generation,
              request.correlation);
            // This runs in the target Spot's admission lifecycle item
            // (dispatch_wire_actor_join_admission), so the admission is inline.
            const auto admitted =
              spot
                .admit_remote_actor_to_spot (
                  std::move (transfer_id), actor_ref, spot_id_t{}, target_spot_id, payload_message,
                  request.actor.target_node_generation, request.correlation,
                  request.actor.authority_owner_generation, request.actor.target_node_generation,
                  request.actor.owner_lease_generation, true, request.target_spot.object_generation,
                  request.target_spot.authority_owner_generation)
                .result ();
            auto application_reply =
              canonical_actor_join_application_reply (admitted.value ().reply, serializers);
            if (!admitted.value ().accepted) {
                rejected.application_reply = std::move (application_reply.value ());
                return rejected;
            }
            result_application_reply = std::move (application_reply.value ());
        }
        host::actor_join_operation_result_t result;
        result.join_result = runtime::protocol::actor_join_result_t::accepted;
        result.spot =
          runtime::protocol::actor_join_reply_spot_ref_t{target_spot_id, target.value ()};
        // Approval-only: membership has not moved yet, so the accepted
        // reply carries the PROPOSED membership epoch (current + 1 — the
        // analog of java's admission-reply coreMembershipEpoch + 1). The
        // target CAS later in the transfer sequence is what actually
        // advances membership.
        result.membership_epoch =
          spot.resolve_actor_membership_epoch (request.actor.actor_id).value_or (0) + 1;
        result.receive_chunk_limit_bytes =
          static_cast<std::uint32_t> (detail::spot_actor_join_advertised_receive_chunk_limit_bytes);
        result.application_reply = std::move (result_application_reply);
        return result;
    }
    catch (const framework_exception_t &error) {
        return actor_join_typed_terminal (error.kind (), detail::failure_code (error));
    }
    catch (...) {
        return actor_join_typed_terminal (framework_error_kind_t::internal_failure);
    }
}

task_t<void> mesh_node_runtime_t::start (
  host::public_host_runtime_t::relocation_gate_t relocation_gate,
  host::public_host_runtime_t::native_spot_target_t native_spot_target,
  runtime::mesh::service_mailbox_t::application_dispatch_t relocation_resume)
{
    if (_node) {
        co_return;
    }

    std::shared_ptr<handler_group_options_state_t> handler_groups;
    std::vector<std::pair<std::string, std::string>> mesh_handler_groups;
    const auto [spot_state, instance_idle_timeout] = co_await _state->lane.run_task ([&] {
        handler_groups = _state->handler_groups;
        if (handler_groups) {
            for (const auto &[channel_name, channel] : _state->channels) {
                if (channel.server && !channel.handler_group.empty ()) {
                    mesh_handler_groups.emplace_back (channel_name, channel.handler_group);
                }
            }
        }
        return std::pair{_state->spot_state, _state->instance_spot_idle_timeout};
    });
    if (handler_groups) {
        for (const auto &[channel_name, group_name] : mesh_handler_groups) {
            mesh_channel_server_builder_t channel (_state, channel_name);
            handler_groups->install_mesh_handlers (group_name, channel);
        }
    }

    const auto spot_snapshot = co_await spot_state->lane.run_task ([&] {
        spot_state->instance_spot_idle_timeout = instance_idle_timeout;
        return spot_state->snapshot;
    });
    auto [node_options, mesh_name, routing_id] = co_await _state->lane.run_task ([&] {
        if (const auto options = _state->framework_options.lock ()) {
            if (!_state->bind_host_override) {
                _state->bind_host = options->bind_host;
            }
            if (!_state->advertise_host_override) {
                _state->advertise_host = options->advertise_host;
            }
        }
        if (_state->listen_port) {
            _state->listen_endpoint = mesh_endpoint_notation::normalize_endpoint (
              "tcp://" + mesh_endpoint_notation::bracket_ipv6_host (_state->bind_host) + ":"
              + std::to_string (*_state->listen_port));
        }
        if (_state->mesh_name.empty ()) {
            throw configuration_error ("MeshName is required");
        }
        if (_state->listen_endpoint.empty ()) {
            throw configuration_error ("MeshNode listen endpoint is required");
        }
        if (!_state->core_context) {
            throw configuration_error ("MeshNode shared Core Context is required");
        }
        for (const auto &[channel_name, channel] : _state->channels) {
            if (!channel.role_selected)
                throw configuration_error ("RouteMesh channel requires a Client or Server role: "
                                           + channel_name);
        }
        if (_state->object_role == object_role_t::client && _state->has_node_direct_handler) {
            throw configuration_error (
              "Object Client cannot register application Node direct handlers");
        }
        if (_state->socket.receive_timeout
            && (_state->socket.receive_timeout->count () <= 0
                || _state->socket.receive_timeout->count () > std::numeric_limits<int>::max ())) {
            throw configuration_error (
              "MeshNode receive timeout must be between 1 and INT_MAX milliseconds");
        }

        std::vector<runtime::mesh::service_channel_descriptor_t> channels;
        channels.reserve (_state->channels.size ());
        for (const auto &[channel_name, channel] : _state->channels) {
            if (channel.server)
                channels.push_back (
                  runtime::mesh::service_channel_descriptor_t{channel_name, channel.weight});
        }
        std::sort (channels.begin (), channels.end (),
                   [] (const auto &left, const auto &right) { return left.name < right.name; });
        std::set<std::string> stable_types (spot_snapshot.actor_types.begin (),
                                            spot_snapshot.actor_types.end ());
        stable_types.insert ("framework.spot");
        const auto &prefix = _state->automatic_routing_id_prefix
                               ? *_state->automatic_routing_id_prefix
                               : _state->mesh_name;
        const auto routing_id =
          _state->routing_id ? *_state->routing_id : new_automatic_routing_id (prefix);
        auto native_options = runtime::mesh::raw_mesh_node_options_t{
          runtime::mesh::service_node_descriptor_t{
            .mesh_name = _state->mesh_name,
            .node_routing_id = routing_id.to_bytes (),
            .lifecycle_generation = make_lifecycle_generation (),
            .descriptor_revision = 1,
            .advertised_endpoint = _state->listen_endpoint,
            .channels = std::move (channels),
            .state = runtime::mesh::service_node_state_t::preparing,
            .object_role = _state->object_role == object_role_t::client
                             ? runtime::mesh::service_object_role_t::client
                           : _state->object_role == object_role_t::server
                             ? runtime::mesh::service_object_role_t::server
                             : runtime::mesh::service_object_role_t::none,
            .placement_weight = _state->placement_weight},
          _state->advertise_host, _state->socket.receive_timeout, _state->auto_hwm_profile,
          _state->application_jobs};
        native_options.runtime_failures = _state->spot_state->runtime_failures ();
        if (const auto &monitoring = _state->spot_state->monitoring)
            native_options.metric_provider = monitoring->metric_provider;
        auto options = host::host_options_t{
          std::move (native_options), spot_snapshot.entry_spot_name.value_or ("entry"),
          std::move (stable_types),   _owner_lease_fencing_margin,
          _state->core_context,       _session_relocation_seal_timeout};
        return std::make_tuple (std::move (options), _state->mesh_name, routing_id);
    });
    node_options.mesh.shutdown_admission_seal = co_await spot_state->lane.run_task ([&] {
        spot_state->snapshot.routing_id = routing_id;
        return spot_state->drain_flag;
    });
    node_options.mesh.dispatch = spot_state->dispatch;
    co_await _state->lane.run_task ([&] {
        for (const auto &[name, _] : _state->channels)
            node_options.mesh.metric_channel_names.push_back (name);
        const bool manual = !_state->peer_connections.empty ()
                            || !spot_snapshot.router_manual_connections.empty ()
                            || !spot_snapshot.router_manual_rid_connections.empty ();
        node_options.mesh.metric_source =
          _user_spot_store ? (manual ? "manual_and_redis" : "redis") : "manual";
    });
    const auto metric_provider = node_options.mesh.metric_provider;
    auto node = std::make_shared<host::public_host_runtime_t> (std::move (node_options));
    if (_operation_owner_resolver)
        node->transport ().set_operation_owner_resolver (_operation_owner_resolver);
    if (spot_state->location_lifecycle) {
        co_await spot_state->location_lifecycle->execution_runtime ().on_execution_discard (
          [weak = std::weak_ptr (spot_state)] (auto allowed) -> task_t<void> {
              if (auto state = weak.lock ())
                  return spot_node_runtime_t (state).request_location_execution_discard (
                    std::move (allowed));
              return task_t<void> (result_t<void>::success ());
          },
          [weak = std::weak_ptr (spot_state),
           owner = spot_state->location_lifecycle->execution_runtime ().owner_id ()] (
            authority_key_t key, authority_snapshot_t snapshot) {
              if (auto state = weak.lock ())
                  spot_node_runtime_t (state).observe_location_authority (
                    std::move (key), std::move (snapshot), owner);
          },
          [weak = std::weak_ptr (node)] (
            runtime::location_runtime_t::execution_recovery_t recover,
            std::chrono::steady_clock::time_point observed_at) -> task_t<void> {
              if (auto host = weak.lock ())
                  return runtime::stateful::stateful_object_runtime_t::recover_location_execution (
                    {host, &host->objects ()}, std::move (recover), observed_at);
              return task_t<void> (result_t<void>::success ());
          },
          [weak = std::weak_ptr (spot_state)] {
              if (auto state = weak.lock ())
                  spot_node_runtime_t (state).resume_location_execution ();
          });
        node->configure_location_execution (
          spot_state->location_lifecycle->execution_runtime ().execution_clock (),
          [weak = std::weak_ptr (spot_state)] (runtime::stateful::object_ref_t object) {
              const auto state = weak.lock ();
              if (!state)
                  return task_t<runtime::serial_execution_queue_t::ready_confirmation_t> (
                    result_t<runtime::serial_execution_queue_t::ready_confirmation_t>::success (
                      {}));
              return spot_node_runtime_t (state).prepare_store_ready (std::move (object));
          },
          spot_state->location_lifecycle->execution_runtime ().bound_execution_owner ());
    }
    if (_delay_owner)
        node->set_delay_owner (*_delay_owner);
    /* flow-correlation §4: thread the flow-capture provider so the host's
     * cold decode paths skip flow validation/materialization at level Off. */
    node->set_flow_capture_provider (
      [spot_state] { return message_flow_tracer_t (spot_state->dispatch).flow_tracing (); });
    if (_spot_route_fence_resolver)
        node->configure_spot_route_fence_resolver (_spot_route_fence_resolver);
    if (_user_spot_store && _user_spot_materializer) {
        node->configure_user_spot_operations (_user_spot_store, _user_spot_materializer,
                                              _user_spot_closer);
    }
    if (_user_spot_store) {
        struct actor_destroy_target_t
        {
            static task_t<bool> run (std::shared_ptr<spot_node_builder_state_t> state,
                                     std::shared_ptr<location_repository_t> store,
                                     runtime::protocol::actor_route_fence_t fence)
            {
                const auto current =
                  co_await store->read_authority (runtime::actor_authority_key (fence.actor_id));
                const auto *snapshot = std::get_if<authority_snapshot_t> (&current);
                if (!snapshot)
                    co_return false;
                const auto &target = snapshot->allocation.target;
                if (snapshot->object_generation != fence.object_generation
                    || snapshot->authority_owner_generation != fence.authority_owner_generation
                    || target.node_lifecycle_generation != fence.target_node_generation
                    || target.owner.lease_generation <= 0
                    || static_cast<std::uint64_t> (target.owner.lease_generation)
                         != fence.owner_lease_generation
                    || zlink::routing_id_t::from (std::string (target.node_rid.value ()))
                           .to_bytes ()
                         != fence.target_node_routing_id)
                    co_return result_t<bool>::failure (framework_error_kind_t::invalid_operation,
                                                       "Actor destroy owner fence is stale");
                co_return co_await spot_node_runtime_t (std::move (state))
                  .destroy_actor (
                    actor_ref_access_t::make (target.node_rid, snapshot->allocation.stable_type,
                                              std::move (fence.actor_id), fence.object_generation,
                                              target.mesh_name),
                    std::nullopt, snapshot->store_version);
            }
        };
        node->configure_actor_destroy (
          [state = std::weak_ptr (spot_state), store = _user_spot_store] (auto fence) {
              return actor_destroy_target_t::run (lock_runtime_owner (state), store,
                                                  std::move (fence));
          });
    }
    if (_actor_create_target)
        node->configure_actor_create_operations (_actor_create_target);
    // actorJoin(28) receiver admission: self-contained (unlike actorCreate,
    // it needs no external Location Store / materializer), so it is always
    // wired here rather than gated on external configuration. The admission
    // is APPROVAL-ONLY (spec 15 §478-527): admit_wire_actor_join registers
    // the relocation temporary queue and prepared factory and replies
    // approval; actor construction/installation, target location claim,
    // membership CAS, and application dispatch belong to the later
    // transfer/commit stages (prepare/finalize on the actor transfer
    // coordinator). Route binding of wire-admitted actors remains deferred:
    // an admitted actor is not routable by a subsequent actorSend/actorRequest
    // until the transfer commit installs the route. The negotiated receive
    // chunk limit is carried into direct-transfer capture below.
    node->configure_actor_join_operations (
      [spot_state, routing_id,
       serializers = _serializers] (const runtime::protocol::actor_join_request_t &request,
                                    std::optional<runtime::protocol::application_payload_t> payload,
                                    host::actor_join_operation_target_completion_t completion) {
          spot_node_runtime_t spot (spot_state);
          spot.dispatch_wire_actor_join_admission (
            spot_id_t (request.target_spot.spot_id),
            request.entry ? std::string_view{} : request.actor.actor_id,
            [spot_state, routing_id, request, payload = std::move (payload), serializers,
             completion] () -> task_t<void> {
                completion (
                  admit_wire_actor_join (spot_state, routing_id, request, payload, serializers));
                co_return;
            },
            [completion] (result_t<void> rejected) {
                completion (actor_join_typed_terminal (
                  rejected.error_kind (),
                  rejected.error () ? detail::failure_code (*rejected.error ()) : 0));
            });
      });
    node->configure_actor_join_relocation (
      [spot_state] (const runtime::protocol::relocation_prepare_t &prepare) {
          return spot_node_runtime_t (spot_state).validate_actor_join_relocation_prepare (prepare);
      },
      [spot_state] (runtime::stateful::frozen_object_state_t &frozen,
                    const runtime::stateful::object_ref_t &target,
                    const runtime::protocol::relocation_prepare_t &prepare) {
          return spot_node_runtime_t (spot_state)
            .consume_actor_join_recovery_async (frozen, target, prepare);
      },
      [spot_state] (const runtime::stateful::object_ref_t &target) {
          return spot_node_runtime_t (spot_state).actor_relocation_authority (target);
      },
      [spot_state] (const std::string &stable_type, const runtime::stateful::object_ref_t &target) {
          return spot_node_runtime_t (spot_state)
            .discard_actor_join_recovery_async (stable_type, target);
      },
      [spot_state] (const runtime::stateful::object_ref_t &target,
                    std::uint64_t target_node_generation,
                    std::uint64_t target_owner_lease_generation) {
          return spot_node_runtime_t (spot_state)
            .adopt_committed_actor_relocation_authority (target, target_node_generation,
                                                         target_owner_lease_generation);
      },
      [spot_state] {
          return spot_node_runtime_t (spot_state).discard_unclaimed_actor_admissions_async ();
      });
    if (_instance_spot_materializer) {
        node->configure_instance_spot_operations (_user_spot_store, _instance_spot_relocations,
                                                  _instance_spot_owner,
                                                  _instance_spot_materializer);
    }
    if (_session_route_owner_resolver)
        node->configure_session_route_owner (_session_route_owner_resolver);
    std::visit (
      [this, &node] (const auto &configuration) {
          if (configuration)
              node->configure_stateful_dispatch (configuration, _request_sources);
      },
      _stateful_dispatch_configuration);
    if (_bound_session_operations)
        node->configure_bound_session_operations (*_bound_session_operations);
    if (_late_session_route_update_reporter)
        node->configure_late_session_route_update (_late_session_route_update_reporter);
    node->configure_message_follow_handler (
      [this] (const auto &notice) { dispatch_message_follow (notice); });
    if (_relocation_authority && _relocation_store)
        node->configure_relocation (_relocation_authority, _relocation_store,
                                    _aggregate_relocation_authority, _relocation_limits);
    _state->spot_state->activation_admission->configure_metrics (_state->mesh_name,
                                                                 metric_provider);
    node->configure_relocation_gate (std::move (relocation_gate), std::move (native_spot_target),
                                     std::move (relocation_resume));
    // Retain partial startup in the lifecycle owner before any further await;
    // coroutine-frame destruction must not close a live completion owner.
    {
        std::lock_guard lock (_peer_callback_gate->mutex);
        _node = node;
    }
    co_await runtime::external_lifecycle_turn_t{};
    node->start ();
    if (_instance_spot_materializer)
        (void) co_await node->recover_instance_spot_activations ();
    const auto resolved_endpoint = node->status ().local_endpoint ();
    std::vector<mesh_peer_connection_t> peer_connections;
    co_await _state->lane.run_task ([&] {
        if (!resolved_endpoint.empty ())
            _state->listen_endpoint = resolved_endpoint;
        peer_connections = _state->peer_connections;
    });
    for (const auto &peer : peer_connections)
        node->transport ().connect_peer_intent (peer);
    const auto callback_gate = _peer_callback_gate;
    const auto weak_node = std::weak_ptr<host::public_host_runtime_t> (_node);
    auto runtime_peer_connect = [weak_node,
                                 callback_gate] (const mesh_peer_connection_t &connection) {
        {
            std::lock_guard lock (callback_gate->mutex);
            if (callback_gate->stopping)
                return;
            ++callback_gate->active;
        }
        std::shared_ptr<host::public_host_runtime_t> node;
        try {
            node = weak_node.lock ();
            if (node)
                node->transport ().connect_peer_intent (
                  connection.endpoint, connection.expected_routing_id, 0, "default", false);
        }
        catch (...) {
            std::lock_guard lock (callback_gate->mutex);
            if (--callback_gate->active == 0)
                callback_gate->changed.notify_all ();
            throw;
        }
        std::lock_guard lock (callback_gate->mutex);
        if (--callback_gate->active == 0)
            callback_gate->changed.notify_all ();
    };
    auto runtime_peer_disconnect = [weak_node, callback_gate,
                                    failures = _state->spot_state->runtime_failures ()] (
                                     const mesh_peer_connection_t &connection) {
        {
            std::lock_guard lock (callback_gate->mutex);
            if (callback_gate->stopping)
                return;
            ++callback_gate->active;
        }
        std::shared_ptr<host::public_host_runtime_t> node;
        try {
            node = weak_node.lock ();
            if (node) {
                if (connection.expected_routing_id) {
                    (void) failures->capture ([&] {
                        node->transport ().disconnect_peer_intent (*connection.expected_routing_id,
                                                                   connection.endpoint, false);
                    });
                } else {
                    try {
                        node->transport ().disconnect_peer_intent (connection.endpoint);
                    }
                    catch (...) {
                    }
                }
            }
        }
        catch (...) {
            std::lock_guard lock (callback_gate->mutex);
            if (--callback_gate->active == 0)
                callback_gate->changed.notify_all ();
            throw;
        }
        std::lock_guard lock (callback_gate->mutex);
        if (--callback_gate->active == 0)
            callback_gate->changed.notify_all ();
    };
    co_await _state->lane.run_task ([&] {
        _state->runtime_peer_connect = std::move (runtime_peer_connect);
        _state->runtime_peer_disconnect = std::move (runtime_peer_disconnect);
    });
    spot_node_runtime_t spot_runtime (spot_state);
    spot_runtime.attach_native_node (_node);
    if (spot_snapshot.entry_spot_name) {
        auto native_entry = _node->entry_spot ();
        (void) co_await spot_runtime.get_or_create_spot_async (
          *spot_snapshot.entry_spot_name, spot_id_t (native_entry.spot_id ()), zlink::message_t{},
          native_entry.status ().lifecycle_generation (), mesh_name);
    }
}

void mesh_node_runtime_t::configure_user_spot_operations (
  std::shared_ptr<location_repository_t> store,
  host::user_spot_materializer_t materializer,
  host::user_spot_closer_t closer)
{
    if (_node)
        throw configuration_error ("User Spot operations must be configured before MeshNode start");
    _user_spot_store = std::move (store);
    _user_spot_materializer = std::move (materializer);
    _user_spot_closer = std::move (closer);
}

void mesh_node_runtime_t::configure_spot_route_fence_resolver (
  host::spot_route_fence_resolver_t resolver,
  std::chrono::milliseconds owner_lease_fencing_margin,
  std::chrono::milliseconds session_relocation_seal_timeout)
{
    if (_node)
        throw configuration_error (
          "Spot route fence resolver must be configured before MeshNode start");
    if (owner_lease_fencing_margin < std::chrono::milliseconds::zero ())
        throw configuration_error ("Owner lease fencing margin must not be negative");
    if (session_relocation_seal_timeout <= std::chrono::milliseconds::zero ())
        throw configuration_error ("Session relocation seal timeout must be greater than zero");
    _spot_route_fence_resolver = std::move (resolver);
    _owner_lease_fencing_margin = owner_lease_fencing_margin;
    _session_relocation_seal_timeout = session_relocation_seal_timeout;
}

void mesh_node_runtime_t::configure_actor_route_resolver (
  std::function<task_t<std::optional<runtime::spot_address_t>> (actor_ref_t)> resolver,
  std::function<void (const runtime::protocol::actor_route_fence_t &)> invalidator)
{
    if (_node)
        throw configuration_error ("Actor route resolver must be configured before MeshNode start");
    _actor_route_resolver = std::move (resolver);
    _actor_route_invalidator = std::move (invalidator);
}

void mesh_node_runtime_t::configure_actor_create_operations (
  host::actor_create_operation_target_t target)
{
    if (_node)
        throw configuration_error (
          "Actor create operations must be configured before MeshNode start");
    _actor_create_target = std::move (target);
}

void mesh_node_runtime_t::configure_instance_spot_operations (
  std::shared_ptr<location_repository_t> store,
  std::shared_ptr<runtime::stateful::relocation_store_port_t> relocations,
  std::function<std::optional<location_owner_token_t> ()> owner,
  host::instance_spot_activation_materializer_t materializer)
{
    if (_node)
        throw configuration_error (
          "Instance Spot operations must be configured before MeshNode start");
    if (!store || !relocations || !owner || !materializer)
        throw configuration_error ("Instance Spot operations require Location and Relocation "
                                   "Stores, an owner lease resolver, and a materializer");
    _user_spot_store = std::move (store);
    _instance_spot_relocations = std::move (relocations);
    _instance_spot_owner = std::move (owner);
    _instance_spot_materializer = std::move (materializer);
}

void mesh_node_runtime_t::configure_relocation_runtime (
  std::shared_ptr<runtime::stateful::authority_relocation_port_t> authority,
  std::shared_ptr<runtime::stateful::relocation_store_port_t> relocations,
  std::shared_ptr<runtime::stateful::aggregate_authority_port_t> aggregate_authority,
  runtime::stateful::relocation_limits_t relocation_limits)
{
    if (_node)
        throw configuration_error ("Relocation runtime must be configured before MeshNode start");
    if (!authority || !relocations)
        throw configuration_error ("Relocation runtime requires Location and Relocation Stores");
    if (relocation_limits.payload_chunk_limit_bytes == 0
        || relocation_limits.payload_chunk_limit_bytes > runtime::protocol::relocationChunkBytes
        || relocation_limits.cutover_wait_timeout <= std::chrono::milliseconds::zero ())
        throw configuration_error ("Relocation transfer options are out of range");
    _relocation_authority = std::move (authority);
    _relocation_store = std::move (relocations);
    _aggregate_relocation_authority = std::move (aggregate_authority);
    _relocation_limits = relocation_limits;
}

void mesh_node_runtime_t::configure_bound_session_relocation_resolver (
  std::function<task_t<std::optional<bound_session_relocation_route_t>> (
    const runtime::stateful::object_ref_t &)> resolver)
{
    if (!resolver)
        throw configuration_error ("Bound Session relocation resolver is required");
    if (_node)
        throw configuration_error (
          "Bound Session relocation resolver must be configured before MeshNode start");
    _bound_session_relocation_resolver = std::move (resolver);
}

task_t<mesh_node_runtime_t::session_relocation_seal_outcome_t>
mesh_node_runtime_t::seal_bound_sessions (
  std::vector<std::pair<runtime::stateful::object_ref_t, authority_snapshot_t>> participants,
  runtime::protocol::relocation_id_t relocation,
  runtime::protocol::relocation_coordinator_fence_t coordinator,
  zlink::routing_id_t target_node,
  std::uint64_t target_node_generation,
  std::chrono::milliseconds timeout,
  std::chrono::steady_clock::time_point operation_deadline)
{
    using runtime::foundation::operation_terminal_t;
    session_relocation_seal_outcome_t outcome;
    if (!_bound_session_relocation_resolver) {
        outcome.completed = true;
        co_return outcome;
    }
    if (!_node || timeout <= std::chrono::milliseconds::zero ())
        co_return outcome;

    const auto abort_prepared = [&] () -> task_t<bool> {
        if (outcome.checkpoints.empty ())
            co_return true;
        co_return co_await abort_bound_sessions (outcome.checkpoints);
    };

    const auto report_resolver_failure = [this] (const runtime::stateful::object_ref_t &source) {
        message_flow_tracer_t (_state->spot_state->dispatch)
          .trace (message_flow_outcome_t::completed, message_flow_result_t::failed, [&] {
              return message_flow_event_t{.outcome = message_flow_outcome_t::completed,
                                          .surface = dispatch_error_surface_t::actor_relocation,
                                          .message_kind = dispatch_message_kind_t::control,
                                          .source_rid = source.node_id,
                                          .actor_id = source.key,
                                          .exception = std::current_exception (),
                                          .mesh_name = _state->mesh_name,
                                          .reason = message_flow_reason_t::location_unavailable};
          });
    };

    for (const auto &[source, authority] : participants) {
        if (source.kind != runtime::stateful::object_kind_t::actor)
            continue;

        std::optional<bound_session_relocation_route_t> session;
        bool resolver_failed = false;
        try {
            session = co_await _bound_session_relocation_resolver (source);
        }
        catch (...) {
            report_resolver_failure (source);
            resolver_failed = true;
        }
        if (resolver_failed) {
            outcome.recovery_required = !co_await abort_prepared ();
            co_return outcome;
        }
        if (!session)
            continue;
        if (session->session_owner_node.to_bytes ().empty ()
            || session->session_owner_node_generation == 0
            || session->session_owner.owner_id.empty ()
            || session->session_owner.lease_generation <= 0 || session->session.to_bytes ().empty ()
            || session->binding_generation == 0
            || authority.object_generation != source.object_generation
            || authority.authority_owner_generation != source.authority_owner_generation
            || authority.owner.owner_id.empty () || authority.owner.lease_generation <= 0) {
            outcome.recovery_required = !co_await abort_prepared ();
            co_return outcome;
        }

        const runtime::protocol::session_relocation_seal_t seal{
          relocation,
          coordinator,
          runtime::protocol::relocation_role_t::source,
          {source.key, source.object_generation, coordinator.node_routing_id,
           coordinator.node_generation, source.authority_owner_generation,
           static_cast<std::uint64_t> (authority.owner.lease_generation)},
          session->session_owner_node.to_bytes (),
          session->session_owner_node_generation,
          session->session_owner.owner_id,
          static_cast<std::uint64_t> (session->session_owner.lease_generation),
          session->session.to_bytes (),
          session->binding_generation,
          target_node.to_bytes (),
          target_node_generation};

        struct completion_t
        {
            operation_terminal_t terminal = operation_terminal_t::transport_failed;
            std::optional<host::session_relocation_seal_result_t> result;
        };
        auto completion = std::make_shared<task_completion_source_t<completion_t>> ();
        auto completion_task = completion->task ();
        bool submitted = false;
        try {
            submitted = co_await _node->seal_session_remote (
              session->session_owner_node, seal, timeout, operation_deadline,
              [seal] {
                  // The durable record keeps the exact seal request so
                  // recovery can reject a different binding or coordinator.
                  return runtime::protocol::encode_session_relocation_seal (seal);
              },
              [completion] (operation_terminal_t terminal,
                            std::optional<host::session_relocation_seal_result_t> result) {
                  completion->complete (
                    result_t<completion_t>::success ({terminal, std::move (result)}));
              });
        }
        catch (...) {
            submitted = false;
        }
        if (!submitted) {
            outcome.recovery_required = !co_await abort_prepared ();
            co_return outcome;
        }
        const auto completed = co_await completion_task;
        if (completed.terminal != operation_terminal_t::completed || !completed.result) {
            // The request may have reached the owner even when its reply was
            // lost. The source cannot safely infer the seal state.
            outcome.recovery_required = true;
            co_return outcome;
        }

        if (completed.result->sealed.seal_result
            == runtime::protocol::session_relocation_seal_result_t::sealed)
            outcome.checkpoints.push_back ({source, *session, *completed.result});
    }
    outcome.completed = true;
    co_return outcome;
}

task_t<std::optional<std::vector<runtime::stateful::relocation_session_binding_t>>>
mesh_node_runtime_t::capture_session_bindings (
  std::vector<std::pair<runtime::stateful::object_ref_t, authority_snapshot_t>> participants,
  runtime::protocol::relocation_id_t relocation,
  runtime::protocol::relocation_coordinator_fence_t coordinator,
  zlink::routing_id_t target_node,
  std::uint64_t target_node_generation,
  std::shared_ptr<session_relocation_seal_outcome_t> outcome,
  std::shared_ptr<bool> attempted,
  std::chrono::steady_clock::time_point operation_deadline)
{
    *attempted = true;
    *outcome = co_await seal_bound_sessions (participants, relocation, coordinator,
                                             std::move (target_node), target_node_generation,
                                             _session_relocation_seal_timeout, operation_deadline);
    if (!outcome->completed)
        co_return std::nullopt;
    std::vector<runtime::stateful::relocation_session_binding_t> bindings;
    bindings.reserve (outcome->checkpoints.size ());
    for (const auto &checkpoint : outcome->checkpoints)
        bindings.push_back (make_session_binding (checkpoint));
    co_return bindings;
}

task_t<bool> mesh_node_runtime_t::abort_bound_sessions (
  const std::vector<session_relocation_checkpoint_t> &checkpoints)
{
    if (!_node)
        co_return checkpoints.empty ();
    for (const auto &checkpoint : checkpoints) {
        const auto route = make_session_relocation_abort (checkpoint);
        try {
            if (!co_await _node->route_session_remote (checkpoint.session.session_owner_node,
                                                       route))
                co_return false;
        }
        catch (...) {
            co_return false;
        }
    }
    co_return true;
}

runtime::stateful::relocation_session_binding_t
mesh_node_runtime_t::make_session_binding (const session_relocation_checkpoint_t &checkpoint)
{
    // The envelope encoder assigns participant ids in canonical inventory order.
    return {runtime::protocol::actor_identity_t{checkpoint.source.key,
                                                checkpoint.source.object_generation},
            runtime::protocol::relocation_envelope_session_binding_t{
              .session_owner_node_rid = checkpoint.session.session_owner_node.to_bytes (),
              .session_owner_node_generation = checkpoint.session.session_owner_node_generation,
              .session_owner_id = checkpoint.session.session_owner.owner_id,
              .session_owner_lease_generation =
                static_cast<std::uint64_t> (checkpoint.session.session_owner.lease_generation),
              .session_rid = checkpoint.session.session.to_bytes (),
              .binding_generation = checkpoint.session.binding_generation}};
}

runtime::protocol::session_relocation_route_t mesh_node_runtime_t::make_session_relocation_abort (
  const session_relocation_checkpoint_t &checkpoint) const
{
    auto [actor, binding] = make_session_binding (checkpoint);
    return runtime::protocol::session_relocation_route_t{
      checkpoint.seal.sealed.relocation,
      checkpoint.seal.sealed.coordinator,
      runtime::protocol::relocation_role_t::source,
      std::move (actor),
      std::move (binding.session_owner_node_rid),
      binding.session_owner_node_generation,
      std::move (binding.session_owner_id),
      binding.session_owner_lease_generation,
      std::move (binding.session_rid),
      binding.binding_generation,
      {.action = runtime::protocol::session_relocation_route_action_t::abort,
       .current_authority_owner_generation = checkpoint.source.authority_owner_generation}};
}

task_t<runtime::stateful::relocation_result_t> mesh_node_runtime_t::relocate_application_actor (
  const actor_ref_t &actor,
  const mesh_node_descriptor_t &target,
  const authority_snapshot_t &authority,
  std::chrono::steady_clock::time_point restore_deadline)
{
    const auto blocked = [] {
        return runtime::stateful::relocation_result_t{
          runtime::stateful::relocation_terminal_t::blocked,
          runtime::stateful::relocation_reason_t::restore_failed, std::nullopt};
    };
    if (!_node || target.lifecycle_generation == 0 || target.owner_id.empty ()
        || target.lease_generation <= 0)
        co_return blocked ();
    auto *maintenance = _node->maintenance ();
    const auto source = co_await _node->resolve_actor_async (actor);
    const auto status = _node->status ();
    if (!maintenance || !source || authority.object_generation != source->object_generation
        || authority.authority_owner_generation != source->authority_owner_generation
        || authority.owner.owner_id.empty () || authority.owner.lease_generation <= 0
        || authority.store_version.empty ()
        || authority.allocation.target.node_rid.value () != status.routing_id ().to_string ())
        co_return blocked ();

    const auto deadline_unix_ms = runtime::messaging::request_deadline_unix_ms (restore_deadline);
    runtime::protocol::relocation_id_t relocation;
    try {
        relocation = relocation_ids ().issue ();
    }
    catch (...) {
        co_return blocked ();
    }
    const runtime::protocol::relocation_coordinator_fence_t coordinator{
      authority.owner.owner_id, static_cast<std::uint64_t> (authority.owner.lease_generation),
      status.routing_id ().to_bytes (), status.lifecycle_generation (), authority.store_version};
    auto session_seal = std::make_shared<session_relocation_seal_outcome_t> ();
    auto session_checkpoint_attempted = std::make_shared<bool> (false);

    runtime::stateful::eligible_relocation_unit_t::canonical_wire_context_t wire{
      .relocation = relocation,
      .target_attempt_generation = target.lifecycle_generation,
      .coordinator = coordinator,
      .target_node_routing_id = target.rid.to_bytes (),
      .target_node_generation = target.lifecycle_generation,
      .application_version =
        static_cast<std::uint64_t> (std::max<std::int64_t> (0, target.application_version)),
      .capture_session_bindings =
        [this, source = *source, authority, target, relocation, coordinator, session_seal,
         session_checkpoint_attempted, restore_deadline] () {
            return capture_session_bindings ({{source, authority}}, relocation, coordinator,
                                             target.rid, target.lifecycle_generation, session_seal,
                                             session_checkpoint_attempted, restore_deadline);
        },
      .prepare_target = [this, target, source_status = status, source = *source,
                         stable_type = std::string (
                           ::zlink::framework::detail::actor_ref_access_t::actor_type (actor)),
                         relocation, coordinator, deadline_unix_ms] (
                          const std::vector<runtime::stateful::frozen_object_state_t> &,
                          const runtime::stateful::relocation_payload_manifest_t &manifest)
        -> task_t<runtime::stateful::relocation_reason_t> {
          runtime::protocol::relocation_object_kind_t kind;
          switch (source.kind) {
              case runtime::stateful::object_kind_t::actor:
                  kind = runtime::protocol::relocation_object_kind_t::actor;
                  break;
              case runtime::stateful::object_kind_t::user_spot:
                  kind = runtime::protocol::relocation_object_kind_t::user_spot;
                  break;
              case runtime::stateful::object_kind_t::instance_spot:
                  kind = runtime::protocol::relocation_object_kind_t::instance_spot;
                  break;
              default:
                  co_return runtime::stateful::relocation_reason_t::restore_failed;
          }
          co_return co_await _node->prepare_relocation_remote (
            target.rid,
            runtime::protocol::relocation_prepare_t{
              relocation,
              target.lifecycle_generation,
              coordinator,
              {target.rid.to_bytes (), target.lifecycle_generation, target.owner_id,
               static_cast<std::uint64_t> (target.lease_generation)},
              runtime::protocol::relocation_role_t::source,
              {kind, stable_type, source.key, source.object_generation,
               source.authority_owner_generation},
              source_status.routing_id ().to_bytes (),
              source_status.lifecycle_generation (),
              manifest.total_length,
              manifest.chunk_count,
              manifest.checksum_crc32c,
              static_cast<std::uint64_t> (std::max<std::int64_t> (0, target.application_version)),
              deadline_unix_ms},
            std::chrono::seconds (5));
      },
      .send_state_chunk =
        [this, target] (const runtime::protocol::relocation_state_t &chunk) -> task_t<bool> {
          co_return co_await _node->transport ().send_relocation_control (target.rid.to_bytes (),
                                                                          chunk);
      },
      .send_relocation_data =
        [this, target] (const std::vector<runtime::protocol::relocation_data_t> &records,
                        const runtime::stateful::relocation_ingress_batch_t &) -> task_t<bool> {
          return send_relocation_data_task (_node, target.rid.to_bytes (), records);
      },
      .send_application =
        [this, target] (const runtime::stateful::object_ref_t &owner,
                        const runtime::stateful::turn_record_t &record,
                        std::optional<std::uint64_t> target_authority_generation) {
            _node->forward_relocation_application (
              owner, record, target.rid.to_bytes (), target.lifecycle_generation,
              static_cast<std::uint64_t> (target.lease_generation), _state->default_request_timeout,
              target_authority_generation);
        },
      .send_cutover =
        [this, target] (const runtime::protocol::relocation_cutover_t &cutover) -> task_t<bool> {
          co_return co_await _node->cutover_relocation_remote (target.rid, cutover);
      },
      .restore_deadline = restore_deadline,
      .target_route =
        [this, target] {
            return _node->transport ().peer_route (target.rid.to_bytes (),
                                                   target.lifecycle_generation);
        },
      .abort_target_before_cutover = [] { return true; }};

    configure_relocation_metric_context (
      wire, source->kind,
      std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (actor)));
    std::vector<std::byte> inventory_bytes;
    inventory_bytes.reserve (source->key.size () + sizeof (source->object_generation)
                             + sizeof (source->authority_owner_generation));
    for (const auto value : source->key)
        inventory_bytes.push_back (static_cast<std::byte> (static_cast<unsigned char> (value)));
    for (int shift = 56; shift >= 0; shift -= 8) {
        inventory_bytes.push_back (
          static_cast<std::byte> ((source->object_generation >> shift) & 0xffu));
        inventory_bytes.push_back (
          static_cast<std::byte> ((source->authority_owner_generation >> shift) & 0xffu));
    }
    const auto public_digest = runtime::sha256 (inventory_bytes);
    runtime::stateful::inventory_digest_t inventory_digest{};
    for (std::size_t index = 0; index != inventory_digest.size (); ++index)
        inventory_digest[index] = std::to_integer<std::uint8_t> (public_digest[index]);

    const auto receive_chunk_limit_bytes =
      negotiated_receive_chunk_limit_bytes (actor).value_or (0);
    auto result = co_await maintenance->relocate (
      *source, target.rid.to_string (), {target.owner_id, target.lease_generation},
      256u * 1024u * 1024u, inventory_digest, wire, {}, receive_chunk_limit_bytes);
    if (*session_checkpoint_attempted && !session_seal->completed) {
        result.terminal = session_seal->recovery_required
                            ? runtime::stateful::relocation_terminal_t::recovery_required
                            : runtime::stateful::relocation_terminal_t::blocked;
        result.reason = runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
        co_return result;
    }
    if (result.terminal == runtime::stateful::relocation_terminal_t::blocked) {
        if (!co_await abort_bound_sessions (session_seal->checkpoints)) {
            result.terminal = runtime::stateful::relocation_terminal_t::recovery_required;
            result.reason = runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
        }
    }
    co_return result;
}

task_t<result_t<bool>>
mesh_node_runtime_t::destroy_application_actor (actor_ref_t actor,
                                                std::string expected_store_version)
{
    co_return co_await spot_node_runtime_t (_state->spot_state)
      .destroy_actor (actor, std::nullopt, std::move (expected_store_version));
}

task_t<runtime::stateful::aggregate_relocation_result_t>
mesh_node_runtime_t::relocate_application_unit (
  std::vector<runtime::stateful::object_ref_t> sources,
  std::vector<std::string> stable_types,
  const mesh_node_descriptor_t &target,
  const std::vector<authority_snapshot_t> &authorities,
  std::chrono::steady_clock::time_point restore_deadline)
{
    using namespace runtime::stateful;
    const auto blocked = [] {
        return runtime::stateful::aggregate_relocation_result_t{
          runtime::stateful::relocation_terminal_t::blocked,
          runtime::stateful::relocation_reason_t::restore_failed,
          {}};
    };
    if (!_node || sources.empty () || sources.size () != stable_types.size ()
        || sources.size () != authorities.size () || target.lifecycle_generation == 0
        || target.owner_id.empty () || target.lease_generation <= 0)
        co_return blocked ();
    auto *maintenance = _node->maintenance ();
    const auto status = _node->status ();
    if (!maintenance)
        co_return blocked ();
    for (std::size_t index = 0; index != sources.size (); ++index) {
        if (stable_types[index].empty ()
            || authorities[index].object_generation != sources[index].object_generation
            || authorities[index].authority_owner_generation
                 != sources[index].authority_owner_generation
            || authorities[index].owner.owner_id.empty ()
            || authorities[index].owner.lease_generation <= 0
            || authorities[index].store_version.empty ()
            || authorities[index].allocation.target.node_rid.value ()
                 != status.routing_id ().to_string ())
            co_return blocked ();
    }

    struct participant_input_t
    {
        object_ref_t source;
        std::string stable_type;
        authority_snapshot_t authority;
    };
    std::vector<participant_input_t> input;
    input.reserve (sources.size ());
    for (std::size_t index = 0; index != sources.size (); ++index) {
        input.push_back (
          {std::move (sources[index]), std::move (stable_types[index]), authorities[index]});
    }
    std::sort (input.begin (), input.end (), [] (const auto &left, const auto &right) {
        if (left.source.kind != right.source.kind)
            return left.source.kind < right.source.kind;
        return left.source.key < right.source.key;
    });
    sources.clear ();
    stable_types.clear ();
    for (std::size_t index = 0; index != input.size (); ++index) {
        sources.push_back (input[index].source);
        stable_types.push_back (input[index].stable_type);
    }
    const auto principal =
      std::find_if (input.begin (), input.end (), [] (const auto &participant) {
          return participant.source.kind == object_kind_t::user_spot;
      });
    const auto principal_index =
      principal != input.end ()
        ? static_cast<std::size_t> (std::distance (input.begin (), principal))
        : 0u;

    const auto deadline_unix_ms = runtime::messaging::request_deadline_unix_ms (restore_deadline);
    runtime::protocol::relocation_id_t relocation;
    try {
        relocation = relocation_ids ().issue ();
    }
    catch (...) {
        co_return blocked ();
    }
    const auto &coordinator_authority = input[principal_index].authority;
    const runtime::protocol::relocation_coordinator_fence_t coordinator{
      coordinator_authority.owner.owner_id,
      static_cast<std::uint64_t> (coordinator_authority.owner.lease_generation),
      status.routing_id ().to_bytes (), status.lifecycle_generation (),
      coordinator_authority.store_version};
    std::vector<std::pair<object_ref_t, authority_snapshot_t>> session_participants;
    session_participants.reserve (input.size ());
    for (const auto &participant : input)
        session_participants.emplace_back (participant.source, participant.authority);
    auto session_seal = std::make_shared<session_relocation_seal_outcome_t> ();
    auto session_checkpoint_attempted = std::make_shared<bool> (false);
    eligible_relocation_unit_t::canonical_wire_context_t wire{
      .relocation = relocation,
      .target_attempt_generation = target.lifecycle_generation,
      .coordinator = coordinator,
      .target_node_routing_id = target.rid.to_bytes (),
      .target_node_generation = target.lifecycle_generation,
      .application_version =
        static_cast<std::uint64_t> (std::max<std::int64_t> (0, target.application_version)),
      .capture_session_bindings =
        [this, session_participants, target, relocation, coordinator, session_seal,
         session_checkpoint_attempted, restore_deadline] () {
            return capture_session_bindings (session_participants, relocation, coordinator,
                                             target.rid, target.lifecycle_generation, session_seal,
                                             session_checkpoint_attempted, restore_deadline);
        },
      .prepare_target =
        [this, target, status, sources, stable_types, principal_index, relocation, coordinator,
         deadline_unix_ms] (const std::vector<frozen_object_state_t> &,
                            const runtime::stateful::relocation_payload_manifest_t &manifest)
        -> task_t<runtime::stateful::relocation_reason_t> {
          runtime::protocol::relocation_object_kind_t kind;
          switch (sources[principal_index].kind) {
              case object_kind_t::actor:
                  kind = runtime::protocol::relocation_object_kind_t::actor;
                  break;
              case object_kind_t::user_spot:
                  kind = runtime::protocol::relocation_object_kind_t::user_spot;
                  break;
              case object_kind_t::instance_spot:
                  kind = runtime::protocol::relocation_object_kind_t::instance_spot;
                  break;
              default:
                  co_return runtime::stateful::relocation_reason_t::restore_failed;
          }
          co_return co_await _node->prepare_relocation_remote (
            target.rid,
            runtime::protocol::relocation_prepare_t{
              relocation,
              target.lifecycle_generation,
              coordinator,
              {target.rid.to_bytes (), target.lifecycle_generation, target.owner_id,
               static_cast<std::uint64_t> (target.lease_generation)},
              runtime::protocol::relocation_role_t::source,
              {kind, stable_types[principal_index], sources[principal_index].key,
               sources[principal_index].object_generation,
               sources[principal_index].authority_owner_generation},
              status.routing_id ().to_bytes (),
              status.lifecycle_generation (),
              manifest.total_length,
              manifest.chunk_count,
              manifest.checksum_crc32c,
              static_cast<std::uint64_t> (std::max<std::int64_t> (0, target.application_version)),
              deadline_unix_ms},
            std::chrono::seconds (5));
      },
      .send_state_chunk =
        [this, target] (const runtime::protocol::relocation_state_t &chunk) -> task_t<bool> {
          co_return co_await _node->transport ().send_relocation_control (target.rid.to_bytes (),
                                                                          chunk);
      },
      .send_relocation_data =
        [this, target] (const std::vector<runtime::protocol::relocation_data_t> &records,
                        const relocation_ingress_batch_t &) -> task_t<bool> {
          return send_relocation_data_task (_node, target.rid.to_bytes (), records);
      },
      .send_application =
        [this, target] (const runtime::stateful::object_ref_t &owner,
                        const runtime::stateful::turn_record_t &record,
                        std::optional<std::uint64_t> target_authority_generation) {
            _node->forward_relocation_application (
              owner, record, target.rid.to_bytes (), target.lifecycle_generation,
              static_cast<std::uint64_t> (target.lease_generation), _state->default_request_timeout,
              target_authority_generation);
        },
      .send_cutover =
        [this, target] (const runtime::protocol::relocation_cutover_t &cutover) -> task_t<bool> {
          co_return co_await _node->cutover_relocation_remote (target.rid, cutover);
      },
      .restore_deadline = restore_deadline,
      .target_route =
        [this, target] {
            return _node->transport ().peer_route (target.rid.to_bytes (),
                                                   target.lifecycle_generation);
        },
      .abort_target_before_cutover = [] { return true; }};

    configure_relocation_metric_context (wire, input[principal_index].source.kind,
                                         input[principal_index].stable_type);
    std::vector<std::byte> inventory;
    for (const auto &source : sources) {
        for (const auto value : source.key)
            inventory.push_back (static_cast<std::byte> (static_cast<unsigned char> (value)));
        for (int shift = 56; shift >= 0; shift -= 8) {
            inventory.push_back (static_cast<std::byte> (source.object_generation >> shift));
            inventory.push_back (
              static_cast<std::byte> (source.authority_owner_generation >> shift));
        }
    }
    const auto public_digest = runtime::sha256 (inventory);
    runtime::stateful::inventory_digest_t digest{};
    for (std::size_t index = 0; index != digest.size (); ++index)
        digest[index] = std::to_integer<std::uint8_t> (public_digest[index]);
    const auto receive_chunk_limit_bytes = negotiated_receive_chunk_limit_bytes (sources);
    if (sources.size () == 1) {
        auto result = co_await maintenance->relocate (
          sources.front (), target.rid.to_string (), {target.owner_id, target.lease_generation},
          256u * 1024u * 1024u, digest, wire, {}, receive_chunk_limit_bytes);
        if (*session_checkpoint_attempted && !session_seal->completed) {
            result.terminal = session_seal->recovery_required
                                ? relocation_terminal_t::recovery_required
                                : relocation_terminal_t::blocked;
            result.reason = runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
        }
        if (result.terminal == relocation_terminal_t::blocked) {
            if (!co_await abort_bound_sessions (session_seal->checkpoints)) {
                result.terminal = relocation_terminal_t::recovery_required;
                result.reason =
                  runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
            }
        }
        co_return runtime::stateful::aggregate_relocation_result_t{
          result.terminal, result.reason, {}, result.replay_records, result.target_handoff};
    }
    auto result = co_await maintenance->relocate_aggregate (
      sources, target.rid.to_string (), {target.owner_id, target.lease_generation},
      256u * 1024u * 1024u, digest, wire, {}, receive_chunk_limit_bytes);
    if (*session_checkpoint_attempted && !session_seal->completed) {
        result.terminal = session_seal->recovery_required ? relocation_terminal_t::recovery_required
                                                          : relocation_terminal_t::blocked;
        result.reason = runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
    }
    if (result.terminal == relocation_terminal_t::blocked) {
        if (!co_await abort_bound_sessions (session_seal->checkpoints)) {
            result.terminal = relocation_terminal_t::recovery_required;
            result.reason = runtime::stateful::relocation_reason_t::bound_session_fence_incomplete;
        }
    }
    co_return result;
}

void mesh_node_runtime_t::configure_session_route_owner (
  std::function<std::optional<location_owner_token_t> ()> owner_resolver)
{
    if (!owner_resolver)
        throw configuration_error ("Session route owner resolver is required");
    _session_route_owner_resolver = std::move (owner_resolver);
    if (_node)
        _node->configure_session_route_owner (_session_route_owner_resolver);
}

std::optional<location_owner_token_t> mesh_node_runtime_t::session_route_owner () const
{
    return _session_route_owner_resolver ? _session_route_owner_resolver () : std::nullopt;
}

void mesh_node_runtime_t::configure_operation_owner_resolver (
  runtime::mesh::raw_mesh_node_owner_t::operation_owner_resolver_t resolver)
{
    if (_node)
        throw configuration_error (
          "Request operation owners must be configured before MeshNode start");
    _operation_owner_resolver = std::move (resolver);
}

std::optional<runtime::mesh::raw_mesh_node_owner_t::operation_owner_t>
mesh_node_runtime_t::local_operation_owner (runtime::foundation::call_id_t operation,
                                            std::uint64_t reply_route_id) const
{
    std::lock_guard lock (_peer_callback_gate->mutex);
    return _node ? _node->transport ().local_operation_owner (operation, reply_route_id)
                 : std::nullopt;
}

void mesh_node_runtime_t::configure_stateful_dispatch (
  stateful_dispatch_configuration_t configuration, runtime::live_location_reader_t *sources)
{
    if (!std::visit ([] (const auto &value) { return static_cast<bool> (value); }, configuration))
        throw configuration_error ("Stateful dispatch authority resolver is required");
    if (_node)
        throw configuration_error ("Stateful dispatch must be configured before MeshNode start");
    _stateful_dispatch_configuration = std::move (configuration);
    _request_sources = sources;
}

void mesh_node_runtime_t::configure_bound_session_operations (
  host::bound_session_operations_t operations)
{
    if (!operations.bind || !operations.send || !operations.replaced)
        throw configuration_error ("Bound Session operations must all be configured");
    if (_node)
        throw configuration_error (
          "Bound Session operations must be configured before MeshNode start");
    _bound_session_operations = std::move (operations);
}

void mesh_node_runtime_t::configure_late_session_route_update (
  std::function<void (const runtime::protocol::session_relocation_route_t &)> reporter)
{
    if (!reporter)
        throw configuration_error ("late Session route reporter is required");
    if (_node)
        throw configuration_error (
          "late Session route reporter must be configured before MeshNode start");
    _late_session_route_update_reporter = std::move (reporter);
}

mesh_node_runtime_t::message_follow_subscription_id_t
mesh_node_runtime_t::subscribe_message_follow_invalidation (
  std::function<void (const runtime::protocol::message_follow_notice_t &)> handler)
{
    if (!handler)
        throw std::invalid_argument ("Message Follow invalidation handler is required");
    auto state = std::make_shared<message_follow_subscription_state_t> (std::move (handler));
    return _message_follow_subscription_lane
      .run ([&] {
          auto subscription_id = _next_message_follow_subscription_id++;
          while (subscription_id == 0 || _message_follow_subscriptions.contains (subscription_id)) {
              subscription_id = _next_message_follow_subscription_id++;
          }
          _message_follow_subscriptions.emplace (subscription_id, std::move (state));
          return subscription_id;
      })
      .get ();
}

void mesh_node_runtime_t::unsubscribe_message_follow_invalidation (
  message_follow_subscription_id_t subscription_id) noexcept
{
    std::shared_ptr<message_follow_subscription_state_t> state;
    _message_follow_subscription_lane
      .run ([&] {
          const auto found = _message_follow_subscriptions.find (subscription_id);
          if (found == _message_follow_subscriptions.end ())
              return;
          state = std::move (found->second);
          _message_follow_subscriptions.erase (found);
      })
      .get ();
    if (!state)
        return;
    state->deactivate_and_wait ();
}

void mesh_node_runtime_t::dispatch_message_follow (
  const runtime::protocol::message_follow_notice_t &notice)
{
    spot_node_runtime_t spot (_state->spot_state);
    spot.invalidate_message_follow_route (notice);
    std::vector<std::shared_ptr<message_follow_subscription_state_t>> subscriptions;
    std::function<void (const runtime::protocol::actor_route_fence_t &)> actor_invalidator;
    _message_follow_subscription_lane
      .run ([&] {
          subscriptions.reserve (_message_follow_subscriptions.size ());
          for (const auto &[_, subscription] : _message_follow_subscriptions)
              subscriptions.push_back (subscription);
          actor_invalidator = _actor_route_invalidator;
      })
      .get ();
    if (actor_invalidator) {
        if (const auto *source =
              std::get_if<runtime::protocol::actor_route_fence_t> (&notice.source)) {
            try {
                actor_invalidator (*source);
            }
            catch (...) {
            }
        }
    }
    for (const auto &subscription : subscriptions) {
        if (!subscription->begin_dispatch ())
            continue;
        struct dispatch_guard_t
        {
            message_follow_subscription_state_t *state;
            message_follow_subscription_state_t::dispatch_frame_t frame;

            explicit dispatch_guard_t (message_follow_subscription_state_t *value) :
                state (value), frame{value, message_follow_subscription_state_t::current_dispatch}
            {
                message_follow_subscription_state_t::current_dispatch = &frame;
            }

            ~dispatch_guard_t ()
            {
                state->finish_dispatch ();
                message_follow_subscription_state_t::current_dispatch = frame.previous;
            }
        } dispatch_guard (subscription.get ());
        try {
            subscription->handler (notice);
        }
        catch (...) {
        }
    }
}

task_t<bool> mesh_node_runtime_t::activate_instance_spot_remote (
  const zlink::routing_id_t &target_node,
  runtime::protocol::instance_spot_activation_header_t request,
  std::optional<std::vector<std::uint8_t>> metadata,
  runtime::protocol::application_payload_t application_payload,
  std::chrono::milliseconds timeout,
  host::instance_spot_activation_completion_t completion)
{
    if (!_node)
        co_return false;
    co_return co_await _node->activate_instance_spot_remote (
      target_node, std::move (request), std::move (metadata), std::move (application_payload),
      timeout, std::move (completion));
}

task_t<bool> mesh_node_runtime_t::send_instance_spot_activation_remote (
  const zlink::routing_id_t &target_node,
  runtime::protocol::instance_spot_activation_header_t request,
  std::optional<std::vector<std::uint8_t>> metadata,
  runtime::protocol::application_payload_t application_payload)
{
    if (!_node)
        co_return false;
    co_return co_await _node->send_instance_spot_activation_remote (
      target_node, std::move (request), std::move (metadata), std::move (application_payload));
}

void mesh_node_runtime_t::request_stop (const std::shared_ptr<mesh_node_runtime_t> &node)
{
    if (!node->_node)
        return;
    // Target terminals can still own parked application requests.
    const auto failures = node->_state->spot_state->runtime_failures ();
    node->_active_application_callbacks.fetch_add (1, std::memory_order_relaxed);
    try {
        auto sealed = node->_node->seal_relocation_targets ();
        detail::observe_task_terminal (sealed, [node, failures] (const result_t<void> &result) {
            if (!result)
                failures->report (result.exception ());
            node->application_work_finished ();
        });
    }
    catch (...) {
        node->application_work_finished ();
        throw;
    }
}

void mesh_node_runtime_t::cancel_pending_dispatch_waits () noexcept
{
    spot_node_runtime_t (_state->spot_state).cancel_dispatch_waits ();
}

void mesh_node_runtime_t::stop ()
{
    // Stop timer producers before draining their serial/worker consumers, and
    // keep application instances alive until every admitted callback settles.
    spot_node_runtime_t spot_runtime (_state->spot_state);
    spot_runtime.request_stop ();
    spot_runtime.cancel_timers ();
    spot_runtime.cancel_pending_dispatch ();
    /* Seal new submissions first, then let every synchronous operation that
     * is already waiting on a completion settle at its original deadline.
     * The hosted-service drain also waits for callback-owned reservations.
     * Publishing the stopping terminal before this barrier would turn an
     * admitted Message Follow reply into shutdown and clear its slot. */
    {
        std::unique_lock completion_lock (_completion_mutex);
        _completion_ready.wait (completion_lock, [this] {
            return _active_completion_waiters.load (std::memory_order_acquire) == 0;
        });
    }
    _completion_ready.notify_all ();
    _state->lane.run_sync ([&] {
        _state->runtime_peer_connect = {};
        _state->runtime_peer_disconnect = {};
    });
    {
        std::unique_lock callback_lock (_peer_callback_gate->mutex);
        _peer_callback_gate->stopping = true;
        _peer_callback_gate->changed.wait (callback_lock,
                                           [this] { return _peer_callback_gate->active == 0; });
    }
    spot_runtime.cancel_pending_work (
      _delay_owner ? _delay_owner->stop_deadline ().value_or (std::chrono::steady_clock::now ())
                   : std::chrono::steady_clock::now ());
    if (!_node) {
        spot_runtime.release_native_handles ();
        return;
    }
    _node->transport ().mailbox ().bind_application_dispatch ({}, {});
    _node->transport ().clear_peer_connection_intents ();
    for (auto &[_, spot] : _spots)
        (void) spot.close ();
    _spots.clear ();
    _node->close ();
    spot_runtime.detach_native_node ();
    spot_runtime.release_native_handles ();
    std::shared_ptr<host::public_host_runtime_t> retired_node;
    {
        std::lock_guard lock (_peer_callback_gate->mutex);
        retired_node = std::move (_node);
    }
}

void mesh_node_runtime_t::configure_peer_reconcile (
  std::function<void (const std::vector<std::uint8_t> &)> request)
{
    if (_node)
        _node->configure_peer_reconcile (std::move (request));
}

void mesh_node_runtime_t::connect_peer (const zlink::routing_id_t &expected_routing_id,
                                        const std::string &endpoint,
                                        std::uint64_t expected_lifecycle_generation,
                                        std::string security_identity,
                                        bool automatic)
{
    if (!_node || endpoint.empty ())
        return;
    const auto node = _node;
    node->transport ().connect_peer_intent (endpoint, expected_routing_id,
                                            expected_lifecycle_generation,
                                            std::move (security_identity), automatic);
}

task_t<void> mesh_node_runtime_t::connect_peer_async (zlink::routing_id_t expected_routing_id,
                                                      std::string endpoint,
                                                      std::uint64_t expected_lifecycle_generation,
                                                      std::string security_identity,
                                                      bool automatic)
{
    if (!_node || endpoint.empty ())
        co_return;
    const auto node = _node;
    co_await node->transport ().connect_peer_intent_async (
      endpoint, expected_routing_id, expected_lifecycle_generation, std::move (security_identity),
      automatic);
}

void mesh_node_runtime_t::connect_peer (const std::string &endpoint, std::string security_identity)
{
    if (!_node || endpoint.empty ())
        return;
    const auto node = _node;
    node->transport ().connect_peer_intent (endpoint, std::nullopt, 0, "default", false);
    static_cast<void> (security_identity);
}

void mesh_node_runtime_t::expect_peer (const zlink::routing_id_t &expected_routing_id,
                                       const std::string &endpoint,
                                       std::uint64_t expected_lifecycle_generation,
                                       std::string security_identity)
{
    if (!_node || endpoint.empty ())
        return;
    _node->expect_peer (endpoint, expected_routing_id, expected_lifecycle_generation,
                        std::move (security_identity));
}

void mesh_node_runtime_t::forget_peer (const zlink::routing_id_t &expected_routing_id,
                                       const std::string &endpoint)
{
    if (!_node || endpoint.empty ())
        return;
    _node->forget_peer (endpoint, expected_routing_id);
}

task_t<void> mesh_node_runtime_t::expect_peer_async (zlink::routing_id_t expected_routing_id,
                                                     std::string endpoint,
                                                     std::uint64_t expected_lifecycle_generation,
                                                     std::string security_identity)
{
    if (!_node || endpoint.empty ())
        co_return;
    const auto node = _node;
    co_await node->expect_peer_async (endpoint, expected_routing_id, expected_lifecycle_generation,
                                      std::move (security_identity));
}

task_t<void> mesh_node_runtime_t::forget_peer_async (zlink::routing_id_t expected_routing_id,
                                                     std::string endpoint)
{
    if (!_node || endpoint.empty ())
        co_return;
    const auto node = _node;
    co_await node->forget_peer_async (endpoint, expected_routing_id);
}

void mesh_node_runtime_t::disconnect_peer (const std::string &endpoint) noexcept
{
    if (!_node || endpoint.empty ())
        return;
    const auto node = _node;
    try {
        node->transport ().disconnect_peer_intent (endpoint);
    }
    catch (...) {
    }
}

void mesh_node_runtime_t::disconnect_peer (const zlink::routing_id_t &expected_routing_id,
                                           const std::string &endpoint,
                                           bool automatic) noexcept
{
    if (!_node || endpoint.empty ())
        return;
    const auto node = _node;
    (void) _state->spot_state->runtime_failures ()->capture ([&] {
        const bool manual = automatic && _state->lane.run_sync ([&] {
            return retains_manual_peer_owned (*_state, expected_routing_id, endpoint);
        });
        if (!manual)
            node->transport ().disconnect_peer_intent (expected_routing_id, endpoint, automatic);
    });
}

bool mesh_node_runtime_t::retains_manual_peer_owned (const mesh_node_builder_state_t &state,
                                                     const zlink::routing_id_t &expected_routing_id,
                                                     const std::string &endpoint)
{
    return std::any_of (state.peer_connections.begin (), state.peer_connections.end (),
                        [&] (const auto &configured) {
                            return configured.endpoint == endpoint
                                   || (configured.expected_routing_id
                                       && *configured.expected_routing_id == expected_routing_id);
                        });
}

task_t<void> mesh_node_runtime_t::disconnect_peer_async (zlink::routing_id_t expected_routing_id,
                                                         std::string endpoint,
                                                         bool automatic)
{
    if (!_node || endpoint.empty ())
        co_return;
    const auto node = _node;
    try {
        bool manual = false;
        if (automatic) {
            manual =
              co_await _state->lane.run_task ([state = _state, endpoint, expected_routing_id] {
                  return retains_manual_peer_owned (*state, expected_routing_id, endpoint);
              });
        }
        if (!manual)
            co_await node->transport ().disconnect_peer_intent_async (expected_routing_id, endpoint,
                                                                      automatic);
    }
    catch (...) {
        (void) _state->spot_state->runtime_failures ()->capture ([] { throw; });
    }
}

task_t<host::spot_handle_t> mesh_node_runtime_t::get_or_create_spot_async (std::string spot_id)
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    const auto &key = spot_id;
    if (const auto found = _spots.find (key); found != _spots.end ())
        co_return found->second;
    auto spot = co_await _node->get_or_create_spot_async (spot_id);
    _spots.emplace (key, spot);
    co_return spot;
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_spot (const std::string &source_spot_id,
                                   const zlink::routing_id_t &target_node_rid,
                                   const std::string &target_spot_id,
                                   std::uint64_t target_spot_generation,
                                   const std::vector<zlink::message_t> &parts,
                                   std::vector<std::uint8_t> metadata)
{
    auto source = co_await get_or_create_spot_async (source_spot_id);
    co_return co_await source.send_to_spot (target_node_rid, target_spot_id, target_spot_generation,
                                            parts, zlink::send_flags_t::dontwait, metadata);
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::request_to_spot (const std::string &source_spot_id,
                                      const zlink::routing_id_t &target_node_rid,
                                      const std::string &target_spot_id,
                                      std::uint64_t target_spot_generation,
                                      const std::vector<zlink::message_t> &parts,
                                      host::pending_operation_t &operation_id,
                                      std::chrono::milliseconds timeout,
                                      std::vector<std::uint8_t> metadata)
{
    auto source = co_await get_or_create_spot_async (source_spot_id);
    co_return co_await source.request_to_spot (target_node_rid, target_spot_id,
                                               target_spot_generation, parts, operation_id,
                                               zlink::send_flags_t::none, timeout, metadata);
}

host::actor_handle_t
mesh_node_runtime_t::create_actor (std::string actor_type,
                                   std::string actor_id,
                                   const std::vector<zlink::message_t> &creation_parts,
                                   std::chrono::milliseconds timeout)
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    if (actor_id.empty ()) {
        throw configuration_error ("actor id is required");
    }
    (void) creation_parts;
    (void) timeout;
    return _node->create_actor (std::move (actor_type), std::move (actor_id));
}

task_t<zlink::submit_result_t> mesh_node_runtime_t::send_to_actor (
  const actor_ref_t &target,
  const std::vector<zlink::message_t> &parts,
  std::vector<std::uint8_t> metadata,
  std::uint64_t authority_owner_generation,
  std::uint64_t owner_lease_generation,
  std::optional<runtime::protocol::actor_message_header_t::bound_session_source_t>
    bound_session_source,
  std::uint64_t node_generation)
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    co_return co_await _node->send_to_actor (target, parts, metadata, authority_owner_generation,
                                             owner_lease_generation,
                                             std::move (bound_session_source), node_generation);
}

task_t<zlink::submit_result_t> mesh_node_runtime_t::request_to_actor (
  const actor_ref_t &target,
  const std::vector<zlink::message_t> &parts,
  host::pending_operation_t &operation_id,
  std::chrono::milliseconds timeout,
  std::vector<std::uint8_t> metadata,
  std::uint64_t authority_owner_generation,
  std::uint64_t owner_lease_generation,
  std::optional<runtime::protocol::actor_message_header_t::bound_session_source_t>
    bound_session_source,
  std::uint64_t node_generation)
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    co_return co_await _node->request_to_actor (target, parts, operation_id, timeout, metadata,
                                                authority_owner_generation, owner_lease_generation,
                                                std::move (bound_session_source), node_generation);
}

zlink::context_t &mesh_node_runtime_t::native_context ()
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    return _node->transport ().context ();
}

std::size_t mesh_node_runtime_t::admitted_peer_count () const
{
    if (!_node) {
        return 0;
    }
    const auto peers = _node->transport ().topology ().peers ();
    return std::count_if (peers.begin (), peers.end (),
                          [] (const auto &peer) { return peer.ready; });
}

bool mesh_node_runtime_t::has_admitted_peer (const zlink::routing_id_t &peer_rid,
                                             std::uint64_t lifecycle_generation) const
{
    if (!_node || lifecycle_generation == 0)
        return false;
    const auto peer = _node->transport ().topology ().peer (peer_rid.to_bytes ());
    return peer && peer->ready && peer->descriptor.lifecycle_generation == lifecycle_generation
           && peer->descriptor.state == runtime::mesh::service_node_state_t::serving;
}

bool mesh_node_runtime_t::has_admitted_peer (const zlink::routing_id_t &peer_rid) const
{
    if (!_node)
        return false;
    const auto peer = _node->transport ().topology ().peer (peer_rid.to_bytes ());
    return peer && peer->ready
           && peer->descriptor.state == runtime::mesh::service_node_state_t::serving;
}

std::optional<std::uint64_t>
mesh_node_runtime_t::admitted_peer_epoch (const zlink::routing_id_t &peer_rid,
                                          std::uint64_t lifecycle_generation) const
{
    if (!_node || lifecycle_generation == 0)
        return std::nullopt;
    const auto peer = _node->transport ().topology ().peer (peer_rid.to_bytes ());
    if (!peer || !peer->ready || peer->descriptor.lifecycle_generation != lifecycle_generation
        || peer->descriptor.state != runtime::mesh::service_node_state_t::serving)
        return std::nullopt;
    return peer->admission_epoch;
}

void mesh_node_runtime_t::signal_dispatch_activity ()
{
    if (_node)
        _node->signal_dispatch_activity ();
}

host::public_host_runtime_t &mesh_node_runtime_t::native_node ()
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    return *_node;
}


result_t<actor_ref_t>
mesh_node_runtime_t::create_application_actor (std::string actor_type,
                                               std::string actor_id,
                                               const std::optional<zlink::message_t> &,
                                               std::chrono::milliseconds timeout)
{
    _state->spot_state->lane
      .run ([&] {
          _state->spot_state->actor_types_by_id[actor_id] = actor_type;
          _state->spot_state->mesh_runtime_owned_native_actor_ids.insert (actor_id);
      })
      .get ();
    try {
        auto native = create_actor (actor_type, actor_id, {}, timeout);
        _state->spot_state->lane
          .run ([&] { _state->spot_state->core_actor_membership_epochs.try_emplace (actor_id, 1); })
          .get ();
        return result_t<actor_ref_t>::success (native.ref ());
    }
    catch (const std::exception &error) {
        _state->spot_state->lane
          .run ([&] {
              _state->spot_state->actor_types_by_id.erase (actor_id);
              _state->spot_state->mesh_runtime_owned_native_actor_ids.erase (actor_id);
          })
          .get ();
        return result_t<actor_ref_t>::failure (framework_error_kind_t::internal_failure,
                                               error.what ());
    }
}

task_t<actor_ref_t>
mesh_node_runtime_t::create_application_actor_async (std::string actor_type,
                                                     std::string actor_id,
                                                     std::uint64_t object_generation,
                                                     std::uint64_t authority_owner_generation)
{
    // State lanes §blocking boundary (06:211-226): this internal coroutine awaits its lane turns.
    co_await _state->spot_state->lane.run_task ([&] {
        _state->spot_state->actor_types_by_id[actor_id] = actor_type;
        _state->spot_state->mesh_runtime_owned_native_actor_ids.insert (actor_id);
    });
    std::string failure;
    try {
        if (!_node)
            throw configuration_error ("MeshNode has not started");
        const auto &descriptor = _node->transport ().startup_descriptor ();
        auto native = co_await _node->create_reserved_actor_async (
          actor_type, runtime::stateful::object_ref_t{
                        runtime::stateful::object_kind_t::actor, actor_id, object_generation,
                        authority_owner_generation, descriptor.mesh_name,
                        zlink::routing_id_t::from (descriptor.node_routing_id).to_string ()});
        co_await _state->spot_state->lane.run_task (
          [&] { _state->spot_state->core_actor_membership_epochs.try_emplace (actor_id, 1); });
        co_return native.ref ();
    }
    catch (const std::exception &error) {
        failure = error.what ();
    }
    // A handler cannot co_await; the registration is withdrawn after it.
    co_await _state->spot_state->lane.run_task ([&] {
        _state->spot_state->actor_types_by_id.erase (actor_id);
        _state->spot_state->mesh_runtime_owned_native_actor_ids.erase (actor_id);
    });
    co_return result_t<actor_ref_t>::failure (framework_error_kind_t::internal_failure, failure);
}

struct mesh_node_runtime_t::remote_actor_join_state_t
{
    actor_ref_t actor;
    runtime::spot_address_t target;
    zlink::message_t request;
    std::chrono::milliseconds timeout;
    std::optional<zlink::routing_id_t> bound_session_node_rid;
    std::optional<zlink::routing_id_t> bound_session_rid;
    std::string application_packet_name;
    std::string application_content_type;
    std::shared_ptr<runtime::spot_address_resolver_t> route_resolver;

    bool has_typed_application_payload () const noexcept
    {
        return !application_packet_name.empty () && !application_content_type.empty ();
    }

    bool has_incomplete_typed_application_payload () const noexcept
    {
        return application_packet_name.empty () != application_content_type.empty ();
    }

    std::optional<spot_id_t> source_spot;
    std::uint64_t source_spot_generation = 0;
    runtime::stateful::object_ref_t source_actor;
    std::optional<authority_snapshot_t> source_authority;
    std::vector<std::uint8_t> source_node_rid;
    std::uint64_t source_node_generation = 0;
    std::string source_mesh_name;
    std::uint64_t source_owner_lease_generation = 0;
    std::string transfer_id;
    runtime::protocol::relocation_id_t relocation;
    runtime::protocol::relocation_coordinator_fence_t relocation_coordinator;
    bool target_entry = false;
    std::uint64_t target_application_version = 0;
    std::uint64_t completion_operation_id_high = 0;
    std::uint64_t completion_operation_id_low = 0;
    std::uint64_t actor_authority_owner_generation = 0;
    std::optional<std::uint64_t> committed_actor_authority_owner_generation;
    std::vector<std::uint8_t> admission_payload;
    std::string admission_reply_content_type;
    session_relocation_seal_outcome_t session_seal;
    std::string relocation_content_type;
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now () + timeout;
    std::uint64_t deadline_unix_ms = runtime::messaging::request_deadline_unix_ms (deadline);
};

task_t<std::chrono::milliseconds> mesh_node_runtime_t::await_actor_relocation_publication (
  const actor_ref_t &actor, std::chrono::steady_clock::time_point deadline)
{
    if (_node && _user_spot_store) {
        const auto read = co_await runtime::observe_until (
          _user_spot_store->read_authority (
            runtime::actor_authority_key (actor.actor_id ().value ())),
          deadline);
        const auto *current = std::get_if<authority_snapshot_t> (&read.value ());
        if (current && current->object_generation == actor.object_generation ()
            && current->allocation.target.node_rid.value () == actor.node_rid ().value ())
            co_await _node->await_relocation_publication (*current, deadline);
    }
    const auto remaining = deadline - std::chrono::steady_clock::now ();
    if (remaining <= std::chrono::steady_clock::duration::zero ())
        throw framework_exception_t (framework_error_kind_t::deadline_exceeded,
                                     "Actor Join deadline expired");
    co_return std::chrono::ceil<std::chrono::milliseconds> (remaining);
}

task_t<actor_join_reply_t> mesh_node_runtime_t::join_application_actor_to_entry_spot (
  actor_ref_t actor,
  mesh_node_descriptor_t target,
  zlink::message_t request,
  std::chrono::milliseconds timeout,
  std::optional<zlink::routing_id_t> bound_session_node_rid,
  std::optional<zlink::routing_id_t> bound_session_rid)
{
    spot_node_runtime_t spots (_state->spot_state);
    const auto source = spots.actor_spot (actor);
    if (target.rid != _node->status ().routing_id ()) {
        if (!target.entry_spot_id || target.lifecycle_generation == 0
            || target.lease_generation <= 0)
            co_return result_t<actor_join_reply_t>::failure (
              framework_error_kind_t::unavailable, "Entry Spot descriptor is unavailable");
        runtime::spot_address_t address{.mesh_name = target.mesh_name,
                                        .node_rid = target.rid,
                                        .spot_id = *target.entry_spot_id,
                                        .spot_generation = target.lifecycle_generation,
                                        .store_version =
                                          std::to_string (target.descriptor_revision),
                                        .object_generation = target.lifecycle_generation,
                                        .authority_owner_generation = target.lifecycle_generation,
                                        .owner = {target.owner_id, target.lease_generation},
                                        .node_generation = target.lifecycle_generation};
        auto state = std::make_shared<remote_actor_join_state_t> (remote_actor_join_state_t{
          actor, std::move (address), request, timeout, std::move (bound_session_node_rid),
          std::move (bound_session_rid), "ZLinkFrameworkActorJoinRequest", "application/json"});
        state->source_spot = source;
        state->target_entry = true;
        co_return co_await join_remote_application_actor_to_spot (
          std::move (state),
          observed_spot_authority_t{target.lifecycle_generation, target.lifecycle_generation,
                                    static_cast<std::uint64_t> (target.lease_generation)});
    }
    timeout = co_await await_actor_relocation_publication (actor, std::chrono::steady_clock::now ()
                                                                    + timeout);
    auto joined = std::make_shared<task_completion_source_t<result_t<actor_join_reply_t>>> ();
    host::pending_operation_t operation;
    const auto submitted = co_await submit_application_actor_entry_spot_join (
      actor, node_rid_t::from_string (target.rid.to_string ()), request, timeout, operation,
      [joined] (result_t<actor_join_reply_t> reply) mutable {
          joined->complete (result_t<result_t<actor_join_reply_t>>::success (std::move (reply)));
      });
    if (!submitted)
        co_return detail::propagate_failure<actor_join_reply_t> (submitted,
                                                                 "Actor entry Spot join failed");
    auto reply = co_await joined->task ();
    const auto delivered =
      co_await deliver_actor_join (actor, source, operation.id.high, operation.id.low, reply);
    if (!delivered)
        co_return detail::propagate_failure<actor_join_reply_t> (
          delivered, "Entry Actor Join completion callback failed");
    if (reply && reply.value ().result_code == 0) {
        const auto opened = co_await spots.open_local_actor_handoff (reply.value ().actor);
        if (!opened)
            co_return detail::propagate_failure<actor_join_reply_t> (
              opened, "Entry Actor handoff prefix could not be opened");
    }
    co_return reply;
}

void mesh_node_runtime_t::settle_application_actor_creation (const actor_ref_t &actor, bool ready)
{
    spot_node_runtime_t spots (_state->spot_state);
    if (!ready) {
        spots.cancel_local_actor_handoff (actor);
        return;
    }
    auto opened = spots.open_local_actor_handoff (actor);
    detail::observe_task_completion (opened, [state = _state->spot_state] (
                                               const result_t<result_t<void>> &completion) {
        const auto result =
          completion ? completion.value ()
                     : detail::propagate_failure<void> (completion, "Actor handoff opening failed");
        if (!result)
            state->runtime_failures ()->report (result.exception ());
    });
}

task_t<result_t<void>>
mesh_node_runtime_t::submit_application_actor_entry_spot_join (actor_ref_t actor,
                                                               node_rid_t target_node,
                                                               zlink::message_t request,
                                                               std::chrono::milliseconds timeout,
                                                               host::pending_operation_t &operation,
                                                               actor_join_completion_t completion)
{
    if (!completion)
        co_return result_t<void>::failure (framework_error_kind_t::internal_failure,
                                           "Actor entry Spot join completion is required");
    std::optional<runtime::stateful::object_ref_t> current;
    if (_node)
        current = co_await _node->resolve_actor_async (actor);
    if (!current)
        co_return result_t<void>::failure (framework_error_kind_t::not_found,
                                           "local Actor handle was not found");

    host::actor_handle_t handle (_node, actor, *current);
    auto pending = operation.completion->task ();
    detail::observe_task_completion (
      pending, [actor, state = _state, completion = std::move (completion)] (
                 const result_t<operation_completion_t> &result) mutable {
          if (!result) {
              completion (detail::propagate_failure<actor_join_reply_t> (
                result, "Actor entry Spot join completion failed"));
              return;
          }
          completion (actor_join_reply_from_completion (result.value ().record,
                                                        result.value ().parts, actor, state));
      });
    const std::vector<zlink::message_t> parts{request};
    const auto submitted = co_await handle.join_entry_spot (
      zlink::routing_id_t::from (std::string (target_node.value ())), parts, operation, timeout);
    if (submitted != zlink::submit_result_t::ok)
        co_return result_t<void>::failure (framework_error_kind_t::internal_failure,
                                           "Actor entry Spot join was not submitted");
    co_return result_t<void>::success ();
}

task_t<runtime::messaging::message_parts_t>
mesh_node_runtime_t::request_actor_join_spot_route (const runtime::spot_address_t &target,
                                                    runtime::messaging::message_parts_t encoded,
                                                    std::chrono::milliseconds timeout)
{
    const auto origin_rid = co_await routing_id_async ();
    auto origin =
      co_await get_or_create_spot_async ("__zlink-route-origin-" + origin_rid->to_hex ());
    host::pending_operation_t operation;
    const auto submitted = co_await origin.request_to_spot (
      target.node_rid, spot_id_t (target.spot_id), target.object_generation, encoded.items (),
      operation, zlink::send_flags_t::none, timeout);
    if (submitted != zlink::submit_result_t::ok) {
        co_return result_t<runtime::messaging::message_parts_t>::failure (
          framework_error_kind_t::internal_failure,
          "Actor transfer route request was not submitted");
    }
    auto completed = co_await await_completion (operation);
    if (completed.record.terminal_result != static_cast<int> (zlink::request_result_t::ok)) {
        //  Classify the remote reply terminal + fine failure code rather than
        //  collapsing every non-OK completion to InternalFailure (spec 32 §5).
        const runtime::messaging::request_failure_mapper_t failure_mapper;
        const auto failure = failure_mapper.reply_header_exception (
          completed.record.terminal_result, completed.record.failure_errno,
          "Actor transfer route request");
        co_return result_t<runtime::messaging::message_parts_t>::failure (failure.kind (),
                                                                          failure.what ());
    }
    co_return runtime::messaging::message_parts_t (std::move (completed.parts));
}

task_t<actor_join_reply_t> mesh_node_runtime_t::join_application_actor_to_spot (
  actor_ref_t actor,
  spot_id_t target_spot,
  std::shared_ptr<runtime::spot_address_resolver_t> resolver,
  const zlink::message_t &request,
  std::chrono::milliseconds timeout,
  std::optional<zlink::routing_id_t> bound_session_node_rid,
  std::optional<zlink::routing_id_t> bound_session_rid,
  std::string application_packet_name,
  std::string application_content_type)
{
    const auto deadline = std::chrono::steady_clock::now () + timeout;
    spot_node_runtime_t spot_runtime (_state->spot_state);
    const auto completion_source_spot = spot_runtime.actor_spot (actor);
    auto located = co_await resolver->resolve_spot_address ({}, target_spot);
    if (!located || located->object_generation == 0
        || located->authority_state == runtime::user_spot_authority_state_t::closing) {
        const auto reserved = spot_runtime.reserved_actor_transfer_id (actor);
        const auto operation = spot_runtime.actor_join_operation_id (
          reserved ? *reserved : spot_runtime.next_actor_transfer_id ());
        const auto failure = detail::result_access_t::failure<actor_join_reply_t> (
          spot_context_state_t::target_not_found ("target Spot location was not found"));
        const auto delivered = co_await deliver_actor_join (
          actor, completion_source_spot, operation.first, operation.second, failure);
        if (!delivered)
            co_return detail::propagate_failure<actor_join_reply_t> (
              delivered, "Actor Join resolution failure callback failed");
        co_return failure;
    }
    const auto &target = *located;
    if (target.owner.lease_generation > 0)
        observe_spot_authority (target.node_rid, target.spot_id, target.object_generation,
                                target.node_generation, target.authority_owner_generation,
                                static_cast<std::uint64_t> (target.owner.lease_generation));
    const auto local_routing_id = co_await routing_id_async ();
    const bool remote =
      local_routing_id && local_routing_id->to_hex () != target.node_rid.to_hex ();
    if (remote == false) {
        timeout = co_await await_actor_relocation_publication (actor, deadline);
        /* A canonical remote Join materializes the Actor in the target public
         * host. Rebind a handle to its current object so a later same-node
         * User-Spot Join uses the ordinary local membership lane. */
        std::optional<runtime::stateful::object_ref_t> current;
        if (_node)
            current = co_await _node->resolve_actor_async (actor);
        if (!current) {
            co_return result_t<actor_join_reply_t>::failure (framework_error_kind_t::not_found,
                                                             "current local Actor was not found");
        }
        host::actor_handle_t handle (_node, actor, *current);
        host::pending_operation_t operation;
        const std::vector<zlink::message_t> parts{request};
        const auto submitted =
          co_await handle.join_spot (target.node_rid, spot_id_t (target.spot_id),
                                     target.object_generation, parts, operation, timeout);
        if (submitted != zlink::submit_result_t::ok) {
            co_return result_t<actor_join_reply_t>::failure (
              framework_error_kind_t::internal_failure, "Actor Spot join was not submitted");
        }
        auto completed = co_await await_completion (operation);
        auto joined =
          actor_join_reply_from_completion (completed.record, completed.parts, actor, _state);
        runtime::invalidate_stale_spot_route (*resolver, target_spot, joined.error ());
        const auto delivered = co_await deliver_actor_join (
          actor, completion_source_spot, operation.id.high, operation.id.low, joined);
        if (!delivered)
            co_return detail::propagate_failure<actor_join_reply_t> (
              delivered, "local Actor Join completion callback failed");
        if (joined && joined.value ().result_code == 0) {
            const auto opened =
              co_await spot_runtime.open_local_actor_handoff (joined.value ().actor);
            if (!opened)
                co_return detail::propagate_failure<actor_join_reply_t> (
                  opened, "local Actor Join backlog prefix could not be opened");
        }
        co_return joined;
    }
    auto state = std::make_shared<remote_actor_join_state_t> (remote_actor_join_state_t{
      std::move (actor), target, request, timeout, std::move (bound_session_node_rid),
      std::move (bound_session_rid), std::move (application_packet_name),
      std::move (application_content_type)});
    state->deadline = deadline;
    state->deadline_unix_ms = runtime::messaging::request_deadline_unix_ms (deadline);
    state->source_spot = completion_source_spot;
    state->route_resolver = std::move (resolver);
    // actorJoin(28) fence-gate: wire only when this node has explicitly
    // observed the target Spot's authority fence AND the target peer is
    // admitted at exactly that observed lifecycle generation. A non-empty
    // application request also needs its real packet name and content type;
    // otherwise the unchanged JSON path remains the safe fallback.
    if (const auto observed =
          observed_spot_authority (target.node_rid, target.spot_id, target.object_generation);
        observed && observed->target_node_generation == target.node_generation
        && observed->authority_owner_generation == target.authority_owner_generation
        && observed->owner_lease_generation
             == static_cast<std::uint64_t> (target.owner.lease_generation)
        // Typed metadata, not byte count, owns payload presence. The raw-byte
        // check only keeps an untyped non-empty request on the JSON fallback.
        && !state->has_incomplete_typed_application_payload ()
        && (state->has_typed_application_payload () || request.is_empty ())
        && has_admitted_peer (target.node_rid, observed->target_node_generation)) {
        co_return co_await join_remote_application_actor_to_spot (std::move (state), observed);
    }
    co_return co_await join_remote_application_actor_to_spot (std::move (state), std::nullopt);
}

task_t<result_t<void>>
mesh_node_runtime_t::deliver_actor_join (actor_ref_t actor,
                                         std::optional<spot_id_t> source_spot,
                                         std::uint64_t operation_high,
                                         std::uint64_t operation_low,
                                         const result_t<actor_join_reply_t> &r)
{
    spot_node_runtime_t spot (_state->spot_state);
    if (!r)
        co_return co_await spot.deliver_actor_join_completion (
          actor,
          actor_join_failed_t{operation_high, operation_low,
                              r.error () ? r.error ()->kind ()
                                         : framework_error_kind_t::internal_failure},
          source_spot);
    const auto reply =
      r.value ().reply.is_empty ()
        ? std::optional<message_t>{}
        : std::make_optional (message_t::from_raw (r.value ().reply, _serializers));
    if (r.value ().result_code == 0)
        co_return co_await spot.deliver_actor_join_completion (
          actor, actor_join_accepted_t{operation_high, operation_low, r.value ().actor, reply},
          source_spot);
    co_return co_await spot.deliver_actor_join_completion (
      actor, actor_join_rejected_t{operation_high, operation_low, reply}, source_spot);
}

void mesh_node_runtime_t::assign_remote_actor_join_operation_id (remote_actor_join_state_t &s)
{
    s.completion_operation_id_low =
      _state->next_join_completion_operation.fetch_add (1, std::memory_order_relaxed);
    // MeshNode lifecycle generations use 63 bits. The high bit separates
    // Deferred Join IDs from local operations that use the same generation.
    constexpr auto deferred_join_domain = std::uint64_t{1} << 63;
    s.completion_operation_id_high =
      _node->status ().lifecycle_generation () | deferred_join_domain;
}

task_t<actor_join_reply_t> mesh_node_runtime_t::fail_remote_actor_join (
  const remote_actor_join_state_t &s, const result_t<actor_join_reply_t> &r, std::string m)
{
    const auto failed = detail::propagate_failure<actor_join_reply_t> (r, std::move (m));
    if (s.route_resolver)
        runtime::invalidate_stale_spot_route (*s.route_resolver, s.target.spot_id, failed.error ());
    const auto delivered =
      co_await deliver_actor_join (s.actor, s.source_spot, s.completion_operation_id_high,
                                   s.completion_operation_id_low, failed);
    co_return delivered ? failed
                        : detail::propagate_failure<actor_join_reply_t> (
                            delivered, "remote Actor Join failure completion callback failed");
}

task_t<actor_join_reply_t> mesh_node_runtime_t::join_remote_application_actor_to_spot (
  std::shared_ptr<remote_actor_join_state_t> s, std::optional<observed_spot_authority_t> observed)
{
    assign_remote_actor_join_operation_id (*s);
    // The source owns the policy in its immutable startup factory catalog.
    const auto &factories = _state->spot_state->actor_factories;
    const auto factory =
      factories.find (std::string (detail::actor_ref_access_t::actor_type (s->actor)));
    if (factory != factories.end ()
        && factory->second.relocation.kind == detail::factory_relocation_kind_t::disabled) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::rejected,
                                                 "Actor relocation is disabled"),
          "Actor relocation is disabled");
    }
    if (observed) {
        co_return co_await admit_remote_application_actor_join_via_wire (std::move (s), *observed);
    }
    std::optional<result_t<actor_join_reply_t>> failure;
    try {
        co_return co_await admit_remote_application_actor_join (s);
    }
    catch (const framework_exception_t &error) {
        failure.emplace (detail::result_access_t::failure<actor_join_reply_t> (error));
    }
    catch (const std::exception &error) {
        failure.emplace (result_t<actor_join_reply_t>::failure (
          framework_error_kind_t::internal_failure, error.what ()));
    }
    co_return co_await fail_remote_actor_join (*s, *failure, "remote Actor Join failed");
}

task_t<actor_join_reply_t> mesh_node_runtime_t::admit_remote_application_actor_join (
  std::shared_ptr<remote_actor_join_state_t> s)
{
    if (!_serializers || !s->source_spot) {
        co_return result_t<actor_join_reply_t>::failure (
          !_serializers ? framework_error_kind_t::protocol_error
                        : framework_error_kind_t::not_found,
          !_serializers ? "MeshNode serializers are not configured"
                        : "source Actor is not joined to a local Spot");
    }
    spot_node_runtime_t spot (_state->spot_state);
    const auto source_spot_generation =
      co_await spot.resolve_spot_generation (_node->status ().routing_id (), *s->source_spot);
    if (!source_spot_generation) {
        const auto failed = result_t<actor_join_reply_t>::failure (
          framework_error_kind_t::not_found, "source Spot generation is unavailable");
        co_return co_await fail_remote_actor_join (*s, failed,
                                                   "source Spot generation is unavailable");
    }
    s->source_spot_generation = *source_spot_generation;
    auto reserved = spot.reserved_actor_transfer_id (s->actor);
    s->transfer_id = reserved ? std::move (*reserved) : spot.next_actor_transfer_id ();
    const auto source = co_await _node->resolve_actor_async (s->actor);
    if (!source || source->authority_owner_generation == 0) {
        const auto failed = result_t<actor_join_reply_t>::failure (
          framework_error_kind_t::not_found, "source Framework Actor authority is unavailable");
        co_return co_await fail_remote_actor_join (
          *s, failed, "source Framework Actor authority is unavailable");
    }
    const auto source_owner = session_route_owner ();
    const auto source_status = _node->status ();
    if (!source_owner || source_owner->lease_generation <= 0
        || source_status.lifecycle_generation () == 0) {
        const auto failed = result_t<actor_join_reply_t>::failure (
          framework_error_kind_t::unavailable, "source Actor Join authority fence is unavailable");
        co_return co_await fail_remote_actor_join (
          *s, failed, "source Actor Join authority fence is unavailable");
    }
    s->source_actor = *source;
    s->actor_authority_owner_generation = source->authority_owner_generation;
    if (const auto ready = co_await runtime::await_result (await_actor_join_capture (*s)); !ready)
        co_return co_await fail_remote_actor_join (
          *s, detail::propagate_failure<actor_join_reply_t> (ready, "Actor Join capture preflight"),
          "Actor Join capture preflight failed");
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds> (
      s->deadline - std::chrono::steady_clock::now ());
    runtime::messaging::client_call_codec_t codec;
    const auto request = spot_actor_admission_route_request_t{
      s->transfer_id,
      std::string (s->actor.node_rid ().value ()),
      std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (s->actor)),
      std::string (s->actor.actor_id ().value ()),
      s->actor.object_generation (),
      source_status.lifecycle_generation (),
      s->actor_authority_owner_generation,
      static_cast<std::uint64_t> (source_owner->lease_generation),
      s->completion_operation_id_high,
      s->completion_operation_id_low,
      *s->source_spot,
      s->target.spot_id,
      s->request.to_bytes ()};
    const auto header =
      codec.create_envelope (runtime::messaging::message_kind_t::request, "spot",
                             spot_actor_admission_route_request_t::packet_name, remaining);
    auto encoded = codec.encode_envelope_parts (header, request, *_serializers);
    auto parts = co_await request_actor_join_spot_route (s->target, std::move (encoded), remaining);
    const auto reply = codec.decode_envelope_reply<spot_actor_admission_route_reply_t> (
      parts, *_serializers, "remote Actor admission reply is empty",
      "remote Actor admission reply decode failed", "ActorTransferAdmission");
    if (!reply)
        co_return co_await fail_remote_actor_join (
          *s,
          detail::propagate_failure<actor_join_reply_t> (reply, "remote Actor admission failed"),
          "remote Actor admission failed");
    if (!reply.value ().accepted) {
        const auto rejected = result_t<actor_join_reply_t>::success (
          actor_join_reply_t{1, s->actor, zlink::message_t::from (reply.value ().payload)});
        const auto delivered =
          co_await deliver_actor_join (s->actor, s->source_spot, s->completion_operation_id_high,
                                       s->completion_operation_id_low, rejected);
        co_return delivered ? rejected
                            : detail::propagate_failure<actor_join_reply_t> (
                                delivered, "remote Actor Join rejected completion callback failed");
    }
    s->admission_payload = reply.value ().payload;
    co_return co_await seal_remote_application_actor_join (std::move (s));
}

task_t<bool>
mesh_node_runtime_t::abort_remote_actor_join_seal (std::shared_ptr<remote_actor_join_state_t> s)
{
    if (s->session_seal.checkpoints.empty ())
        co_return true;
    try {
        co_return co_await abort_bound_sessions (s->session_seal.checkpoints);
    }
    catch (...) {
        co_return false;
    }
}

namespace
{
std::string observed_spot_authority_key (const zlink::routing_id_t &target_node_rid,
                                         const std::string &target_spot_id,
                                         std::uint64_t object_generation)
{
    return target_node_rid.to_hex () + "|" + target_spot_id + "|"
           + std::to_string (object_generation);
}
} // namespace

void mesh_node_runtime_t::observe_spot_authority (const zlink::routing_id_t &target_node_rid,
                                                  const std::string &target_spot_id,
                                                  std::uint64_t object_generation,
                                                  std::uint64_t target_node_generation,
                                                  std::uint64_t authority_owner_generation,
                                                  std::uint64_t owner_lease_generation)
{
    if (target_spot_id.empty () || object_generation == 0 || target_node_generation == 0
        || authority_owner_generation == 0 || owner_lease_generation == 0)
        return;
    _observed_spot_authority_lane
      .run ([&] {
          _observed_spot_authorities[observed_spot_authority_key (
            target_node_rid, target_spot_id, object_generation)] = observed_spot_authority_t{
            target_node_generation, authority_owner_generation, owner_lease_generation};
      })
      .get ();
}

std::optional<mesh_node_runtime_t::observed_spot_authority_t>
mesh_node_runtime_t::observed_spot_authority (const zlink::routing_id_t &target_node_rid,
                                              const std::string &target_spot_id,
                                              std::uint64_t object_generation) const
{
    return _observed_spot_authority_lane
      .run ([&] () -> std::optional<observed_spot_authority_t> {
          const auto found = _observed_spot_authorities.find (
            observed_spot_authority_key (target_node_rid, target_spot_id, object_generation));
          if (found == _observed_spot_authorities.end ())
              return std::nullopt;
          return found->second;
      })
      .get ();
}

namespace
{
std::string negotiated_receive_chunk_limit_key (const actor_ref_t &actor)
{
    return std::string (actor.actor_id ().value ()) + ":"
           + std::to_string (actor.object_generation ());
}
} // namespace

void mesh_node_runtime_t::record_negotiated_receive_chunk_limit (const actor_ref_t &actor,
                                                                 std::uint32_t limit_bytes)
{
    _negotiated_receive_chunk_limit_lane
      .run ([&] {
          _negotiated_receive_chunk_limits[negotiated_receive_chunk_limit_key (actor)] =
            limit_bytes;
      })
      .get ();
}

std::optional<std::uint32_t>
mesh_node_runtime_t::negotiated_receive_chunk_limit_bytes (const actor_ref_t &actor) const
{
    return _negotiated_receive_chunk_limit_lane
      .run ([&] () -> std::optional<std::uint32_t> {
          const auto found =
            _negotiated_receive_chunk_limits.find (negotiated_receive_chunk_limit_key (actor));
          if (found == _negotiated_receive_chunk_limits.end ())
              return std::nullopt;
          return found->second;
      })
      .get ();
}

std::uint64_t mesh_node_runtime_t::negotiated_receive_chunk_limit_bytes (
  const std::vector<runtime::stateful::object_ref_t> &sources) const
{
    return _negotiated_receive_chunk_limit_lane
      .run ([&] {
          std::uint64_t negotiated = 0;
          for (const auto &source : sources) {
              if (source.kind != runtime::stateful::object_kind_t::actor)
                  continue;
              const auto found = _negotiated_receive_chunk_limits.find (
                source.key + ":" + std::to_string (source.object_generation));
              if (found != _negotiated_receive_chunk_limits.end () && found->second != 0) {
                  negotiated = negotiated == 0
                                 ? found->second
                                 : std::min<std::uint64_t> (negotiated, found->second);
              }
          }
          return negotiated;
      })
      .get ();
}

// actorJoin(28) originate fence-gate: only taken when (a) this node has
// explicitly observed the target Spot's authority fence via
// observe_spot_authority -- and (b) the target peer
// is admitted at exactly that observed lifecycle generation. The request
// correlation uses the source's sequence and must be nonzero.
task_t<actor_join_reply_t> mesh_node_runtime_t::admit_remote_application_actor_join_via_wire (
  std::shared_ptr<remote_actor_join_state_t> s, observed_spot_authority_t observed)
{
    if (!_serializers || !s->source_spot) {
        co_return result_t<actor_join_reply_t>::failure (
          !_serializers ? framework_error_kind_t::protocol_error
                        : framework_error_kind_t::not_found,
          !_serializers ? "MeshNode serializers are not configured"
                        : "source Actor is not joined to a local Spot");
    }
    const auto source = co_await _node->resolve_actor_async (s->actor);
    if (!source || source->authority_owner_generation == 0) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::not_found,
                                                 "source Framework Actor authority is unavailable"),
          "source Framework Actor authority is unavailable");
    }
    // The wire actor-route-fence's ownerLeaseGeneration fences the *local
    // node's* current lease (cpp analog of dotnet's _localOwnerLeaseGeneration
    // read at ActorJoinRequest send time), not a per-actor lease -- the JSON
    // admission path (spot_actor_admission_route_request_t) has no per-actor
    // lease field at this phase either.
    const auto local_owner = session_route_owner ();
    if (!local_owner || local_owner->lease_generation <= 0) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (
            framework_error_kind_t::unavailable,
            "local owner lease is unavailable for wire Actor join"),
          "local owner lease is unavailable for wire Actor join");
    }
    const auto local = _node->status ();
    const auto correlation = (s->completion_operation_id_low << 1) | 1ULL;
    spot_node_runtime_t spot (_state->spot_state);
    const auto source_spot_generation =
      co_await spot.resolve_spot_generation (local.routing_id (), *s->source_spot);
    if (!source_spot_generation) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::not_found,
                                                 "source Spot generation is unavailable"),
          "source Spot generation is unavailable");
    }
    s->source_spot_generation = *source_spot_generation;
    s->source_actor = *source;
    s->actor_authority_owner_generation = source->authority_owner_generation;
    s->transfer_id = canonical_actor_join_handoff_id (
      local.routing_id ().to_bytes (), s->actor.actor_id ().value (), s->actor.object_generation (),
      local.lifecycle_generation (), correlation);
    if (const auto ready = co_await runtime::await_result (await_actor_join_capture (*s)); !ready)
        co_return co_await fail_remote_actor_join (
          *s, detail::propagate_failure<actor_join_reply_t> (ready, "Actor Join capture preflight"),
          "Actor Join capture preflight failed");
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds> (
      s->deadline - std::chrono::steady_clock::now ());
    const runtime::protocol::actor_join_request_t wire_request{
      correlation,
      runtime::protocol::actor_route_fence_t{
        std::string (s->actor.actor_id ().value ()), s->actor.object_generation (),
        local.routing_id ().to_bytes (), local.lifecycle_generation (),
        source->authority_owner_generation,
        static_cast<std::uint64_t> (local_owner->lease_generation)},
      s->target_entry,
      runtime::protocol::spot_route_fence_t{
        s->target.spot_id, s->target.object_generation, s->target.node_rid.to_bytes (),
        observed.target_node_generation, observed.authority_owner_generation,
        observed.owner_lease_generation}};
    const auto payload = canonical_actor_join_application_payload (
      s->application_packet_name, s->application_content_type, s->request);
    auto outcome = co_await _node->transport ().request_actor_join (
      s->target.node_rid.to_bytes (), wire_request, payload, remaining);
    if (!outcome.reply) {
        //  Spec 32 §5: classify instead of collapsing every failure to
        //  Unavailable — a malformed/identity-mismatched reply is
        //  ProtocolError, deadline expiry is DeadlineExceeded, and only a
        //  routing/transport loss is Unavailable.
        switch (outcome.failure) {
            case runtime::mesh::actor_join_wire_failure_t::protocol_error:
                co_return co_await fail_remote_actor_join (
                  *s,
                  result_t<actor_join_reply_t>::failure (
                    framework_error_kind_t::protocol_error,
                    "wire Actor join reply was malformed or identity-fenced"),
                  "wire Actor join reply was malformed or identity-fenced");
            case runtime::mesh::actor_join_wire_failure_t::deadline_exceeded:
                co_return co_await fail_remote_actor_join (
                  *s,
                  result_t<actor_join_reply_t>::failure (
                    framework_error_kind_t::deadline_exceeded,
                    "wire Actor join deadline elapsed before a reply"),
                  "wire Actor join deadline elapsed before a reply");
            case runtime::mesh::actor_join_wire_failure_t::unavailable:
            default:
                co_return co_await fail_remote_actor_join (
                  *s,
                  result_t<actor_join_reply_t>::failure (
                    framework_error_kind_t::unavailable,
                    "wire Actor join route or transport was unavailable"),
                  "wire Actor join route or transport was unavailable");
        }
    }
    const auto &tail = *outcome.reply;
    if (tail.header.terminal_result != 0) {
        const runtime::messaging::request_failure_mapper_t failure_mapper;
        const auto failure = failure_mapper.reply_header_exception (
          tail.header.terminal_result, tail.header.failure_code, "wire Actor join admission");
        co_return co_await fail_remote_actor_join (
          *s, detail::result_access_t::failure<actor_join_reply_t> (failure),
          "wire Actor join admission failed");
    }
    if (tail.join_result == runtime::protocol::actor_join_result_t::accepted
        && (!tail.spot || tail.spot->object_generation != s->target.object_generation)) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (
            framework_error_kind_t::protocol_error,
            "wire Actor join reply target Spot generation does not match the resolved authority"),
          "wire Actor join reply target Spot generation does not match the resolved authority");
    }
    // Validate and unwrap the optional application reply before recording any
    // negotiated state: a malformed reply frame must fail the admission without
    // leaving a stale per-actor chunk-limit entry behind.
    std::vector<std::uint8_t> application_reply_payload;
    if (outcome.application_reply) {
        std::optional<std::string> reply_error;
        try {
            application_reply_payload =
              unwrap_canonical_actor_join_application_reply (*outcome.application_reply);
        }
        catch (const runtime::protocol::service_wire_error_t &error) {
            reply_error = error.what ();
        }
        if (reply_error) {
            co_return co_await fail_remote_actor_join (
              *s,
              result_t<actor_join_reply_t>::failure (framework_error_kind_t::protocol_error,
                                                     *reply_error),
              "wire Actor join application reply was malformed");
        }
    }
    if (tail.join_result == runtime::protocol::actor_join_result_t::accepted
        && tail.receive_chunk_limit_bytes != 0) {
        // The relocation callers consume this per-actor value when they plan
        // direct-transfer chunks for the admission this reply approved.
        record_negotiated_receive_chunk_limit (s->actor, tail.receive_chunk_limit_bytes);
    }
    auto application_reply = outcome.application_reply
                               ? zlink::message_t::from (application_reply_payload)
                               : zlink::message_t{};
    if (tail.join_result == runtime::protocol::actor_join_result_t::rejected) {
        const auto rejected = result_t<actor_join_reply_t>::success (
          actor_join_reply_t{1, s->actor, application_reply});
        const auto delivered =
          co_await deliver_actor_join (s->actor, s->source_spot, s->completion_operation_id_high,
                                       s->completion_operation_id_low, rejected);
        co_return delivered ? rejected
                            : detail::propagate_failure<actor_join_reply_t> (
                                delivered, "remote Actor Join completion callback failed");
    }
    if (outcome.application_reply)
        s->admission_payload = std::move (application_reply_payload);
    s->admission_reply_content_type =
      outcome.application_reply ? std::string (runtime::protocol::framework_multipart_content_type)
                                : std::string{};
    co_return co_await seal_remote_application_actor_join (std::move (s));
}

task_t<void> mesh_node_runtime_t::await_actor_join_capture (const remote_actor_join_state_t &state)
{
    if (spot_node_runtime_t (_state->spot_state)
          .reserved_with_pending_relocation_request (state.actor))
        throw framework_exception_t (
          framework_error_kind_t::unavailable,
          "Actor Join cannot wait for captured request delivery in its own Actor turn");
    if (!_user_spot_store)
        throw framework_exception_t (framework_error_kind_t::unavailable,
                                     "Actor relocation authority is unavailable");

    const auto key = runtime::actor_authority_key (state.actor.actor_id ().value ());
    const auto read = co_await _user_spot_store->read_authority (key);
    if (const auto *published = std::get_if<authority_snapshot_t> (&read)) {
        const auto previous = runtime::finishing_relocation (*published);
        const bool waited = co_await _node->await_previous_relocation_target (
          previous ? runtime::protocol::actor_join_relocation_id (previous->id)
                   : runtime::protocol::relocation_id_t{},
          previous ? previous->attempt_generation : 0, state.source_actor, state.deadline);
        if (previous || waited) {
            const auto current = co_await _user_spot_store->read_authority (key);
            if (const auto *snapshot = std::get_if<authority_snapshot_t> (&current);
                !snapshot || runtime::finishing_relocation (*snapshot))
                throw framework_exception_t (
                  framework_error_kind_t::unavailable,
                  "The previous relocation still holds the Actor authority publication");
        }
    }
    if (std::chrono::steady_clock::now () >= state.deadline)
        throw framework_exception_t (framework_error_kind_t::deadline_exceeded,
                                     "Actor Join deadline elapsed before capture");
}

task_t<actor_join_reply_t> mesh_node_runtime_t::seal_remote_application_actor_join (
  std::shared_ptr<remote_actor_join_state_t> s)
{
    if (!_user_spot_store || s->target.mesh_name.empty () || s->target.node_generation == 0
        || s->target.owner.owner_id.empty () || s->target.owner.lease_generation <= 0) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (
            framework_error_kind_t::unavailable,
            "target Actor relocation authority is unavailable"),
          "target Actor relocation authority is unavailable");
    }
    std::optional<std::string> authority_lookup_error;
    try {
        const auto key = runtime::actor_authority_key (s->actor.actor_id ().value ());
        const auto read = co_await _user_spot_store->read_authority (key);
        const auto *authority = std::get_if<authority_snapshot_t> (&read);
        const auto status = _node->status ();
        if (!authority || authority->allocation.state != placement_allocation_state_t::active
            || authority->allocation.object_kind != placement_object_kind_t::actor
            || runtime::finishing_relocation (*authority)
            || authority->object_generation != s->actor.object_generation ()
            || authority->authority_owner_generation != s->actor_authority_owner_generation
            || authority->allocation.target.node_rid.value () != s->source_actor.node_id
            || authority->allocation.target.node_lifecycle_generation
                 != status.lifecycle_generation ()
            || authority->owner.lease_generation <= 0 || authority->store_version.empty ()) {
            co_return co_await fail_remote_actor_join (
              *s,
              result_t<actor_join_reply_t>::failure (
                framework_error_kind_t::unavailable,
                "source Actor authority changed during Join admission"),
              "source Actor authority changed during Join admission");
        }
        const auto projection = runtime::decode_actor_authority_payload (
          authority->payload, authority->object_generation);
        if (!projection || projection->spot_id.empty () || projection->spot_generation == 0
            || projection->actor.actor_id ().value () != s->actor.actor_id ().value ()) {
            co_return co_await fail_remote_actor_join (
              *s,
              result_t<actor_join_reply_t>::failure (
                framework_error_kind_t::protocol_error,
                "source Actor Authority CurrentSpot is unavailable"),
              "source Actor Authority CurrentSpot is unavailable");
        }
        s->source_authority = *authority;
        // The authority payload can still describe the Actor's creation Spot
        // while local membership has already moved to another User Spot. The
        // source runtime captured the exact current membership before
        // relocation admission; retain that identity for the target's
        // one-way OnLeave notification.
        s->source_mesh_name = authority->allocation.target.mesh_name;
        s->source_owner_lease_generation =
          static_cast<std::uint64_t> (authority->owner.lease_generation);
        s->source_node_rid = status.routing_id ().to_bytes ();
        s->source_node_generation = status.lifecycle_generation ();
        bool target_descriptor_found = false;
        location_page_request_t page;
        do {
            const auto listed =
              co_await _user_spot_store->list_mesh_nodes (s->target.mesh_name, page);
            const auto descriptor = std::find_if (listed.items.begin (), listed.items.end (),
                                                  [s] (const mesh_node_descriptor_t &candidate) {
                                                      return candidate.rid == s->target.node_rid
                                                             && candidate.lifecycle_generation
                                                                  == s->target.node_generation;
                                                  });
            if (descriptor != listed.items.end ()) {
                if (descriptor->application_version < 0) {
                    co_return co_await fail_remote_actor_join (
                      *s,
                      result_t<actor_join_reply_t>::failure (
                        framework_error_kind_t::protocol_error,
                        "target descriptor applicationVersion is invalid"),
                      "target descriptor applicationVersion is invalid");
                }
                s->target_application_version =
                  static_cast<std::uint64_t> (descriptor->application_version);
                target_descriptor_found = true;
                break;
            }
            page.continuation_token = listed.continuation_token;
        } while (page.continuation_token);
        if (!target_descriptor_found) {
            co_return co_await fail_remote_actor_join (
              *s,
              result_t<actor_join_reply_t>::failure (
                framework_error_kind_t::unavailable,
                "target descriptor is unavailable for Actor Join relocation"),
              "target descriptor is unavailable for Actor Join relocation");
        }
    }
    catch (const std::exception &e) {
        authority_lookup_error = e.what ();
    }
    if (authority_lookup_error)
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::internal_failure,
                                                 *authority_lookup_error),
          "Actor relocation authority lookup failed");
    co_return co_await seal_remote_application_actor_join_call (std::move (s));
}

task_t<actor_join_reply_t> mesh_node_runtime_t::seal_remote_application_actor_join_call (
  std::shared_ptr<remote_actor_join_state_t> s)
{
    const auto now = std::chrono::steady_clock::now ();
    if (now >= s->deadline) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::deadline_exceeded,
                                                 "bound Session relocation seal deadline elapsed"),
          "bound Session relocation seal deadline elapsed");
    }
    std::optional<std::string> session_seal_error;
    try {
        const auto relocation = runtime::protocol::actor_join_relocation_id (s->transfer_id);
        const auto &authority = *s->source_authority;
        const runtime::protocol::relocation_coordinator_fence_t coordinator{
          authority.owner.owner_id, static_cast<std::uint64_t> (authority.owner.lease_generation),
          s->source_node_rid, s->source_node_generation, authority.store_version};
        s->relocation = relocation;
        s->relocation_coordinator = coordinator;
        const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds> (s->deadline - now);
        auto completion =
          std::make_shared<task_completion_source_t<session_relocation_seal_outcome_t>> ();
        auto output = completion->task ();
        auto attempt =
          std::make_shared<task_t<session_relocation_seal_outcome_t>> (seal_bound_sessions (
            {{s->source_actor, authority}}, relocation, coordinator, s->target.node_rid,
            s->target.node_generation, remaining, s->deadline));
        detail::observe_task_completion (
          *attempt,
          [completion, attempt] (const result_t<session_relocation_seal_outcome_t> &settled) {
              completion->complete (settled);
          });
        s->session_seal = co_await output;
    }
    catch (const std::exception &e) {
        session_seal_error = e.what ();
    }
    if (session_seal_error)
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::internal_failure,
                                                 *session_seal_error),
          "bound Session relocation seal failed");
    if (!s->session_seal.completed || s->session_seal.checkpoints.size () > 1) {
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::unavailable,
                                                 "bound Session relocation seal did not complete"),
          "bound Session relocation seal did not complete");
    }
    co_return co_await prepare_remote_application_actor_join (std::move (s));
}

task_t<actor_join_reply_t> mesh_node_runtime_t::prepare_remote_application_actor_join (
  std::shared_ptr<remote_actor_join_state_t> s)
{
    spot_node_runtime_t spot (_state->spot_state);
    /* The canonical relocation unit captures the Actor while sealing its
     * immutable envelope.  Only start the source move here; capturing now
     * would create a stale, unused snapshot and invoke Capture twice. */
    const auto prepared = co_await spot.transfer_actor_out (s->actor, s->transfer_id);
    if (!prepared) {
        const auto failed =
          detail::propagate_failure<actor_join_reply_t> (prepared, "Actor transfer-out failed");
        (void) co_await abort_remote_actor_join_seal (s);
        co_return co_await fail_remote_actor_join (*s, failed, "Actor transfer-out failed");
    }
    s->relocation_content_type = prepared.value ();
    auto *maintenance = _node->maintenance ();
    if (!maintenance || !s->source_authority || !s->source_spot) {
        spot.fail_remote_actor_transfer (s->actor, false);
        (void) co_await abort_remote_actor_join_seal (s);
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (
            framework_error_kind_t::not_configured,
            "canonical Actor Join relocation runtime is unavailable"),
          "canonical Actor Join relocation runtime is unavailable");
    }
    runtime::protocol::actor_join_recovery_t recovery{
      .actor_id = std::string (s->actor.actor_id ().value ()),
      .actor_type =
        std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (s->actor)),
      .handoff_id = s->transfer_id,
      .source_spot_id = std::string (*s->source_spot),
      .source_node_routing_id = s->source_node_rid,
      .actor_generation = s->actor.object_generation (),
      .actor_authority_owner_generation = s->actor_authority_owner_generation,
      .actor_node_generation = s->source_node_generation,
      .expected_owner_lease_generation = s->source_owner_lease_generation,
      .relocation = s->relocation,
      .relocation_content_type = s->relocation_content_type,
      .request_content_type = s->application_content_type.empty ()
                                ? std::string (stream_content_type (stream_codec_t::raw))
                                : s->application_content_type,
      .request = s->request.to_bytes (),
      .reservation_token = s->transfer_id,
      .reserved_payload_bytes = runtime::protocol::actor_join_reserved_payload_bytes (
        s->request.size (), s->relocation_content_type),
      .target_spot_id = s->target.spot_id,
      .target_node_routing_id = s->target.node_rid.to_bytes (),
      .target_node_generation = s->target.node_generation,
      .target_spot_generation = s->target.object_generation,
      .target_authority_owner_generation = s->actor_authority_owner_generation,
      .target_spot_authority_owner_generation = s->target.authority_owner_generation,
      .coordinator = s->relocation_coordinator,
      .operation = {s->completion_operation_id_high, s->completion_operation_id_low},
      .reply_content_type = s->admission_reply_content_type,
      .reply = s->admission_payload};
    runtime::protocol::frozen_record_t recovery_frozen;
    std::string recovery_encode_error;
    try {
        recovery_frozen = runtime::protocol::encode_actor_join_recovery_saved_work (recovery);
    }
    catch (const std::exception &error) {
        recovery_encode_error = error.what ();
    }
    if (!recovery_encode_error.empty ()) {
        spot.fail_remote_actor_transfer (s->actor, false);
        (void) co_await abort_remote_actor_join_seal (s);
        co_return co_await fail_remote_actor_join (
          *s,
          result_t<actor_join_reply_t>::failure (framework_error_kind_t::protocol_error,
                                                 recovery_encode_error),
          "Actor Join recovery encode failed");
    }

    std::vector<runtime::stateful::relocation_session_binding_t> session_bindings;
    session_bindings.reserve (s->session_seal.checkpoints.size ());
    for (const auto &checkpoint : s->session_seal.checkpoints)
        session_bindings.push_back (make_session_binding (checkpoint));
    const runtime::protocol::relocation_object_t object{
      runtime::protocol::relocation_object_kind_t::actor, recovery.actor_type, recovery.actor_id,
      recovery.actor_generation, recovery.actor_authority_owner_generation};
    runtime::stateful::eligible_relocation_unit_t::canonical_wire_context_t wire{
      .relocation = s->relocation,
      .target_attempt_generation = s->target.node_generation,
      .coordinator = s->relocation_coordinator,
      .target_node_routing_id = s->target.node_rid.to_bytes (),
      .target_node_generation = s->target.node_generation,
      .application_version = s->target_application_version,
      .session_bindings = std::move (session_bindings),
      .augment_frozen =
        [recovery,
         recovery_frozen] (std::vector<runtime::stateful::frozen_object_state_t> &participants) {
            const auto actor = std::find_if (
              participants.begin (), participants.end (), [&recovery] (const auto &candidate) {
                  return candidate.owner.kind == runtime::stateful::object_kind_t::actor
                         && candidate.owner.key == recovery.actor_id
                         && candidate.owner.object_generation == recovery.actor_generation
                         && candidate.owner.authority_owner_generation
                              == recovery.actor_authority_owner_generation;
              });
            if (actor == participants.end ())
                return false;
            const auto sequence = actor->pending_application.empty ()
                                    ? 1
                                    : actor->pending_application.back ().sequence + 1;
            if (sequence == 0)
                return false;
            actor->pending_application.push_back (
              runtime::stateful::turn_record_t{sequence, recovery_frozen.canonical_bytes,
                                               std::nullopt, std::nullopt, recovery_frozen});
            return true;
        },
      .prepare_target = [this, s,
                         object] (const std::vector<runtime::stateful::frozen_object_state_t> &,
                                  const runtime::stateful::relocation_payload_manifest_t &manifest)
        -> task_t<runtime::stateful::relocation_reason_t> {
          co_return co_await _node->prepare_relocation_remote (
            s->target.node_rid,
            runtime::protocol::relocation_prepare_t{
              s->relocation,
              s->target.node_generation,
              s->relocation_coordinator,
              {s->target.node_rid.to_bytes (), s->target.node_generation, s->target.owner.owner_id,
               static_cast<std::uint64_t> (s->target.owner.lease_generation)},
              runtime::protocol::relocation_role_t::source,
              object,
              s->source_node_rid,
              s->source_node_generation,
              manifest.total_length,
              manifest.chunk_count,
              manifest.checksum_crc32c,
              s->target_application_version,
              s->deadline_unix_ms},
            s->timeout);
      },
      .send_state_chunk = [this,
                           s] (const runtime::protocol::relocation_state_t &chunk) -> task_t<bool> {
          co_return co_await _node->transport ().send_relocation_control (
            s->target.node_rid.to_bytes (), chunk);
      },
      .send_relocation_data =
        [this, s] (const std::vector<runtime::protocol::relocation_data_t> &records,
                   const runtime::stateful::relocation_ingress_batch_t &) -> task_t<bool> {
          return send_relocation_data_task (_node, s->target.node_rid.to_bytes (), records);
      },
      .send_application =
        [this, target = s->target] (const runtime::stateful::object_ref_t &owner,
                                    const runtime::stateful::turn_record_t &record,
                                    std::optional<std::uint64_t> target_authority_generation) {
            _node->forward_relocation_application (
              owner, record, target.node_rid.to_bytes (), target.node_generation,
              static_cast<std::uint64_t> (target.owner.lease_generation),
              _state->default_request_timeout, target_authority_generation);
        },
      .send_cutover = [this,
                       s] (const runtime::protocol::relocation_cutover_t &cutover) -> task_t<bool> {
          co_return co_await _node->cutover_relocation_remote (s->target.node_rid, cutover);
      },
      .restore_deadline = s->deadline,
      .target_route =
        [this, s] {
            return _node->transport ().peer_route (s->target.node_rid.to_bytes (),
                                                   s->target.node_generation);
        },
      .abort_target_before_cutover = [] { return true; }};
    configure_relocation_metric_context (wire, s->source_actor.kind, recovery.actor_type);
    const auto inventory_digest =
      runtime::stateful::maintenance_runtime_t::compute_inventory_digest ({s->source_actor});
    auto preparation = co_await maintenance->relocate_to_ready (
      s->source_actor, s->target.node_rid.to_string (),
      {s->target.owner.owner_id, s->target.owner.lease_generation}, 256u * 1024u * 1024u,
      inventory_digest, wire, {},
      negotiated_receive_chunk_limit_bytes (s->actor).value_or (
        detail::spot_actor_join_advertised_receive_chunk_limit_bytes));
    const auto target_actor = ::zlink::framework::detail::actor_ref_access_t::make (
      node_rid_t::from_string (s->target.node_rid.to_string ()),
      std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (s->actor)),
      std::string (s->actor.actor_id ().value ()), s->actor.object_generation ());
    if (const auto *failed = std::get_if<runtime::stateful::relocation_result_t> (&preparation)) {
        const auto cleanup = co_await runtime::await_result (
          settle_remote_application_actor_join_source (s, *failed, target_actor));
        co_return co_await fail_remote_actor_join (
          *s,
          detail::propagate_failure<actor_join_reply_t> (cleanup, "Actor Join preparation failed"),
          "Actor Join preparation failed");
    }
    const auto cleanup =
      std::get<runtime::stateful::relocation_source_cleanup_t> (std::move (preparation));
    co_return actor_join_reply_t{
      actor_join_reply_t::relayed, target_actor, zlink::message_t::from (s->admission_payload),
      [this, s, cleanup, target_actor] {
          return [] (mesh_node_runtime_t *self, std::shared_ptr<remote_actor_join_state_t> source,
                     runtime::stateful::relocation_source_cleanup_t settle,
                     actor_ref_t target) -> task_t<void> {
              // The relayed Join owns source cleanup through authority settlement.
              // Keep the accepted work in the host drain barrier while it runs.
              struct finish_work_t
              {
                  mesh_node_runtime_t &node;
                  ~finish_work_t () { node.application_work_finished (); }
              };
              constexpr auto unsettled_error = framework_error_kind_t::unavailable;
              const auto failures = self->_state->spot_state->runtime_failures ();
              try {
                  self->_active_application_callbacks.fetch_add (1, std::memory_order_relaxed);
                  const finish_work_t finish_work{*self};
                  auto relocated = co_await settle ();
                  if (relocated.reason
                      != runtime::stateful::relocation_reason_t::authority_unsettled_at_stop) {
                      co_await self->settle_remote_application_actor_join_source (
                        std::move (source), std::move (relocated), std::move (target));
                      co_return;
                  }
                  // Host relocation §14: complete the waiting Join and leave authority sealed.
                  spot_node_runtime_t spot (self->_state->spot_state);
                  co_await spot.release_source_actor_leave_reservations (source->actor);
                  auto delivery = spot.deliver_actor_join_completion (
                    source->actor,
                    actor_join_failed_t{source->completion_operation_id_high,
                                        source->completion_operation_id_low, unsettled_error},
                    source->source_spot);
                  detail::observe_task_terminal (
                    delivery, [failures] (const result_t<result_t<void>> &result) {
                        // Delivery failure can fail app.run(). The Spot drain warning only logs diagnostics.
                        if (auto failure =
                              result ? result.value ().exception () : result.exception ())
                            failures->report (std::move (failure));
                    });
              }
              catch (...) {
                  failures->report (std::current_exception ());
                  throw;
              }
              // Keep the gateway's source reference when settlement ends without a commit.
              throw framework_exception_t (unsettled_error,
                                           "Actor Join authority unsettled at stop deadline");
          }(this, s, cleanup, target_actor);
      }};
}

task_t<void> mesh_node_runtime_t::settle_remote_application_actor_join_source (
  std::shared_ptr<remote_actor_join_state_t> s,
  runtime::stateful::relocation_result_t relocated,
  actor_ref_t target_actor)
{
    spot_node_runtime_t spot (_state->spot_state);
    if (relocated.terminal != runtime::stateful::relocation_terminal_t::completed) {
        const auto data_lost =
          relocated.terminal == runtime::stateful::relocation_terminal_t::data_lost
          || relocated.reason == runtime::stateful::relocation_reason_t::checksum_mismatch;
        const auto authority_lost =
          data_lost
          || relocated.reason == runtime::stateful::relocation_reason_t::owner_lease_expired
          || relocated.reason == runtime::stateful::relocation_reason_t::authority_missing;
        if (authority_lost) {
            const runtime::protocol::actor_route_fence_t source_fence{
              std::string (s->actor.actor_id ().value ()),
              s->actor.object_generation (),
              s->source_node_rid,
              s->source_node_generation,
              s->actor_authority_owner_generation,
              s->source_owner_lease_generation};
            co_await spot.fast_fail_reconcile_backlog (
              s->actor,
              std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (s->actor))
                + ":" + std::string (s->actor.actor_id ().value ()),
              source_fence);
        } else {
            spot.fail_remote_actor_transfer (s->actor, false);
        }
        (void) co_await abort_remote_actor_join_seal (s);
        throw framework_exception_t (
          data_lost        ? framework_error_kind_t::data_lost
          : authority_lost ? framework_error_kind_t::unavailable
                           : framework_error_kind_t::internal_failure,
          "canonical Actor Join relocation did not complete (terminal="
            + std::to_string (static_cast<int> (relocated.terminal))
            + ", reason=" + std::to_string (static_cast<int> (relocated.reason)) + ")"
            + (relocated.reason == runtime::stateful::relocation_reason_t::authority_missing
                 ? ": authority missing"
                 : ""));
    }
    const auto followed = relocated.settlement.follow_generations.find (
      std::pair{s->source_actor.kind, s->source_actor.key});
    s->committed_actor_authority_owner_generation =
      followed == relocated.settlement.follow_generations.end ()
        ? std::nullopt
        : std::optional<std::uint64_t>{followed->second};
    co_await finalize_remote_application_actor_join (std::move (s), std::move (target_actor));
    co_return;
}

task_t<void> mesh_node_runtime_t::finalize_remote_application_actor_join (
  std::shared_ptr<remote_actor_join_state_t> s, actor_ref_t target_actor)
{
    spot_node_runtime_t spot (_state->spot_state);
    const auto source =
      runtime::protocol::actor_route_fence_t{std::string (s->actor.actor_id ().value ()),
                                             s->actor.object_generation (),
                                             s->source_node_rid,
                                             s->source_node_generation,
                                             s->actor_authority_owner_generation,
                                             s->source_owner_lease_generation};
    const auto target = runtime::protocol::relocation_target_fence_t{
      s->target.node_rid.to_bytes (), s->target.node_generation, s->target.owner.owner_id,
      static_cast<std::uint64_t> (s->target.owner.lease_generation)};
    co_await spot.complete_remote_actor_transfer (
      s->actor, target_actor,
      {node_rid_t::from_string (s->target.node_rid.to_string ()),
       spot_id_t (s->target.spot_id),
       {}},
      source, target, s->committed_actor_authority_owner_generation, s->transfer_id);
    co_return;
}

result_t<std::shared_ptr<deferred_barrier_t>>
mesh_node_runtime_t::reserve_application_actor_join_barrier (const actor_ref_t &actor)
{
    spot_node_runtime_t spot_runtime (_state->spot_state);
    if (!spot_runtime.actor_spot (actor)) {
        return result_t<std::shared_ptr<deferred_barrier_t>>::failure (
          framework_error_kind_t::not_found, "Deferred Actor join source runtime was not found");
    }
    return spot_runtime.reserve_actor_join_barrier (actor,
                                                    _node->has_pending_relocation_requests (actor));
}

result_t<actor_join_reply_t> mesh_node_runtime_t::actor_join_reply_from_completion (
  const host::receive_record_t &record,
  const std::vector<zlink::message_t> &parts,
  const actor_ref_t &actor,
  const std::shared_ptr<mesh_node_builder_state_t> &state)
{
    if (record.join_completion && !*record.join_completion)
        return detail::propagate_failure<actor_join_reply_t> (*record.join_completion,
                                                              "Local Actor join failed");
    if (record.terminal_result != 0) {
        //  Spec 32-framework-error-model:119-136 — a Framework failure carried
        //  on the completion (prerequisite or post-accept commit failure) is
        //  not an application rejection; classify it via the shared wire
        //  mapper instead of returning typed Rejected.
        const runtime::messaging::request_failure_mapper_t failure_mapper;
        const auto failure = failure_mapper.reply_header_exception (
          static_cast<std::uint32_t> (record.terminal_result),
          static_cast<std::uint32_t> (record.failure_errno), "Local Actor join");
        return detail::result_access_t::failure<actor_join_reply_t> (failure);
    }
    if (!record.join_completion) {
        return result_t<actor_join_reply_t>::failure (
          framework_error_kind_t::protocol_error,
          "Actor Spot completion did not carry a join result (terminal result "
            + std::to_string (record.terminal_result) + ", errno "
            + std::to_string (record.failure_errno) + ")");
    }
    const auto &joined = record.join_completion->value ();
    const auto reply = parts.empty () ? zlink::message_t{} : parts.front ();
    if (joined.join_result == host::join_admission_t::rejected) {
        return result_t<actor_join_reply_t>::success (actor_join_reply_t{1, actor, reply});
    }
    const auto &native = joined.current_actor;
    state->spot_state->lane
      .run ([&] {
          ++state->spot_state
              ->core_actor_membership_epochs[std::string (actor.actor_id ().value ())];
      })
      .get ();
    return result_t<actor_join_reply_t>::success (actor_join_reply_t{
      0,
      ::zlink::framework::detail::actor_ref_access_t::make (
        native.node_rid (),
        std::string (::zlink::framework::detail::actor_ref_access_t::actor_type (actor)),
        std::string (native.actor_id ().value ()), native.object_generation ()),
      reply});
}


request_task_t<std::optional<zlink::message_t>> mesh_node_runtime_t::relay_application_actor (
  const actor_ref_t &actor,
  const stream_header_t &header,
  const zlink::message_t &payload,
  std::chrono::milliseconds timeout,
  bool await_remote_admission,
  std::optional<bound_session_relay_source_t> bound_session_source,
  runtime::protocol::actor_route_fence_t stale_route)
{
    runtime::messaging::client_call_codec_t codec;
    const auto kind = header.kind () == stream_message_kind_t::send
                        ? runtime::messaging::message_kind_t::command
                        : runtime::messaging::message_kind_t::request;
    auto envelope = codec.create_envelope (kind, actor_message_channel_name,
                                           std::string (header.packet_name ()), timeout);
    envelope.content_type = std::string (stream_content_type (header.codec ()));
    envelope.metadata = header.metadata ().values ();
    if (const auto correlation = header.correlation_id ())
        envelope.correlation_id = std::string (*correlation);
    if (const auto flow = header.flow_id ())
        envelope.flow_id = std::string (*flow);
    envelope.flow_origin = header.flow_origin ();
    co_return co_await detail::request_submission (relay_application_actor (
      actor, envelope, payload, timeout, zlink::routing_id_t::from (std::uint32_t{0}),
      std::move (stale_route), 0, runtime::protocol::wire_operation_id_t{}, 0,
      await_remote_admission, std::move (bound_session_source)));
}

request_task_t<std::optional<zlink::message_t>>
mesh_node_runtime_t::relay_application_actor (const actor_ref_t &actor,
                                              const runtime::messaging::envelope_header_t &header,
                                              const zlink::message_t &payload,
                                              std::chrono::milliseconds timeout)
{
    co_return co_await detail::request_submission (relay_application_actor (
      actor, header, payload, timeout, zlink::routing_id_t::from (std::uint32_t{0}),
      runtime::protocol::actor_route_fence_t{}, 0, runtime::protocol::wire_operation_id_t{}, 0));
}

request_task_t<std::optional<zlink::message_t>> mesh_node_runtime_t::relay_application_actor (
  actor_ref_t actor,
  runtime::messaging::envelope_header_t header,
  zlink::message_t payload,
  std::chrono::milliseconds timeout,
  zlink::routing_id_t source_node,
  runtime::protocol::actor_route_fence_t stale_route,
  std::uint8_t incoming_hop_count,
  runtime::protocol::wire_operation_id_t original_operation,
  std::uint64_t original_reply_route_id,
  bool await_remote_admission,
  std::optional<bound_session_relay_source_t> bound_session_source)
{
    const auto received_at = std::chrono::system_clock::now ();
    try {
        spot_node_runtime_t spot_runtime (_state->spot_state);
        const auto local_routing_id = co_await routing_id_async ();
        if (!local_routing_id) {
            co_return result_t<std::optional<zlink::message_t>>::failure (
              framework_error_kind_t::internal_failure,
              "Actor Message Follow requires a local routing identity");
        }
        const auto local_node = local_routing_id->to_hex ();
        auto payload_bytes = message_follow_payload_bytes (header, payload);
        payload_bytes += local_node.size () + message_follow_authority_path_bytes
                         + (header.metadata.contains (std::string (message_follow_path_key))
                              ? 1
                              : message_follow_path_key.size ());
        const bool has_exact_stale_route = stale_route.owner_lease_generation != 0;
        const bool exact_route_targets_local_source =
          has_exact_stale_route
          && stale_route.target_node_routing_id == local_routing_id->to_bytes ();
        auto acquired_follow =
          !exact_route_targets_local_source
            ? result_t<std::optional<detail::actor_message_follow_target_t>>::success (std::nullopt)
            : spot_runtime.try_acquire_actor_message_follow (actor, payload_bytes,
                                                             incoming_hop_count, stale_route);
        if (!acquired_follow) {
            co_return detail::propagate_failure<std::optional<zlink::message_t>> (
              acquired_follow, "Actor Message Follow admission failed");
        }
        if (acquired_follow.value ()) {
            const auto follow_target = std::move (*acquired_follow.value ());
            actor_message_follow_lease_t lease (spot_runtime, actor, follow_target.source_fence,
                                                payload_bytes);
            auto follow_path =
              advance_message_follow_path (header.metadata.values (), local_node,
                                           follow_target.source_fence.authority_owner_generation);
            if (!follow_path) {
                co_return detail::propagate_failure<std::optional<zlink::message_t>> (
                  follow_path, "Actor Message Follow loop detection failed");
            }
            const auto target_node =
              zlink::routing_id_t::from (std::string (follow_target.route.node_rid.value ()));
            auto target_identity = target_node.to_hex ();
            target_identity.push_back ('@');
            target_identity +=
              std::to_string (follow_target.target_fence.authority_owner_generation);
            if (follow_path.value ().visited.contains (target_identity)) {
                co_return result_t<std::optional<zlink::message_t>>::failure (
                  framework_error_kind_t::unavailable,
                  "Actor Message Follow target authority fence was already visited");
            }
            if (spot_runtime.actor_transfer_marker_enabled ()) {
                spot_runtime.emit_actor_transfer_marker (
                  "message_follow_relay", actor,
                  header.correlation_id.empty () ? std::string (actor.actor_id ().value ())
                                                 : std::string (header.correlation_id),
                  follow_target.route.spot_id, follow_target.route.node_rid);
            }
            spot_inbound_message_t metadata{.received_at = received_at};
            metadata.content_type = header.content_type;
            metadata.values = header.metadata.values ();
            if (header.kind == runtime::messaging::message_kind_t::request
                && !header.correlation_id.empty ()) {
                metadata.values.insert_or_assign ("__zlink.actorRequestId", header.correlation_id);
            }
            if (header.kind == runtime::messaging::message_kind_t::request
                && (original_operation.high != 0 || original_operation.low != 0)) {
                metadata.values[std::string (detail::actor_handoff_source_node_key)] =
                  source_node.to_hex ();
                metadata.values[std::string (detail::actor_handoff_parking_node_key)] =
                  local_routing_id->to_hex ();
                metadata.values[std::string (detail::actor_handoff_operation_high_key)] =
                  std::to_string (original_operation.high);
                metadata.values[std::string (detail::actor_handoff_operation_low_key)] =
                  std::to_string (original_operation.low);
                metadata.values[std::string (detail::actor_handoff_reply_route_key)] =
                  std::to_string (original_reply_route_id);
            }
            metadata.values[std::string (message_follow_path_key)] =
              std::move (follow_path.value ().encoded);
            metadata.values["__zlink.messageFollowHopCount"] =
              std::to_string (static_cast<unsigned int> (incoming_hop_count + 1));
            if (header.kind == runtime::messaging::message_kind_t::command)
                metadata.values["__zlink.actorRelayKind"] = "send";
            runtime::messaging::client_call_codec_t codec;
            auto request_header =
              codec.create_envelope (runtime::messaging::message_kind_t::request, "spot",
                                     spot_actor_packet_route_request_t::packet_name, timeout);
            // Message Follow owns a local relay window, but the next hop must
            // receive the original client-managed absolute deadline unchanged.
            request_header.deadline = header.deadline;
            auto request = make_spot_actor_packet_route_request (
              follow_target.actor, follow_target.route.spot_id, header.message_name, payload,
              metadata, follow_target.target_fence);
            auto request_parts =
              codec.encode_envelope_parts (request_header, request, *_serializers);
            const auto target_generation = co_await spot_runtime.resolve_spot_generation (
              target_node, follow_target.route.spot_id);
            if (!target_generation) {
                co_return result_t<std::optional<zlink::message_t>>::failure (
                  framework_error_kind_t::not_found,
                  "Actor message follow target Spot generation is unavailable");
            }
            auto origin = co_await get_or_create_spot_async ("__zlink-route-origin-"
                                                             + local_routing_id->to_hex ());
            host::pending_operation_t operation;
            auto submission = origin.request_to_spot (
              target_node, follow_target.route.spot_id, *target_generation, request_parts.items (),
              operation, zlink::send_flags_t::none, timeout);
            auto admitted = co_await detail::request_admission_source_t{};
            observe_request_failure (operation, admitted, "Actor message follow route request");
            const auto submitted = co_await submission;
            if (submitted != zlink::submit_result_t::ok) {
                co_return result_t<std::optional<zlink::message_t>>::failure (
                  framework_error_kind_t::internal_failure,
                  "Actor message follow route request was not submitted");
            }
            co_await detail::request_admitted_t{};
            auto completed =
              co_await await_request_reply (operation, "Actor message follow route request");
            if (!completed)
                co_return detail::result_access_t::failure<std::optional<zlink::message_t>> (
                  completed.exception ());
            runtime::messaging::message_parts_t reply_parts (std::move (completed.value ()));
            auto decoded = codec.decode_envelope_reply<spot_actor_packet_route_reply_t> (
              reply_parts, *_serializers, "Actor message follow reply is empty",
              "Actor message follow reply decode failed", header.message_name);
            if (!decoded)
                co_return detail::propagate_failure<std::optional<zlink::message_t>> (
                  decoded, "Actor message follow relay failed");
            if ((original_operation.high != 0 || original_operation.low != 0)
                && !source_node.to_bytes ().empty () && stale_route.owner_lease_generation != 0
                && spot_runtime.try_begin_actor_message_follow_notification (
                  actor, follow_target.source_fence, follow_target.target_fence)) {
                const auto accepted = co_await _node->send_message_follow (
                  source_node.to_bytes (),
                  runtime::protocol::message_follow_notice_t{
                    follow_target.source_fence, follow_target.target_fence,
                    static_cast<std::uint8_t> (incoming_hop_count + 1), 1,
                    static_cast<std::uint32_t> (std::min<std::size_t> (
                      payload_bytes, std::numeric_limits<std::uint32_t>::max ())),
                    original_operation, original_reply_route_id});
                (void) spot_runtime.complete_actor_message_follow_notification (
                  actor, follow_target.source_fence, follow_target.target_fence, accepted);
            }
            co_return result_t<std::optional<zlink::message_t>>::success (
              decoded.value ().has_reply
                ? std::make_optional (zlink::message_t::from (decoded.value ().payload))
                : std::nullopt);
        }
        const bool targets_local_node =
          !actor.node_rid ().empty ()
          && actor.node_rid ().value () == local_routing_id->to_string ();
        const auto &target_actor = actor;
        auto target_node_rid =
          zlink::routing_id_t::from (std::string (target_actor.node_rid ().value ()));
        if (has_exact_stale_route
            && (stale_route.actor_id != target_actor.actor_id ().value ()
                || stale_route.object_generation != target_actor.object_generation ()
                || stale_route.target_node_routing_id != target_node_rid.to_bytes ()
                || stale_route.authority_owner_generation == 0)) {
            co_return result_t<std::optional<zlink::message_t>>::failure (
              framework_error_kind_t::invalid_operation,
              "bound Session Actor route fence is inconsistent");
        }
        std::uint64_t authority_owner_generation = 0;
        std::uint64_t owner_lease_generation = 0;
        std::uint64_t node_generation = 0;
        if (targets_local_node && !spot_runtime.actor_route (target_actor)) {
            if (spot_runtime.actor_transfer_marker_enabled ()) {
                spot_runtime.emit_actor_transfer_marker ("message_follow_expired", target_actor, {},
                                                         std::nullopt, std::nullopt);
            }
            co_return result_t<std::optional<zlink::message_t>>::failure (
              framework_error_kind_t::unavailable, "Actor Message Follow route has expired");
        }
        if (has_exact_stale_route) {
            /* A committed Session binding is already an exact route snapshot.
             * Use its authority and owner fence together instead of combining
             * its target node with a Location cache entry from the previous
             * owner. Before command 44, the same rule sends the old exact
             * route to its source, where Message Follow can relay it. The
             * route names the target node (checked above), so this holds for
             * a binding to this node too: an Actor that just relocated here
             * may still have the previous owner's fence in the Location cache. */
            node_generation = stale_route.target_node_generation;
            authority_owner_generation = stale_route.authority_owner_generation;
            owner_lease_generation = stale_route.owner_lease_generation;
        } else if (_actor_route_resolver) {
            const auto resolved = co_await _actor_route_resolver (target_actor);
            if (!resolved || resolved->authority_owner_generation == 0
                || resolved->owner.lease_generation <= 0) {
                co_return result_t<std::optional<zlink::message_t>>::failure (
                  framework_error_kind_t::not_found, "Actor route fence is unavailable");
            }
            // A bound Session keeps the exact ActorRef established by bind.
            // The old owner either preserves the packet in its handoff backlog
            // or relays it through Message Follow. Replacing that route from a
            // location lookup here can split one Session's serial stream across
            // the old and new owners and let a later packet overtake backlog.
            if (!await_remote_admission)
                target_node_rid = resolved->node_rid;
            node_generation = resolved->node_generation;
            authority_owner_generation = resolved->authority_owner_generation;
            owner_lease_generation = static_cast<std::uint64_t> (resolved->owner.lease_generation);
        } else if (_user_spot_store) {
            const auto authority = co_await _user_spot_store->read_authority (
              runtime::actor_authority_key (target_actor.actor_id ().value ()));
            if (const auto *snapshot = std::get_if<authority_snapshot_t> (&authority)) {
                authority_owner_generation = snapshot->authority_owner_generation;
                node_generation = snapshot->allocation.target.node_lifecycle_generation;
            }
        }
        const auto kind = header.kind;
        auto encoded = encode_actor_packet (header, payload);
        const auto native_actor = host::mesh_node_t::remote_actor_ref (
          target_node_rid, std::string (target_actor.actor_id ().value ()),
          target_actor.object_generation ());
        const auto wire_bound_session_source = [&] {
            if (!bound_session_source)
                return std::optional<
                  runtime::protocol::actor_message_header_t::bound_session_source_t>{};
            return std::make_optional (
              runtime::protocol::actor_message_header_t::bound_session_source_t{
                bound_session_source->session_rid.to_bytes (),
                bound_session_source->binding_generation, bound_session_source->session_sequence});
        }();
        if (kind == runtime::messaging::message_kind_t::command) {
            const auto submitted = co_await send_to_actor (
              native_actor, encoded.items (), {}, authority_owner_generation,
              owner_lease_generation, wire_bound_session_source, node_generation);
            if (submitted != zlink::submit_result_t::ok) {
                co_return result_t<std::optional<zlink::message_t>>::failure (
                  runtime::messaging::map_submit_result_error_kind (submitted),
                  "Actor relay send was not accepted");
            }
            co_await detail::request_admitted_t{};
            co_return result_t<std::optional<zlink::message_t>>::success (std::nullopt);
        }

        host::pending_operation_t operation;
        auto submission = request_to_actor (native_actor, encoded.items (), operation, timeout, {},
                                            authority_owner_generation, owner_lease_generation,
                                            wire_bound_session_source, node_generation);
        auto admitted = co_await detail::request_admission_source_t{};
        observe_request_failure (operation, admitted, "Actor relay request");
        const auto submitted = co_await submission;
        if (submitted != zlink::submit_result_t::ok) {
            co_return result_t<std::optional<zlink::message_t>>::failure (
              runtime::messaging::map_submit_result_error_kind (submitted),
              "Actor relay request was not accepted");
        }
        co_await detail::request_admitted_t{};
        auto completed = co_await await_request_reply (operation, "Actor relay request");
        if (!completed)
            co_return detail::result_access_t::failure<std::optional<zlink::message_t>> (
              completed.exception ());
        co_return decode_actor_reply (
          runtime::messaging::message_parts_t (std::move (completed.value ())));
    }
    catch (const framework_exception_t &error) {
        co_return detail::result_access_t::failure<std::optional<zlink::message_t>> (error);
    }
    catch (const std::exception &error) {
        co_return result_t<std::optional<zlink::message_t>>::failure (
          framework_error_kind_t::internal_failure, error.what ());
    }
}

request_task_t<runtime::protocol::stream_bind_reply_tail_t>
mesh_node_runtime_t::bind_application_actor_session (const actor_ref_t &actor,
                                                     const zlink::routing_id_t &session_rid,
                                                     std::uint64_t binding_generation,
                                                     const runtime::spot_address_t &actor_route,
                                                     std::chrono::milliseconds timeout)
{
    try {
        if (binding_generation == 0 || actor_route.node_generation == 0
            || actor_route.authority_owner_generation == 0
            || actor_route.owner.lease_generation <= 0
            || actor_route.object_generation != actor.object_generation ()) {
            co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
              framework_error_kind_t::invalid_operation,
              "Remote Actor session binding fence is invalid");
        }
        const auto actor_fence = runtime::protocol::actor_route_fence_t{
          std::string (actor.actor_id ().value ()),
          actor.object_generation (),
          actor_route.node_rid.to_bytes (),
          actor_route.node_generation,
          actor_route.authority_owner_generation,
          static_cast<std::uint64_t> (actor_route.owner.lease_generation)};
        auto completion =
          std::make_shared<task_completion_source_t<runtime::protocol::stream_bind_reply_t>> ();
        auto output = completion->task ();
        auto admitted = co_await detail::request_admission_source_t{};
        detail::observe_request_failure (output, admitted);
        const runtime::protocol::bound_session_bind_t bind{
          0,
          actor_fence,
          session_rid.to_bytes (),
          {runtime::protocol::bound_session_binding_state_t::active, binding_generation}};
        const auto local = _node->status ();
        if (actor_fence.target_node_routing_id == local.routing_id ().to_bytes ()) {
            const auto owner = session_route_owner ();
            const auto current_actor = co_await _node->objects ().find_async (
              runtime::stateful::object_kind_t::actor, actor_fence.actor_id);
            if (!owner || !_bound_session_operations
                || !runtime::host::bound_session_bind_actor_matches (
                  actor_fence, current_actor, local.routing_id (), local.lifecycle_generation ())) {
                co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
                  framework_error_kind_t::unavailable,
                  "Actor session binding authority is unavailable");
            }
            std::optional<runtime::protocol::stream_bind_reply_t> terminal_reply;
            auto operation = _bound_session_operations->bind (
              bind, local.routing_id (), local.lifecycle_generation (), *owner,
              [&terminal_reply] (std::uint32_t terminal, std::uint32_t code,
                                 std::optional<runtime::protocol::stream_bind_reply_tail_t> tail) {
                  terminal_reply =
                    runtime::protocol::stream_bind_reply_t{{0, terminal, code}, std::move (tail)};
                  return true;
              });
            admitted->complete (result_t<void>::success ());
            const auto accepted = co_await operation;
            if (!terminal_reply) {
                terminal_reply = runtime::protocol::stream_bind_reply_t{
                  {0,
                   accepted.terminal_result.value_or (static_cast<std::uint32_t> (
                     runtime::protocol::request_terminal_result::internalError)),
                   accepted.failure_code},
                  accepted.reply_tail};
            }
            completion->complete (result_t<runtime::protocol::stream_bind_reply_t>::success (
              std::move (*terminal_reply)));
            if (accepted.replacement) {
                (void) co_await _node->transport ().send_bound_session_replaced (
                  accepted.replacement->retired_session.session_owner_node_routing_id,
                  *accepted.replacement);
            }
        } else {
            const auto submitted = co_await _node->transport ().request_bound_session_bind (
              actor_fence.target_node_routing_id, bind, timeout,
              [completion] (runtime::foundation::operation_terminal_t terminal,
                            ::zlink::framework::result_t<zlink::message_t> completion_payload) {
                  auto payload = std::move (completion_payload.value ());
                  if (terminal != runtime::foundation::operation_terminal_t::completed) {
                      const auto kind =
                        terminal == runtime::foundation::operation_terminal_t::timed_out
                          ? framework_error_kind_t::deadline_exceeded
                          : framework_error_kind_t::unavailable;
                      completion->complete (
                        result_t<runtime::protocol::stream_bind_reply_t>::failure (
                          kind, "Remote Actor session binding did not complete successfully"));
                      return;
                  }
                  try {
                      completion->complete (
                        result_t<runtime::protocol::stream_bind_reply_t>::success (
                          runtime::protocol::decode_stream_bind_reply (
                            runtime::protocol::message_bytes (payload))));
                  }
                  catch (const runtime::protocol::service_wire_error_t &) {
                      completion->complete (
                        result_t<runtime::protocol::stream_bind_reply_t>::failure (
                          framework_error_kind_t::protocol_error,
                          "Remote Actor session binding reply decode failed"));
                  }
              },
              admitted);
            if (!submitted) {
                co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
                  framework_error_kind_t::not_configured,
                  "Remote Actor session binding was not accepted");
            }
        }
        const auto reply = co_await output;
        if (reply.header.terminal_result == 0) {
            co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::success (
              *reply.binding);
        }
        if (reply.header.terminal_result
            == static_cast<std::uint32_t> (runtime::protocol::request_terminal_result::rejected)) {
            co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
              framework_error_kind_t::rejected, reply.binding && reply.binding->rejection_message
                                                  ? *reply.binding->rejection_message
                                                  : "Remote Actor rejected the Session binding");
        }
        if (reply.header.terminal_result
            == static_cast<std::uint32_t> (runtime::protocol::request_terminal_result::timedOut)) {
            co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
              framework_error_kind_t::deadline_exceeded,
              "Remote Actor duplicate-bind callback timed out");
        }
        const auto stale_route =
          reply.header.terminal_result
            == static_cast<std::uint32_t> (runtime::protocol::request_terminal_result::conflict)
          && reply.header.failure_code
               == static_cast<std::uint32_t> (
                 runtime::protocol::framework_error_code::actorLocationStale);
        if (stale_route) {
            if (_actor_route_invalidator)
                _actor_route_invalidator (actor_fence);
        }
        co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
          framework_error_kind_t::unavailable, "Remote Actor session binding was rejected");
    }
    catch (const framework_exception_t &error) {
        co_return detail::result_access_t::failure<runtime::protocol::stream_bind_reply_tail_t> (
          error);
    }
    catch (const std::exception &error) {
        co_return result_t<runtime::protocol::stream_bind_reply_tail_t>::failure (
          framework_error_kind_t::internal_failure, error.what ());
    }
}

task_t<void>
mesh_node_runtime_t::retire_application_actor_session (runtime::stateful::stream_binding_t binding,
                                                       zlink::routing_id_t session_rid,
                                                       std::chrono::milliseconds timeout)
{
    if (binding.binding_generation == 0
        || binding.actor.kind != runtime::stateful::object_kind_t::actor
        || binding.actor.key.empty () || binding.actor.object_generation == 0
        || binding.actor.authority_owner_generation == 0 || binding.actor.node_id.empty ()
        || binding.target_node_generation == 0 || binding.owner_lease_generation == 0
        || session_rid.to_bytes ().empty ()) {
        throw framework_exception_t (framework_error_kind_t::invalid_operation,
                                     "retired Actor session binding fence is invalid");
    }
    auto completion =
      std::make_shared<task_completion_source_t<runtime::protocol::reply_header_t>> ();
    auto output = completion->task ();
    const auto actor_owner = zlink::routing_id_t::from (binding.actor.node_id);
    const auto submitted = co_await _node->transport ().request_bound_session_bind (
      actor_owner.to_bytes (),
      runtime::protocol::bound_session_bind_t{
        0,
        runtime::protocol::actor_route_fence_t{
          binding.actor.key, binding.actor.object_generation, actor_owner.to_bytes (),
          binding.target_node_generation, binding.actor.authority_owner_generation,
          binding.owner_lease_generation},
        session_rid.to_bytes (),
        {runtime::protocol::bound_session_binding_state_t::tombstone, binding.binding_generation}},
      timeout,
      [completion] (runtime::foundation::operation_terminal_t terminal,
                    ::zlink::framework::result_t<zlink::message_t> completion_payload) {
          auto payload = std::move (completion_payload.value ());
          if (terminal != runtime::foundation::operation_terminal_t::completed) {
              completion->complete (result_t<runtime::protocol::reply_header_t>::failure (
                framework_error_kind_t::unavailable,
                "retired Actor session binding did not complete"));
              return;
          }
          try {
              completion->complete (result_t<runtime::protocol::reply_header_t>::success (
                runtime::protocol::decode_reply_header (
                  runtime::protocol::message_bytes (payload))));
          }
          catch (const runtime::protocol::service_wire_error_t &) {
              completion->complete (result_t<runtime::protocol::reply_header_t>::failure (
                framework_error_kind_t::protocol_error,
                "retired Actor session binding reply decode failed"));
          }
      });
    if (!submitted) {
        throw framework_exception_t (framework_error_kind_t::not_configured,
                                     "retired Actor session binding was not accepted");
    }
    const auto reply = co_await output;
    if (reply.terminal_result != 0) {
        throw framework_exception_t (framework_error_kind_t::invalid_operation,
                                     "retired Actor session binding was rejected");
    }
    co_return;
}

task_t<void> mesh_node_runtime_t::notify_application_actor_disconnected (
  const actor_ref_t &actor,
  runtime::stateful::stream_binding_t binding,
  std::chrono::milliseconds timeout)
{
    if (!binding.connection.owner_node_rid || binding.connection.owner_node_generation == 0)
        throw framework_exception_t (framework_error_kind_t::protocol_error,
                                     "Actor disconnect source identity is unavailable");
    const auto target =
      actor_ref_access_t::make (node_rid_t::from_string (binding.actor.node_id),
                                std::string (actor_ref_access_t::actor_type (actor)),
                                binding.actor.key, binding.actor.object_generation);
    const stream_header_t header (stream_message_kind_t::request, stream_codec_t::raw,
                                  stream_header_flags_t::none, std::nullopt,
                                  runtime::protocol::session_disconnected_packet_name);
    const auto payload = zlink::message_t::from (runtime::protocol::encode_session_disconnected (
      {binding.connection.owner_node_rid->to_bytes (), binding.connection.owner_node_generation,
       binding.binding_generation}));
    runtime::protocol::actor_route_fence_t route{
      binding.actor.key,
      binding.actor.object_generation,
      zlink::routing_id_t::from (binding.actor.node_id).to_bytes (),
      binding.target_node_generation,
      binding.actor.authority_owner_generation,
      binding.owner_lease_generation};
    auto request = relay_application_actor (target, header, payload, timeout, false, std::nullopt,
                                            std::move (route));
    co_await detail::request_task_access_t::physical_reply (request);
    co_return;
}

result_t<mesh_node_runtime_t::operation_completion_t>
mesh_node_runtime_t::wait_for_completion (const host::pending_operation_t &operation,
                                          std::chrono::milliseconds timeout,
                                          std::optional<zlink::routing_id_t> target)
{
    struct completion_wait_scope_t final
    {
        completion_wait_scope_t (std::atomic_uint64_t &count,
                                 std::condition_variable &settled,
                                 bool active) :
            count (count), settled (settled), active (active)
        {
            if (active)
                count.fetch_add (1, std::memory_order_acq_rel);
        }
        ~completion_wait_scope_t ()
        {
            if (active) {
                count.fetch_sub (1, std::memory_order_acq_rel);
                settled.notify_all ();
            }
        }
        std::atomic_uint64_t &count;
        std::condition_variable &settled;
        bool active;
    } completion_wait (_active_completion_waiters, _completion_ready,
                       target
                         && (!routing_id () || target->to_bytes () != routing_id ()->to_bytes ()));
    struct wait_state_t
    {
        std::mutex mutex;
        std::condition_variable ready;
        std::optional<result_t<operation_completion_t>> result;
    };
    auto state = std::make_shared<wait_state_t> ();
    auto pending = operation.completion->task ();
    detail::observe_task_completion (pending, [state] (const auto &result) {
        {
            std::lock_guard lock (state->mutex);
            state->result.emplace (result);
        }
        state->ready.notify_one ();
    });
    std::unique_lock lock (state->mutex);
    if (!state->ready.wait_for (lock, timeout, [&] { return state->result.has_value (); })) {
        const auto local = routing_id ();
        const bool targets_local_node =
          target && local && target->to_bytes () == local->to_bytes ();
        if (target && !targets_local_node
            && !_node->transport ().topology ().peer (target->to_bytes ())) {
            return result_t<operation_completion_t>::failure (
              framework_error_kind_t::unavailable,
              "MeshNode target RouteMesh peer became unavailable");
        }
        return detail::boundary_failure<operation_completion_t> (
          detail::boundary_error_t::timed_out, "MeshNode operation timed out");
    }
    return std::move (*state->result);
}

task_t<mesh_node_runtime_t::operation_completion_t>
mesh_node_runtime_t::await_completion (const host::pending_operation_t &operation)
{
    return operation.completion->task ();
}

namespace
{
std::exception_ptr request_completion_failure (std::uint32_t terminal,
                                               std::uint32_t failure_code,
                                               std::string_view operation_name)
{
    if (terminal == static_cast<std::uint32_t> (zlink::request_result_t::ok))
        return {};
    return std::make_exception_ptr (
      runtime::messaging::request_failure_mapper_t{}.reply_header_exception (
        terminal, failure_code, std::string (operation_name)));
}

std::exception_ptr
request_completion_failure (const result_t<host::operation_completion_t> &completion,
                            std::string_view operation_name)
{
    if (!completion)
        return completion.exception ();
    const auto &record = completion.value ().record;
    return request_completion_failure (static_cast<std::uint32_t> (record.terminal_result),
                                       static_cast<std::uint32_t> (record.failure_errno),
                                       operation_name);
}

result_t<result_t<runtime::messaging::message_parts_t>>
decode_request_reply (const result_t<host::operation_completion_t> &result,
                      std::string_view operation_name)
try {
    using reply_result_t = result_t<runtime::messaging::message_parts_t>;
    auto failure = request_completion_failure (result, operation_name);
    auto reply = failure ? detail::result_access_t::failure<runtime::messaging::message_parts_t> (
                             std::move (failure))
                         : reply_result_t::success (
                             runtime::messaging::message_parts_t::borrow (result.value ().parts));
    return result_t<reply_result_t>::success (std::move (reply));
}
catch (...) {
    return detail::current_exception_result<result_t<runtime::messaging::message_parts_t>> ();
}

}

task_t<void> mesh_node_runtime_t::register_actor_request (
  host::pending_operation_t &operation,
  std::chrono::milliseconds timeout,
  std::shared_ptr<task_completion_source_t<void>> admitted)
{
    if (!_node)
        throw framework_exception_t (framework_error_kind_t::unavailable,
                                     "Actor request source has not started");
    co_await _node->register_actor_request (operation, timeout);
    observe_request_failure (operation, admitted, "Actor request");
}

void mesh_node_runtime_t::prepare_actor_request_reply (
  host::pending_operation_t &operation,
  request_receiver_t<result_t<runtime::messaging::message_parts_t>> receiver)
{
    operation.receiver = [receiver] (const auto &result) mutable {
        receiver.complete (decode_request_reply (result, "Actor request"));
    };
    auto completion = operation.completion->task ();
    observe_task_terminal (completion, [fail = receiver.fail_public] (const auto &result) {
        if (auto failure = request_completion_failure (result, "Actor request"))
            fail (std::move (failure));
    });
}

void mesh_node_runtime_t::observe_request_failure (
  const host::pending_operation_t &operation,
  const std::shared_ptr<task_completion_source_t<void>> &admitted,
  std::string_view operation_name)
{
    auto completion = await_completion (operation);
    detail::observe_task_terminal (completion, [admitted, operation_name] (const auto &result) {
        if (auto failure = request_completion_failure (result, operation_name))
            admitted->complete (detail::result_access_t::failure<void> (std::move (failure)));
    });
}

task_t<result_t<runtime::messaging::message_parts_t>>
mesh_node_runtime_t::await_request_reply (const host::pending_operation_t &operation,
                                          std::string_view operation_name)
{
    using reply_result_t = result_t<runtime::messaging::message_parts_t>;
    auto completion = await_completion (operation);
    return detail::project_task_terminal<reply_result_t> (
      completion, [operation_name] (const result_t<host::operation_completion_t> &result) {
          return decode_request_reply (result, operation_name);
      });
}

std::optional<zlink::submit_result_t>
mesh_node_runtime_t::classify_node_target_from_topology (const zlink::routing_id_t &target,
                                                         bool &unknown) const
{
    using node_target_t = runtime::mesh::raw_mesh_node_owner_t::node_target_t;
    const auto classified =
      _node->transport ().classify_node_target ({target.data (), target.size ()});
    unknown = classified == node_target_t::unknown;
    if (classified == node_target_t::object_client)
        return zlink::submit_result_t::not_found;
    return std::nullopt;
}

task_t<std::optional<zlink::submit_result_t>>
mesh_node_runtime_t::classify_unknown_node_target (const zlink::routing_id_t &target) const
{
    if (!_user_spot_store)
        return task_t<std::optional<zlink::submit_result_t>> (
          result_t<std::optional<zlink::submit_result_t>>::success (std::nullopt));
    return lookup_unknown_node_target (target);
}

task_t<std::optional<zlink::submit_result_t>>
mesh_node_runtime_t::lookup_unknown_node_target (zlink::routing_id_t target) const
{
    try {
        location_page_request_t page;
        for (;;) {
            const auto listed =
              co_await _user_spot_store->list_mesh_nodes (_state->mesh_name, page);
            const auto found = std::find_if (listed.items.begin (), listed.items.end (),
                                             [&target] (const mesh_node_descriptor_t &descriptor) {
                                                 return descriptor.rid == target;
                                             });
            if (found != listed.items.end ()) {
                co_return found->object_role == object_role_t::client
                  ? std::optional<zlink::submit_result_t> (zlink::submit_result_t::not_found)
                  : std::nullopt;
            }
            if (!listed.continuation_token) {
                /* The target being absent from this page of the Location
                 * Store is not proof it does not exist as a live direct-send
                 * peer: route-only mesh members (object_role=none, e.g. a
                 * RouteMesh client with no spot hosting) are never published
                 * to the Location Store, so an admitted transport-level peer
                 * legitimately never appears here. Returning not_found
                 * unconditionally in this branch used to short-circuit
                 * every direct requestToNode/sendToNode before the real
                 * admission check (raw_mesh_node_owner_t's
                 * _topology.peer() gate) ever ran, permanently classifying
                 * such peers as not found regardless of admission state.
                 * Falling through with nullopt lets the caller consult the
                 * actual transport-level topology instead. */
                co_return std::nullopt;
            }
            page.continuation_token = listed.continuation_token;
        }
    }
    catch (...) {
        co_return std::nullopt;
    }
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_node (const zlink::routing_id_t &target,
                                   const std::vector<zlink::message_t> &parts,
                                   std::vector<std::uint8_t> metadata)
{
    try {
        if (!_node)
            throw configuration_error ("MeshNode has not started");
        bool unknown_target = false;
        if (const auto classified = classify_node_target_from_topology (target, unknown_target))
            return task_t<zlink::submit_result_t> (
              result_t<zlink::submit_result_t>::success (*classified));
        if (unknown_target)
            return send_to_unknown_node (target, parts);
        (void) metadata;
        return _node->send_to_node (target, parts);
    }
    catch (...) {
        return task_t<zlink::submit_result_t> (current_exception_result<zlink::submit_result_t> ());
    }
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_node (const zlink::routing_id_t &target,
                                   std::vector<zlink::message_t> &&parts,
                                   std::vector<std::uint8_t> metadata)
{
    try {
        if (!_node)
            throw configuration_error ("MeshNode has not started");
        bool unknown_target = false;
        if (const auto classified = classify_node_target_from_topology (target, unknown_target))
            return task_t<zlink::submit_result_t> (
              result_t<zlink::submit_result_t>::success (*classified));
        if (unknown_target)
            return send_to_unknown_node (target, std::move (parts));
        (void) metadata;
        return _node->send_to_node (target, std::move (parts));
    }
    catch (...) {
        return task_t<zlink::submit_result_t> (current_exception_result<zlink::submit_result_t> ());
    }
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_unknown_node (zlink::routing_id_t target,
                                           std::vector<zlink::message_t> parts)
{
    if (const auto classified = co_await classify_unknown_node_target (target))
        co_return *classified;
    co_return co_await _node->send_to_node (target, std::move (parts));
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_node (const zlink::routing_id_t &target,
                                   const std::vector<zlink::message_t> &parts,
                                   const std::map<std::string, std::string> &metadata)
{
    const auto encoded = mesh_metadata_codec_t::encode (metadata);
    co_return co_await send_to_node (target, parts, std::vector<std::uint8_t> (encoded));
}

/* Submission of a known target is the host runtime's own task (hot path E4):
 * no coroutine wraps it to forward the same result. Only a target unknown to
 * the topology suspends, for the Location Store classification. A failure
 * stays the returned task's result, as it was inside a coroutine. */
template <typename Classified, typename Known, typename Unknown>
auto mesh_node_runtime_t::dispatch_node_request (const zlink::routing_id_t &target,
                                                 Classified &&classified,
                                                 Known &&known,
                                                 Unknown &&unknown) -> decltype (known ())
{
    if (!_node)
        throw configuration_error ("MeshNode has not started");
    bool unknown_target = false;
    if (const auto result = classify_node_target_from_topology (target, unknown_target))
        return classified (*result);
    if (unknown_target) {
        auto classification = classify_unknown_node_target (target);
        if (!classification.await_ready ())
            return unknown (std::move (classification));
        if (const auto result = detail::task_result_access_t::read (classification).value ())
            return classified (*result);
    }
    return known ();
}

namespace
{
using node_reply_t = result_t<runtime::messaging::message_parts_t>;
node_reply_t node_submission_failure (zlink::submit_result_t submitted)
{
    return detail::result_access_t::failure<runtime::messaging::message_parts_t> (
      runtime::messaging::map_node_request_submit_exception (submitted));
}
}

namespace
{
template <typename TPrepare, typename TAccepted>
void compose_node_request_submission (task_t<zlink::submit_result_t> submission,
                                      request_receiver_t<node_reply_t> receiver,
                                      TPrepare prepare,
                                      TAccepted accepted)
{
    const auto *immediate =
      submission.await_ready () ? &detail::task_result_access_t::read (submission) : nullptr;
    if (immediate && (!*immediate || immediate->value () != zlink::submit_result_t::ok)) {
        auto failure = *immediate ? node_submission_failure (immediate->value ())
                                  : result_access_t::failure<runtime::messaging::message_parts_t> (
                                      immediate->exception ());
        receiver.admitted->complete (result_access_t::failure<void> (failure.exception ()));
        receiver.complete (result_t<node_reply_t>::success (std::move (failure)));
        return;
    }
    // Pending/accepted submissions retain the earlier physical-failure observation.
    prepare ();
    auto deliver = [receiver = std::move (receiver), accepted = std::move (accepted)] (
                     const result_t<zlink::submit_result_t> &submitted) mutable {
        if (!submitted) {
            receiver.admitted->complete (result_access_t::failure<void> (submitted.exception ()));
            receiver.complete (result_access_t::failure<node_reply_t> (submitted.exception ()));
            return;
        }
        if (submitted.value () != zlink::submit_result_t::ok) {
            auto failure = node_submission_failure (submitted.value ());
            receiver.admitted->complete (result_access_t::failure<void> (failure.exception ()));
            receiver.complete (result_t<node_reply_t>::success (std::move (failure)));
            return;
        }
        receiver.admitted->complete (result_t<void>::success ());
        accepted (std::move (receiver));
    };
    if (immediate)
        deliver (*immediate);
    else
        // Preserve the suspended admission's existing resume/cancellation owner.
        observe_task_completion (submission, std::move (deliver));
}

} // namespace

void mesh_node_runtime_t::compose_node_request_reply (host::pending_operation_t operation,
                                                      task_t<zlink::submit_result_t> submission,
                                                      request_receiver_t<node_reply_t> receiver)
{
    const auto admitted = receiver.admitted;
    compose_node_request_submission (
      std::move (submission), std::move (receiver),
      [this, operation, admitted] {
          observe_request_failure (operation, admitted, "MeshNode request");
      },
      [operation] (request_receiver_t<node_reply_t> receiver) mutable {
          auto completion = operation.completion->task ();
          observe_task_terminal (
            completion, [receiver = std::move (receiver)] (const auto &result) mutable {
                receiver.complete (decode_request_reply (result, "MeshNode request"));
            });
      });
}

void mesh_node_runtime_t::submit_node_request_reply (const zlink::routing_id_t &target,
                                                     runtime::messaging::message_parts_t parts,
                                                     std::chrono::milliseconds timeout,
                                                     request_receiver_t<node_reply_t> receiver)
{
    runtime::foundation::operation_registry_t::callback_t completion;
    try {
        completion = runtime::foundation::operation_registry_t::callback_t (
          receiver.complete.template capture<runtime::foundation::operation_terminal_t,
                                             result_t<zlink::message_t>> (
            [host = _node, complete = receiver.complete.borrow (),
             admitted = receiver.admitted] (runtime::foundation::operation_terminal_t terminal,
                                            result_t<zlink::message_t> payload) mutable {
                try {
                    const auto &message = payload.value ();
                    const auto status = runtime::messaging::request_failure_mapper_t{}
                                          .operation_reply_status (terminal, message)
                                          .value ();
                    if (const auto failure = request_completion_failure (
                          status.terminal_result, status.failure_code, "MeshNode request"))
                        std::rethrow_exception (failure);
                    auto views = runtime::protocol::decode_application_part_views (
                      runtime::protocol::message_bytes (message), host->capture_flow (),
                      complete.resource ());
                    complete (result_t<node_reply_t>::success (
                      node_reply_t::success (runtime::messaging::message_parts_t::borrow (views))));
                }
                catch (const runtime::protocol::service_wire_error_t &) {
                    auto failure = result_access_t::failure<runtime::messaging::message_parts_t> (
                      runtime::messaging::request_failure_mapper_t{}.reply_header_exception (
                        static_cast<std::uint32_t> (zlink::request_result_t::protocol_error), 0,
                        "MeshNode request"));
                    admitted->complete (result_access_t::failure<void> (failure.exception ()));
                    complete (result_t<node_reply_t>::success (std::move (failure)));
                }
                catch (...) {
                    auto failure = current_exception_result<runtime::messaging::message_parts_t> ();
                    admitted->complete (result_access_t::failure<void> (failure.exception ()));
                    complete (result_t<node_reply_t>::success (std::move (failure)));
                }
            }));
        // The stored callback now owns this receiver, including submission failures
        // before registration. Keep no independent physical fallback after transfer.
        receiver.complete = {};
        _node->transport ().submit_node_request (
          {target.data (), target.size ()}, std::move (parts).take_application_payload (), timeout,
          std::move (completion), receiver.admitted);
    }
    catch (...) {
        const auto failure = std::current_exception ();
        receiver.admitted->complete (result_access_t::failure<void> (failure));
        if (completion)
            completion (runtime::foundation::operation_terminal_t::transport_failed,
                        result_access_t::failure<zlink::message_t> (failure));
        else if (receiver.complete)
            receiver.complete (result_access_t::failure<node_reply_t> (failure));
    }
}

void mesh_node_runtime_t::request_node_reply (const zlink::routing_id_t &target,
                                              runtime::messaging::message_parts_t parts,
                                              std::chrono::milliseconds timeout,
                                              request_receiver_t<node_reply_t> receiver)
{
    dispatch_node_request (
      target,
      [&] (zlink::submit_result_t result) {
          auto failure = node_submission_failure (result);
          receiver.admitted->complete (result_access_t::failure<void> (failure.exception ()));
          receiver.complete (result_t<node_reply_t>::success (std::move (failure)));
      },
      [&] { submit_node_request_reply (target, std::move (parts), timeout, std::move (receiver)); },
      [&] (auto classification) {
          request_unknown_node_reply (target, std::move (parts), timeout,
                                      std::move (classification), std::move (receiver));
      });
}

void mesh_node_runtime_t::request_unknown_node_reply (
  zlink::routing_id_t target,
  runtime::messaging::message_parts_t parts,
  std::chrono::milliseconds timeout,
  task_t<std::optional<zlink::submit_result_t>> classification,
  request_receiver_t<node_reply_t> receiver)
{
    observe_task_completion (
      classification, [this, target = std::move (target), parts = std::move (parts), timeout,
                       receiver = std::move (receiver)] (const auto &classified) mutable {
          try {
              if (!classified)
                  classified.value ();
              if (classified.value ()) {
                  auto failure = node_submission_failure (*classified.value ());
                  receiver.admitted->complete (
                    result_access_t::failure<void> (failure.exception ()));
                  receiver.complete (result_t<node_reply_t>::success (std::move (failure)));
                  return;
              }
              submit_node_request_reply (target, std::move (parts), timeout, receiver);
          }
          catch (...) {
              auto failure = current_exception_result<node_reply_t> ();
              receiver.admitted->complete (result_access_t::failure<void> (failure.exception ()));
              receiver.complete (std::move (failure));
          }
      });
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::request_to_node (const zlink::routing_id_t &target,
                                      std::vector<zlink::message_t> parts,
                                      host::pending_operation_t &operation_id,
                                      std::chrono::milliseconds timeout,
                                      std::vector<std::uint8_t> metadata)
try {
    (void) metadata;
    return dispatch_node_request (
      target,
      [] (zlink::submit_result_t result) {
          return task_t<zlink::submit_result_t> (
            result_t<zlink::submit_result_t>::success (result));
      },
      [&] { return _node->request_to_node (target, std::move (parts), operation_id, timeout); },
      [&] (auto classification) {
          return request_to_unknown_node (target, std::move (parts), operation_id, timeout,
                                          std::move (classification));
      });
}
catch (...) {
    return task_t<zlink::submit_result_t> (
      detail::current_exception_result<zlink::submit_result_t> ());
}

task_t<zlink::submit_result_t> mesh_node_runtime_t::request_to_unknown_node (
  const zlink::routing_id_t &target,
  std::vector<zlink::message_t> parts,
  host::pending_operation_t &operation_id,
  std::chrono::milliseconds timeout,
  task_t<std::optional<zlink::submit_result_t>> classification)
{
    if (const auto classified = co_await classification)
        co_return *classified;
    co_return co_await _node->request_to_node (target, std::move (parts), operation_id, timeout);
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::request_to_node (const zlink::routing_id_t &target,
                                      const std::vector<zlink::message_t> &parts,
                                      host::pending_operation_t &operation_id,
                                      std::chrono::milliseconds timeout,
                                      const std::map<std::string, std::string> &metadata)
try {
    const auto encoded = mesh_metadata_codec_t::encode (metadata);
    return request_to_node (target, parts, operation_id, timeout,
                            std::vector<std::uint8_t> (encoded));
}
catch (...) {
    return task_t<zlink::submit_result_t> (
      detail::current_exception_result<zlink::submit_result_t> ());
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_channel (const std::string &channel_name,
                                      const std::vector<zlink::message_t> &parts,
                                      std::vector<std::uint8_t> metadata)
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    (void) metadata;
    co_return co_await _node->send_to_channel (channel_name, parts);
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::send_to_channel (const std::string &channel_name,
                                      const std::vector<zlink::message_t> &parts,
                                      const std::map<std::string, std::string> &metadata)
{
    const auto encoded = mesh_metadata_codec_t::encode (metadata);
    co_return co_await send_to_channel (channel_name, parts, std::vector<std::uint8_t> (encoded));
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::request_to_channel (const std::string &channel_name,
                                         const std::vector<zlink::message_t> &parts,
                                         host::pending_operation_t &operation_id,
                                         std::chrono::milliseconds timeout,
                                         std::vector<std::uint8_t> metadata)
try {
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    (void) metadata;
    return _node->request_to_channel (channel_name, parts, operation_id, timeout);
}
catch (...) {
    return task_t<zlink::submit_result_t> (
      detail::current_exception_result<zlink::submit_result_t> ());
}

task_t<zlink::submit_result_t>
mesh_node_runtime_t::request_to_channel (const std::string &channel_name,
                                         const std::vector<zlink::message_t> &parts,
                                         host::pending_operation_t &operation_id,
                                         std::chrono::milliseconds timeout,
                                         const std::map<std::string, std::string> &metadata)
try {
    const auto encoded = mesh_metadata_codec_t::encode (metadata);
    return request_to_channel (channel_name, parts, operation_id, timeout,
                               std::vector<std::uint8_t> (encoded));
}
catch (...) {
    return task_t<zlink::submit_result_t> (
      detail::current_exception_result<zlink::submit_result_t> ());
}

task_t<std::size_t> mesh_node_runtime_t::dispatch_ready (
  runtime::mesh::service_mailbox_t::application_dispatch_t dispatch,
  bool accept_application_receive,
  std::function<bool ()> next_application_receive,
  std::optional<zlink::poll_event_flag_t> waited)
{
    try {
        if (!dispatch)
            throw configuration_error ("MeshNode dispatch callback is required");
        return _node->dispatch_ready (std::move (dispatch), accept_application_receive,
                                      std::move (next_application_receive), waited);
    }
    catch (...) {
        return task_t<std::size_t> (detail::current_exception_result<std::size_t> ());
    }
}

task_t<std::size_t> mesh_node_runtime_t::dispatch_hosted_ready (
  runtime::mesh::service_mailbox_t::application_dispatch_t dispatch,
  bool accept_application_receive,
  std::function<bool ()> next_application_receive,
  std::optional<zlink::poll_event_flag_t> waited)
{
    try {
        if (!dispatch)
            throw configuration_error ("MeshNode dispatch callback is required");
        return _node->dispatch_hosted_ready (std::move (dispatch), accept_application_receive,
                                             std::move (next_application_receive), waited);
    }
    catch (...) {
        return task_t<std::size_t> (detail::current_exception_result<std::size_t> ());
    }
}

host::node_status_t mesh_node_runtime_t::status () const
{
    if (!_node) {
        throw configuration_error ("MeshNode has not started");
    }
    return _node->status ();
}

task_t<std::tuple<std::vector<std::string>, std::int32_t, std::int32_t>>
mesh_node_runtime_t::monitoring_configuration_async () const
{
    return _state->lane.run_task ([state = _state] {
        return std::tuple{channel_names_on_lane (*state), state->actor_limit, state->spot_limit};
    });
}

task_t<std::pair<std::size_t, std::size_t>> mesh_node_runtime_t::monitoring_counts_async () const
{
    return spot_node_runtime_t (_state->spot_state).monitoring_counts_async ();
}

void mesh_node_runtime_t::configure_relocation_metric_context (
  runtime::stateful::eligible_relocation_unit_t::canonical_wire_context_t &wire,
  runtime::stateful::object_kind_t kind,
  const std::string &stable_type) const
{
    // Startup registrations are immutable while relocation runs. Observe that catalog;
    // metrics never participate in the authority or dispatch decision.
    const auto &catalog = *_state->spot_state;
    wire.monitoring = catalog.monitoring;
    wire.dispatch = &catalog.dispatch;
    wire.mesh_name = _state->mesh_name;
    if (kind == runtime::stateful::object_kind_t::actor) {
        const auto factory = catalog.actor_factories.find (stable_type);
        if (factory != catalog.actor_factories.end ())
            wire.policy = factory->second.relocation.kind;
    } else {
        const auto factory = catalog.spot_factory_relocations.find (stable_type);
        if (factory != catalog.spot_factory_relocations.end ())
            wire.policy = factory->second.kind;
    }
}

std::string mesh_node_runtime_t::mesh_name () const
{
    return _state->lane.run_sync ([&] { return _state->mesh_name; });
}

std::chrono::milliseconds mesh_node_runtime_t::default_request_timeout () const
{
    return _state->lane.run_sync ([&] { return _state->default_request_timeout; });
}

std::optional<zlink::routing_id_t> mesh_node_runtime_t::routing_id () const
{
    if (_node)
        return zlink::routing_id_t::from (
          _node->transport ().startup_descriptor ().node_routing_id);
    return _state->lane.run_sync ([&] { return _state->routing_id; });
}

task_t<std::optional<zlink::routing_id_t>> mesh_node_runtime_t::routing_id_async () const
{
    if (_node)
        return task_t<std::optional<zlink::routing_id_t>> (
          result_t<std::optional<zlink::routing_id_t>>::success (
            zlink::routing_id_t::from (_node->transport ().startup_descriptor ().node_routing_id)));
    const auto state = _state;
    return state->lane.run_task ([state] { return state->routing_id; });
}

task_t<std::pair<std::string, std::optional<zlink::routing_id_t>>>
mesh_node_runtime_t::identity_async () const
{
    if (_node) {
        const auto &descriptor = _node->transport ().startup_descriptor ();
        using identity_t = std::pair<std::string, std::optional<zlink::routing_id_t>>;
        return task_t<identity_t> (result_t<identity_t>::success (
          {descriptor.mesh_name, zlink::routing_id_t::from (descriptor.node_routing_id)}));
    }
    const auto state = _state;
    return state->lane.run_task (
      [state] { return std::pair{state->mesh_name, state->routing_id}; });
}

std::string mesh_node_runtime_t::listen_endpoint () const
{
    return _state->lane
      .run ([&] {
          if (_state->listen_port && !_state->bind_host_override) {
              if (const auto options = _state->framework_options.lock ()) {
                  return mesh_endpoint_notation::normalize_endpoint (
                    "tcp://" + mesh_endpoint_notation::bracket_ipv6_host (options->bind_host) + ":"
                    + std::to_string (*_state->listen_port));
              }
          }
          return _state->listen_endpoint;
      })
      .get ();
}

object_role_t mesh_node_runtime_t::object_role () const
{
    return _state->lane.run ([&] { return _state->object_role; }).get ();
}

std::vector<std::string> mesh_node_runtime_t::channel_names () const
{
    return _state->lane.run_checked ([state = _state] { return channel_names_on_lane (*state); })
      .get ();
}

std::vector<std::string>
mesh_node_runtime_t::channel_names_on_lane (const mesh_node_builder_state_t &state)
{
    std::vector<std::string> result;
    result.reserve (state.channels.size ());
    for (const auto &[name, _] : state.channels)
        result.push_back (name);
    return result;
}

std::map<std::string, int> mesh_node_runtime_t::channel_weights () const
{
    return _state->lane
      .run ([&] {
          std::map<std::string, int> result;
          for (const auto &[name, registration] : _state->channels)
              if (registration.server)
                  result.emplace (name, registration.weight);
          return result;
      })
      .get ();
}

int mesh_node_runtime_t::placement_weight () const
{
    return _state->lane.run ([&] { return _state->placement_weight; }).get ();
}

std::int32_t mesh_node_runtime_t::actor_limit () const
{
    return _state->lane.run ([&] { return _state->actor_limit; }).get ();
}

std::int32_t mesh_node_runtime_t::spot_limit () const
{
    return _state->lane.run ([&] { return _state->spot_limit; }).get ();
}

std::uint64_t mesh_node_runtime_t::active_actor_count () const
{
    return spot_node_runtime_t (_state->spot_state).local_actor_refs ().size ();
}

std::uint64_t mesh_node_runtime_t::active_spot_count () const
{
    return spot_node_runtime_t (_state->spot_state).active_user_spot_count ();
}

activation_admission_t &mesh_node_runtime_t::activation_admission () const
{
    return *_state->spot_state->activation_admission;
}

void mesh_node_runtime_t::set_placement_weight (int weight)
{
    if (!_node)
        throw configuration_error ("MeshNode has not started");
    if (weight < 0 || weight > 10000)
        throw configuration_error ("placement weight must be in range 0..10000");
    std::function<void (const std::map<std::string, int> &, int, std::uint64_t)> publisher;
    std::map<std::string, int> channel_weights;
    _state->lane
      .run ([&] {
          publisher = _descriptor_publisher;
          for (const auto &[name, registration] : _state->channels)
              if (registration.server)
                  channel_weights.emplace (name, registration.weight);
      })
      .get ();
    const auto published = native_node ().transport ().publish_descriptor_update (
      [weight] (runtime::mesh::service_node_descriptor_t &descriptor) {
          if (descriptor.descriptor_revision == std::numeric_limits<std::uint64_t>::max ())
              throw configuration_error ("MeshNode descriptor revision is exhausted");
          descriptor.placement_weight = weight;
          ++descriptor.descriptor_revision;
      });
    if (publisher)
        publisher (channel_weights, weight, published.descriptor_revision);
    _state->lane.run ([&] { _state->placement_weight = weight; }).get ();
}

void mesh_node_runtime_t::set_channel_weight (const std::string &channel_name, int weight)
{
    if (!_node)
        throw configuration_error ("MeshNode has not started");
    if (weight < 0 || weight > 10000)
        throw configuration_error ("channel weight must be in range 0..10000");
    std::function<void (const std::map<std::string, int> &, int, std::uint64_t)> publisher;
    std::map<std::string, int> channel_weights;
    int placement_weight = 100;
    _state->lane
      .run ([&] {
          for (const auto &[name, registration] : _state->channels)
              if (registration.server)
                  channel_weights.emplace (name,
                                           name == channel_name ? weight : registration.weight);
          placement_weight = _state->placement_weight;
          publisher = _descriptor_publisher;
      })
      .get ();
    const auto published = native_node ().transport ().publish_descriptor_update (
      [&channel_name, weight] (runtime::mesh::service_node_descriptor_t &descriptor) {
          const auto descriptor_channel =
            runtime::mesh::find_service_channel (descriptor, channel_name);
          if (!descriptor_channel)
              throw configuration_error ("RouteMesh channel is not configured: "
                                         + descriptor.mesh_name + "/" + channel_name);
          descriptor_channel->weight = weight;
          if (descriptor.descriptor_revision == std::numeric_limits<std::uint64_t>::max ())
              throw configuration_error ("MeshNode descriptor revision is exhausted");
          ++descriptor.descriptor_revision;
      });
    if (publisher)
        publisher (channel_weights, placement_weight, published.descriptor_revision);
    _state->lane.run ([&] { _state->channels.at (channel_name).weight = weight; }).get ();
}

void mesh_node_runtime_t::application_work_enqueued () noexcept
{
    _pending_application_callbacks.fetch_add (1, std::memory_order_relaxed);
}

void mesh_node_runtime_t::application_work_started () noexcept
{
    _pending_application_callbacks.fetch_sub (1, std::memory_order_relaxed);
    _active_application_callbacks.fetch_add (1, std::memory_order_relaxed);
}

void mesh_node_runtime_t::application_work_finished () noexcept
{
    _active_application_callbacks.fetch_sub (1, std::memory_order_relaxed);
}

void mesh_node_runtime_t::note_local_node_submit_attempt ()
{
}

void mesh_node_runtime_t::local_application_work_finished () noexcept
{
    application_work_finished ();
}

std::uint64_t mesh_node_runtime_t::pending_application_callbacks () const noexcept
{
    return _pending_application_callbacks.load (std::memory_order_relaxed);
}

std::uint64_t mesh_node_runtime_t::active_application_callbacks () const noexcept
{
    return _active_application_callbacks.load (std::memory_order_relaxed);
}

std::size_t mesh_node_runtime_t::pending_transport_operations () const noexcept
{
    return _node ? _node->pending_operation_count () : 0;
}

std::uint64_t mesh_node_runtime_t::active_completion_waiters () const noexcept
{
    return _active_completion_waiters.load (std::memory_order_acquire);
}

std::shared_ptr<mesh_node_runtime_t> mesh_node_runtime_t::from (zlink_builder_t &builder,
                                                                const std::string &mesh_name)
{
    const auto found = builder._state->mesh_nodes.find (mesh_name);
    if (found == builder._state->mesh_nodes.end ()) {
        return {};
    }
    return std::make_shared<mesh_node_runtime_t> (found->second);
}

std::vector<std::shared_ptr<mesh_node_builder_state_t>>
mesh_node_runtime_t::registrations (zlink_builder_t &builder)
{
    std::vector<std::shared_ptr<mesh_node_builder_state_t>> registrations;
    registrations.reserve (builder._state->mesh_nodes.size ());
    for (const auto &[_, registration] : builder._state->mesh_nodes)
        registrations.push_back (registration);
    return registrations;
}

} // namespace zlink::framework::detail

namespace zlink::framework
{

mesh_peer_connections_t::mesh_peer_connections_t (
  std::shared_ptr<detail::mesh_node_builder_state_t> state) :
    _state (std::move (state))
{
}

void mesh_peer_connections_t::connect (std::string endpoint)
{
    if (endpoint.empty ()) {
        throw detail::configuration_error ("peer endpoint is required");
    }
    mesh_peer_connection_t connection{
      detail::next_connection_intent_id (), {}, std::move (endpoint)};
    std::function<void (const mesh_peer_connection_t &)> activate;
    _state->lane
      .run ([&] {
          _state->peer_connections.push_back (connection);
          activate = _state->runtime_peer_connect;
      })
      .get ();
    if (activate)
        activate (connection);
}

void mesh_peer_connections_t::connect (zlink::routing_id_t expected_routing_id,
                                       std::string endpoint)
{
    if (endpoint.empty ()) {
        throw detail::configuration_error ("peer endpoint is required");
    }
    mesh_peer_connection_t connection{detail::next_connection_intent_id (),
                                      std::move (expected_routing_id), std::move (endpoint)};
    std::function<void (const mesh_peer_connection_t &)> activate;
    _state->lane
      .run ([&] {
          _state->peer_connections.push_back (connection);
          activate = _state->runtime_peer_connect;
      })
      .get ();
    if (activate)
        activate (connection);
}

void mesh_peer_connections_t::disconnect (std::string endpoint)
{
    std::vector<mesh_peer_connection_t> removed;
    std::function<void (const mesh_peer_connection_t &)> deactivate;
    _state->lane
      .run ([&] {
          for (auto it = _state->peer_connections.begin ();
               it != _state->peer_connections.end ();) {
              if (it->endpoint != endpoint) {
                  ++it;
                  continue;
              }
              removed.push_back (*it);
              it = _state->peer_connections.erase (it);
          }
          deactivate = _state->runtime_peer_disconnect;
      })
      .get ();
    if (deactivate)
        for (const auto &connection : removed)
            deactivate (connection);
}

std::vector<mesh_peer_connection_t> mesh_peer_connections_t::list_connections () const
{
    return _state->lane.run ([&] { return _state->peer_connections; }).get ();
}

mesh_channel_builder_t::mesh_channel_builder_t (
  std::shared_ptr<detail::mesh_node_builder_state_t> state, std::string channel_name) :
    _state (std::move (state)), _channel_name (std::move (channel_name))
{
}

mesh_channel_client_builder_t mesh_channel_builder_t::client ()
{
    return _state->lane
      .run ([&] {
          auto &channel = _state->channels[_channel_name];
          if (channel.role_selected)
              throw detail::configuration_error ("RouteMesh channel role is already selected: "
                                                 + _channel_name);
          channel.role_selected = true;
          channel.server = false;
          return mesh_channel_client_builder_t{};
      })
      .get ();
}

mesh_channel_server_builder_t mesh_channel_builder_t::server ()
{
    _state->lane
      .run ([&] {
          auto &channel = _state->channels[_channel_name];
          if (channel.role_selected)
              throw detail::configuration_error ("RouteMesh channel role is already selected: "
                                                 + _channel_name);
          channel.role_selected = true;
          channel.server = true;
      })
      .get ();
    return mesh_channel_server_builder_t (_state, _channel_name);
}

mesh_channel_server_builder_t::mesh_channel_server_builder_t (
  std::shared_ptr<detail::mesh_node_builder_state_t> state, std::string channel_name) :
    _state (std::move (state)), _channel_name (std::move (channel_name))
{
}

mesh_channel_server_builder_t &mesh_channel_server_builder_t::set_weight (int weight)
{
    if (weight < 0 || weight > 10000) {
        throw detail::configuration_error ("ChannelName weight must be in range 0..10000");
    }
    _state->lane.run ([&] { _state->channels[_channel_name].weight = weight; }).get ();
    return *this;
}

mesh_channel_server_builder_t &
mesh_channel_server_builder_t::use_handler_group (std::string group_name)
{
    if (group_name.empty ()) {
        throw detail::configuration_error ("handler group name is required");
    }
    std::shared_ptr<detail::handler_group_options_state_t> handler_groups;
    _state->lane
      .run ([&] {
          _state->channels[_channel_name].handler_group = group_name;
          handler_groups = _state->handler_groups;
      })
      .get ();
    if (handler_groups) {
        handler_groups->add_mesh_channel (
          group_name, _channel_name,
          {detail::handler_group_kind_t::request, detail::handler_group_kind_t::send},
          "MeshNode channel");
    }
    return *this;
}

mesh_channel_server_builder_t &
mesh_channel_server_builder_t::add_handler_group (std::string group_name)
{
    return use_handler_group (std::move (group_name));
}

mesh_channel_server_builder_t &mesh_channel_server_builder_t::add_handler_registration (
  detail::mesh_handler_registration_t registration)
{
    detail::route_handler_descriptor_t descriptor{registration.request
                                                    ? runtime::messaging::message_kind_t::request
                                                    : runtime::messaging::message_kind_t::command,
                                                  registration.dispatch_name,
                                                  registration.packet_name,
                                                  registration.owner_type,
                                                  registration.message_type,
                                                  registration.reply_type};
    _state->lane
      .run ([&] {
          _state->handlers.add_handler (std::move (descriptor), std::move (registration.invoke),
                                        std::move (registration.bind_codecs));
      })
      .get ();
    return *this;
}

mesh_node_builder_t::mesh_node_builder_t (
  std::shared_ptr<detail::mesh_node_builder_state_t> state) :
    _state (std::move (state)), _peer_connections (_state)
{
}

mesh_channel_builder_t mesh_node_builder_t::channel_name (std::string channel_name)
{
    if (channel_name.empty ()) {
        throw detail::configuration_error ("ChannelName is required");
    }
    std::function<void (const std::string &)> observer;
    _state->lane
      .run ([&] {
          _state->channels.try_emplace (channel_name);
          observer = _state->channel_name_observer;
      })
      .get ();
    if (observer) {
        observer (channel_name);
    }
    return mesh_channel_builder_t (_state, std::move (channel_name));
}

mesh_channel_builder_t mesh_node_builder_t::channel (std::string channel_name)
{
    return this->channel_name (std::move (channel_name));
}

mesh_node_builder_t &mesh_node_builder_t::listen (std::string endpoint)
{
    if (endpoint.empty ()) {
        throw detail::configuration_error ("MeshNode listen endpoint is required");
    }
    _state->lane
      .run ([&] {
          _state->listen_port.reset ();
          _state->listen_endpoint = mesh_endpoint_notation::normalize_endpoint (endpoint);
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::listen (std::uint16_t port)
{
    _state->lane
      .run ([&] {
          _state->listen_port = port;
          _state->listen_endpoint = mesh_endpoint_notation::normalize_endpoint (
            "tcp://" + mesh_endpoint_notation::bracket_ipv6_host (_state->bind_host) + ":"
            + std::to_string (port));
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_bind_host (std::string host)
{
    if (host.empty ())
        throw detail::configuration_error ("MeshNode bind host is required");
    _state->lane
      .run ([&] {
          _state->bind_host_override = host;
          _state->bind_host = std::move (host);
          if (_state->listen_port) {
              _state->listen_endpoint = mesh_endpoint_notation::normalize_endpoint (
                "tcp://" + mesh_endpoint_notation::bracket_ipv6_host (_state->bind_host) + ":"
                + std::to_string (*_state->listen_port));
          }
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_advertise_host (std::string host)
{
    if (host.empty ())
        throw detail::configuration_error ("MeshNode advertise host is required");
    _state->lane
      .run ([&] {
          _state->advertise_host_override = host;
          _state->advertise_host = std::move (host);
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_routing_id (zlink::routing_id_t routing_id)
{
    _state->lane
      .run ([&] {
          if (_state->automatic_routing_id_prefix)
              throw detail::configuration_error ("MeshNode cannot configure both a fixed routing "
                                                 "id and an automatic routing id prefix");
          _state->routing_id = std::move (routing_id);
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_automatic_routing_id_prefix (std::string prefix)
{
    if (!detail::is_valid_automatic_routing_id_prefix (prefix))
        throw detail::configuration_error ("MeshNode automatic routing id prefix must contain "
                                           "1..64 ASCII letters, digits, '.', '_' or '-'");
    _state->lane
      .run ([&] {
          if (_state->routing_id || _state->automatic_routing_id_prefix)
              throw detail::configuration_error ("MeshNode cannot configure both a fixed routing "
                                                 "id and an automatic routing id prefix");
          _state->automatic_routing_id_prefix = std::move (prefix);
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_object_role (object_role_t role)
{
    _state->lane.run ([&] { _state->object_role = role; }).get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_placement_weight (int weight)
{
    if (weight < 0 || weight > 10000)
        throw detail::configuration_error ("placement weight must be in range 0..10000");
    _state->lane.run ([&] { _state->placement_weight = weight; }).get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_actor_limit (std::int32_t limit)
{
    if (limit < 0)
        throw detail::configuration_error ("Actor capacity limit must be non-negative");
    _state->lane.run ([&] { _state->actor_limit = limit; }).get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_spot_limit (std::int32_t limit)
{
    if (limit < 0)
        throw detail::configuration_error ("Spot capacity limit must be non-negative");
    _state->lane.run ([&] { _state->spot_limit = limit; }).get ();
    return *this;
}

mesh_node_builder_t &
mesh_node_builder_t::set_instance_spot_idle_timeout (std::chrono::milliseconds timeout)
{
    if (timeout < std::chrono::milliseconds::zero ())
        throw detail::configuration_error ("Instance Spot idle timeout must not be negative");
    _state->lane
      .run ([&] {
          _state->instance_spot_idle_timeout = timeout;
          _state->spot_state->lane
            .run ([&] { _state->spot_state->instance_spot_idle_timeout = timeout; })
            .get ();
      })
      .get ();
    return *this;
}

mesh_node_builder_t &mesh_node_builder_t::set_activation_concurrency (std::int32_t limit)
{
    if (limit <= 0)
        throw detail::configuration_error ("Activation concurrency limit must be positive");
    _state->spot_state->activation_admission->set_limit (limit);
    return *this;
}

mesh_node_socket_config_t &mesh_node_builder_t::configure_router_socket ()
{
    return _state->socket;
}

mesh_peer_connections_t &mesh_node_builder_t::peer_connections ()
{
    return _peer_connections;
}

mesh_node_builder_t &
mesh_node_builder_t::set_default_request_timeout (std::chrono::milliseconds timeout)
{
    if (timeout <= std::chrono::milliseconds::zero ()) {
        throw detail::configuration_error ("request timeout must be greater than zero");
    }
    _state->lane.run ([&] { _state->default_request_timeout = timeout; }).get ();
    return *this;
}

void mesh_node_builder_t::mark_node_direct_handler ()
{
    _state->lane.run ([&] { _state->has_node_direct_handler = true; }).get ();
}

spot_node_builder_t &mesh_node_builder_t::spot_builder ()
{
    return _state->spot_builder;
}

std::string mesh_node_builder_t::route_dispatch_name () const
{
    return _state->lane.run ([&] { return _state->mesh_name; }).get ();
}

} // namespace zlink::framework
