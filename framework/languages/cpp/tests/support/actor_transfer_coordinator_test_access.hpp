/* SPDX-License-Identifier: Elastic-2.0 */
#pragma once

#include "runtime/spots/actor_transfer_coordinator.hpp"

namespace zlink::framework::detail
{
struct actor_transfer_coordinator_test_access_t
{
    static runtime::state_lane_t &lane (actor_transfer_coordinator_t &owner) { return owner._lane; }
};
} // namespace zlink::framework::detail
