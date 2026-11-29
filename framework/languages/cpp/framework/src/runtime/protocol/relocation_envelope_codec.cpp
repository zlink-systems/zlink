/* SPDX-License-Identifier: Elastic-2.0 */

#include "runtime/protocol/relocation_envelope_codec.hpp"
#include "runtime/protocol/relocation_wire_object.hpp"

#include <service_wire_constants.hpp>

#include <algorithm>
#include <limits>
#include <set>
#include <tuple>
#include <utility>

namespace zlink::framework::runtime::protocol
{
namespace
{
namespace codec = generated::detail;

void check (codec::error_code error)
{
    if (error != codec::error_code::ok)
        throw service_wire_error_t ("Relocation envelope schema error "
                                    + std::to_string (static_cast<unsigned> (error)));
}

template <typename Value>
Value read (codec::reader_t &reader, codec::error_code (*decode) (codec::reader_t &, Value &))
{
    Value value;
    check (decode (reader, value));
    return value;
}

template <typename Vector, typename Value>
Vector read_unbounded_vector (codec::reader_t &reader,
                              codec::error_code (*decode) (codec::reader_t &, Value &),
                              codec::error_code (*validate) (const Vector &))
{
    const auto count = read (reader, codec::decode_value_u32).value;
    Vector values;
    // Grow from decoded entries so an unverified count cannot reserve memory.
    for (std::uint32_t index = 0; index < count; ++index)
        values.items.push_back (read (reader, decode));
    check (validate (values));
    return values;
}

void validate_saved_work_order (const relocation_envelope_t &envelope)
{
    const auto unordered =
      std::ranges::adjacent_find (envelope.saved_work, [] (const auto &left, const auto &right) {
          return std::tie (left.participant_id, left.order)
                 >= std::tie (right.participant_id, right.order);
      });
    if (unordered != envelope.saved_work.end ())
        throw service_wire_error_t ("Relocation saved work must be ordered and unique");
}

void validate_references (const relocation_envelope_t &envelope)
{
    const auto has_participant = [&] (std::uint64_t id) {
        return std::ranges::binary_search (
          envelope.application_states, id, {},
          &relocation_envelope_application_state_t::participant_id);
    };
    std::set<std::pair<std::uint64_t, std::string_view>> timers;
    for (const auto &registration : envelope.timer_registrations) {
        if (!has_participant (registration.participant_id))
            throw service_wire_error_t ("Relocation timer refers to an unknown participant");
        timers.emplace (registration.participant_id, registration.name);
    }
    for (const auto &tick : envelope.pending_timer_ticks)
        if (!timers.contains ({tick.participant_id, tick.timer_name}))
            throw service_wire_error_t ("Relocation tick refers to an unknown timer");
    for (const auto &work : envelope.saved_work)
        if (!has_participant (work.participant_id))
            throw service_wire_error_t ("Relocation saved work refers to an unknown participant");
}

} // namespace

std::vector<std::uint8_t> encode_relocation_envelope (const relocation_envelope_t &envelope)
{
    if (envelope.application_states.empty ())
        throw service_wire_error_t ("Relocation envelope requires participant state");
    codec::writer_t out;
    check (codec::encode_value_relocation_id (
      out, {{envelope.relocation.high}, {envelope.relocation.low}}));
    check (codec::encode_value_relocation_object_identity (
      out,
      relocation_wire_object::to_generated<codec::relocation_object_identity_t> (envelope.object)));
    check (codec::encode_value_application_version (out, {envelope.application_version}));

    codec::relocation_participant_application_state_vector_t states;
    states.items.reserve (envelope.application_states.size ());
    for (const auto &state : envelope.application_states) {
        codec::relocation_application_state_t application;
        if (state.has_state) {
            application.hasState = codec::bool8_t::true_;
            application.tag = codec::relocation_application_state_t::tag_t::case_1;
            application.value = codec::relocation_application_state_t::case_1_t{{state.state}};
        } else if (!state.state.empty ()) {
            throw service_wire_error_t ("Relocation application state flag forbids payload");
        }
        states.items.push_back ({{state.participant_id}, std::move (application)});
    }
    check (codec::encode_value_relocation_participant_application_state_vector (out, states));

    validate_saved_work_order (envelope);
    if (envelope.saved_work.size () > std::numeric_limits<std::uint32_t>::max ())
        throw service_wire_error_t ("Relocation saved work count exceeds u32");
    check (
      codec::encode_value_u32 (out, {static_cast<std::uint32_t> (envelope.saved_work.size ())}));
    for (const auto &work : envelope.saved_work) {
        check (codec::encode_value_nonzero_u64 (out, {work.participant_id}));
        check (codec::encode_value_nonzero_u64 (out, {work.order}));
        const auto record = encode_frozen_record (work.record);
        out.data.insert (out.data.end (), record.begin (), record.end ());
    }

    codec::relocation_timer_registration_vector_t registrations;
    for (const auto &timer : envelope.timer_registrations)
        registrations.items.push_back (
          {{timer.participant_id},
           {timer.name},
           {timer.handler_type},
           {timer.period_milliseconds},
           static_cast<codec::timer_overrun_policy_kind_t> (timer.overrun_policy),
           {timer.max_catch_up_ticks},
           timer.stop_on_unhandled_exception ? codec::bool8_t::true_ : codec::bool8_t::false_,
           {timer.last_completed_delivery_index},
           {timer.last_completed_scheduled_index},
           {timer.next_scheduled_at_unix_milliseconds}});
    check (codec::encode_value_relocation_timer_registration_vector (out, registrations));

    codec::relocation_pending_timer_tick_vector_t ticks;
    for (const auto &tick : envelope.pending_timer_ticks)
        ticks.items.push_back ({{tick.participant_id},
                                {tick.order},
                                {tick.timer_name},
                                {tick.delivery_index},
                                {tick.scheduled_index},
                                {tick.scheduled_at_unix_milliseconds},
                                {tick.skipped_ticks}});
    check (codec::encode_value_relocation_pending_timer_tick_vector (out, ticks));

    codec::relocation_session_binding_vector_t bindings;
    for (const auto &binding : envelope.session_bindings)
        bindings.items.push_back ({{binding.participant_id},
                                   {binding.session_owner_node_rid},
                                   {binding.session_owner_node_generation},
                                   {binding.session_owner_id},
                                   {binding.session_owner_lease_generation},
                                   {binding.session_rid},
                                   {binding.binding_generation}});
    check (codec::encode_value_relocation_session_binding_vector (out, bindings));
    if (out.data.size () > relocationLogicalBytes)
        throw service_wire_error_t ("Relocation envelope exceeds logical length limit");
    return std::move (out.data);
}

relocation_envelope_t decode_relocation_envelope (std::span<const std::uint8_t> bytes)
{
    if (bytes.size () > relocationLogicalBytes)
        throw service_wire_error_t ("Relocation envelope exceeds logical length limit");

    codec::reader_t in{bytes};
    relocation_envelope_t result;
    const auto relocation = read (in, codec::decode_value_relocation_id);
    result.relocation = {relocation.high.value, relocation.low.value};
    result.object = relocation_wire_object::from_generated (
      read (in, codec::decode_value_relocation_object_identity));
    result.application_version = read (in, codec::decode_value_application_version).value;

    auto states = read (in, codec::decode_value_relocation_participant_application_state_vector);
    if (states.items.empty ())
        throw service_wire_error_t ("Relocation envelope requires participant state");
    result.application_states.reserve (states.items.size ());
    for (auto &state : states.items) {
        const auto payload = std::get_if<codec::relocation_application_state_t::case_1_t> (
          &state.applicationState.value);
        result.application_states.push_back (
          {state.participantId.value, payload != nullptr,
           payload ? std::move (payload->payload.value) : std::vector<std::uint8_t>{}});
    }

    const auto work_count = read (in, codec::decode_value_u32).value;
    for (std::uint32_t index = 0; index < work_count; ++index) {
        const auto participant = read (in, codec::decode_value_nonzero_u64).value;
        const auto order = read (in, codec::decode_value_nonzero_u64).value;
        std::size_t consumed = 0;
        auto record = decode_frozen_record_prefix (bytes.subspan (in.position ()), consumed);
        in.offset += consumed;
        result.saved_work.push_back ({participant, order, std::move (record)});
    }
    validate_saved_work_order (result);

    auto registrations =
      read_unbounded_vector (in, codec::decode_value_relocation_timer_registration,
                             codec::validate_constraints_relocation_timer_registration_vector);
    result.timer_registrations.reserve (registrations.items.size ());
    for (auto &timer : registrations.items)
        result.timer_registrations.push_back (
          {timer.participantId.value, std::move (timer.name.value),
           std::move (timer.handlerType.value), timer.periodMilliseconds.value,
           static_cast<std::uint8_t> (timer.overrunPolicy), timer.maxCatchUpTicks.value,
           timer.stopOnUnhandledException == codec::bool8_t::true_,
           timer.lastCompletedDeliveryIndex.value, timer.lastCompletedScheduledIndex.value,
           timer.nextScheduledAtUnixMilliseconds.value});

    auto ticks =
      read_unbounded_vector (in, codec::decode_value_relocation_pending_timer_tick,
                             codec::validate_constraints_relocation_pending_timer_tick_vector);
    result.pending_timer_ticks.reserve (ticks.items.size ());
    for (auto &tick : ticks.items)
        result.pending_timer_ticks.push_back (
          {tick.participantId.value, tick.order.value, std::move (tick.timerName.value),
           tick.deliveryIndex.value, tick.scheduledIndex.value,
           tick.scheduledAtUnixMilliseconds.value, tick.skippedTicks.value});

    auto bindings = read (in, codec::decode_value_relocation_session_binding_vector);
    result.session_bindings.reserve (bindings.items.size ());
    for (auto &binding : bindings.items)
        result.session_bindings.push_back (
          {binding.participantId.value, std::move (binding.sessionOwnerNodeRid.value),
           binding.sessionOwnerNodeGeneration.value, std::move (binding.sessionOwnerId.value),
           binding.sessionOwnerLeaseGeneration.value, std::move (binding.sessionRid.value),
           binding.bindingGeneration.value});

    if (!in.empty ())
        throw service_wire_error_t ("Relocation envelope has trailing bytes");
    validate_references (result);
    return result;
}

} // namespace zlink::framework::runtime::protocol
