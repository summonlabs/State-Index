// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
// Regression tests: a restarted worker's superseded boot stops being live, and
// secondary indexes drop the keys a record no longer has.
#include <algorithm>

#include "scenarios.hpp"
#include "test_util.hpp"

using namespace stateindex;
using namespace siscenario;

namespace {

bool has(const std::vector<StateRecordId>& ids, StateRecordId id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

// A worker that registers a new boot supersedes its previous incarnation: the
// old boot can no longer publish, add locations, invalidate or tombstone.
void superseded_boot_not_live() {
    StateIndexEngine eng(CoordinatorEpoch(1));
    const WorkerBootId old_boot(7001), new_boot(7002);
    eng.register_worker(WorkerId(1), old_boot);
    eng.register_worker(WorkerId(1), new_boot);   // the worker restarted
    CHECK(!eng.authority().is_live(old_boot));
    CHECK(eng.authority().is_live(new_boot));

    const StateId s(901);
    RecordOpts o; o.locations = {LocationSpec{MemoryDomain::HOST_MEMORY, NodeId(1), DeviceId(0)}};
    const auto stale = eng.register_state(make_record(s, StateGeneration(5), o), env(CoordinatorEpoch(1), old_boot));
    CHECK(stale.verdict == MutationVerdict::REJECTED_STALE_BOOT);
    const auto fresh = eng.register_state(make_record(s, StateGeneration(1), o), env(CoordinatorEpoch(1), new_boot));
    CHECK(fresh.verdict == MutationVerdict::ACCEPTED);
    InvalidationRecord inv;
    inv.invalidation_id = InvalidationId(1);
    inv.state_id = s;
    inv.bound_generation = StateGeneration(1);
    CHECK(eng.invalidate(inv, env(CoordinatorEpoch(1), old_boot)).verdict == MutationVerdict::REJECTED_STALE_BOOT);
    CHECK(eng.get_record(record_id_of(s, StateGeneration(1))).has_value());
}

// Superseded, invalidated and tombstoned records leave the AVAILABLE lifecycle
// index, and a removed location leaves the node and domain indexes.
void indexes_follow_record_changes() {
    StateIndexEngine eng(CoordinatorEpoch(1));
    const WorkerBootId boot(8001);
    eng.register_worker(WorkerId(2), boot);
    const StateId s(902);
    RecordOpts o; o.locations = {LocationSpec{MemoryDomain::HOST_MEMORY, NodeId(1), DeviceId(0)}};
    const auto r1 = make_record(s, StateGeneration(1), o);
    const auto r2 = make_record(s, StateGeneration(2), o);
    CHECK(eng.register_state(r1, env(CoordinatorEpoch(1), boot)).verdict == MutationVerdict::ACCEPTED);
    CHECK(eng.register_state(r2, env(CoordinatorEpoch(1), boot)).verdict == MutationVerdict::ACCEPTED);
    CHECK(!has(eng.indexes().by_lifecycle(Lifecycle::AVAILABLE), r1.record_id));   // superseded
    CHECK(has(eng.indexes().by_lifecycle(Lifecycle::SUPERSEDED), r1.record_id));
    CHECK(has(eng.indexes().by_lifecycle(Lifecycle::AVAILABLE), r2.record_id));

    // A location added on node 9 and removed again leaves node 9's index.
    LocationSpec n9{MemoryDomain::LOCAL_FILESYSTEM, NodeId(9), DeviceId(0)};
    const PlacementId p9(55001);
    MutationEnvelope e = env(CoordinatorEpoch(1), boot);
    CHECK(eng.add_location(s, make_location(n9, p9, LocationGeneration(1)), e).verdict == MutationVerdict::ACCEPTED);
    CHECK(has(eng.indexes().by_node(NodeId(9)), r2.record_id));
    CHECK(eng.remove_location(s, p9, e).verdict == MutationVerdict::ACCEPTED);
    CHECK(!has(eng.indexes().by_node(NodeId(9)), r2.record_id));
    CHECK(!has(eng.indexes().by_domain(MemoryDomain::LOCAL_FILESYSTEM), r2.record_id));

    // Invalidation through generation 2 leaves r2 out of AVAILABLE.
    InvalidationRecord inv;
    inv.invalidation_id = InvalidationId(2);
    inv.state_id = s;
    inv.bound_generation = StateGeneration(2);
    CHECK(eng.invalidate(inv, env(CoordinatorEpoch(1), boot)).verdict == MutationVerdict::ACCEPTED);
    CHECK(!has(eng.indexes().by_lifecycle(Lifecycle::AVAILABLE), r2.record_id));
    CHECK(has(eng.indexes().by_lifecycle(Lifecycle::INVALIDATED), r2.record_id));

    // A tombstoned record leaves the lifecycle index it had.
    const StateId t(903);
    const auto r3 = make_record(t, StateGeneration(1), o);
    CHECK(eng.register_state(r3, env(CoordinatorEpoch(1), boot)).verdict == MutationVerdict::ACCEPTED);
    TombstoneRecord tomb;
    tomb.state_id = t;
    tomb.floor_generation = StateGeneration(1);
    CHECK(eng.tombstone(tomb, env(CoordinatorEpoch(1), boot)).verdict == MutationVerdict::ACCEPTED);
    CHECK(!has(eng.indexes().by_lifecycle(Lifecycle::AVAILABLE), r3.record_id));
    CHECK(has(eng.indexes().by_lifecycle(Lifecycle::TOMBSTONED), r3.record_id));
    CHECK(eng.index_verification().empty());
}

}  // namespace

int main() {
    int failures = 0;
    failures += sittest::run("superseded_boot_not_live", superseded_boot_not_live);
    failures += sittest::run("indexes_follow_record_changes", indexes_follow_record_changes);
    return failures == 0 ? 0 : 1;
}
