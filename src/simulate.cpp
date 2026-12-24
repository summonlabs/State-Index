// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include "simulate.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "stateindex/stateindex.hpp"

namespace stateindex {

namespace {

// Two nodes that do not exist: every location here is labelled SYNTHETIC.
struct Site {
    StateIndexEngine index;
    WorkerBootId boot{1};
    Site() { index.register_worker(WorkerId(1), boot); }

    MutationEnvelope envelope() const {
        MutationEnvelope e;
        e.coordinator_epoch = index.epoch();
        e.worker_boot = boot;
        return e;
    }
    static StateLocation at(std::uint64_t placement, std::uint64_t node, MemoryDomain domain, double latency_ms,
                            Health health = Health::HEALTHY, Freshness freshness = Freshness::CURRENT) {
        StateLocation l;
        l.placement_id = PlacementId(placement);
        l.replica_id = ReplicaId(placement);
        l.node_id = NodeId(node);
        if (domain == MemoryDomain::CUDA_DEVICE) l.device_id = DeviceId(1);
        l.domain = domain;
        l.backend = StorageBackend::SYNTHETIC;
        l.tier = StorageTier::SYNTHETIC;
        l.location_generation = LocationGeneration(1);
        l.access_class = node == 1 ? AccessClass::LOCAL : AccessClass::REMOTE;
        l.health = health;
        l.freshness = freshness;
        l.provenance = Evidence::SYNTHETIC;
        l.retrieval.expected_latency_ms = latency_ms;
        l.retrieval.local_access_cost = latency_ms;
        l.retrieval.evidence = Evidence::SYNTHETIC;
        return l;
    }
    static CompatibilityRef compat(CompatibilityOutcome outcome, std::uint64_t gen = 1, Freshness f = Freshness::CURRENT) {
        CompatibilityRef c;
        c.id = CompatibilityId(1);
        c.generation = CompatibilityGeneration(gen);
        c.outcome = outcome;
        c.freshness = f;
        c.provenance = Evidence::SYNTHETIC;
        return c;
    }
    static StateRecord record(std::uint64_t state, std::uint64_t gen, std::vector<StateLocation> locations) {
        StateRecord r;
        r.record_id = StateRecordId((state << 32) | gen);
        r.state_id = StateId(state);
        r.state_generation = StateGeneration(gen);
        r.kind = StateKind::KV_STATE;
        r.lifecycle = Lifecycle::AVAILABLE;
        r.freshness = Freshness::CURRENT;
        r.health = Health::HEALTHY;
        r.locations = std::move(locations);
        return r;
    }
    bool add(const StateRecord& r) { return index.register_state(r, envelope()).verdict == MutationVerdict::ACCEPTED; }
    QueryResult ask(std::uint64_t state) {
        QueryDescriptor q;
        q.state_id = StateId(state);
        return index.query(q);
    }
    static bool chose(const QueryResult& r, std::uint64_t placement) {
        return r.found() && r.selected_placement == PlacementId(placement) && r.source == "SYNTHETIC";
    }
};

using D = MemoryDomain;

bool gpu_and_host() {
    Site s;
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.locality_preference = {D::CUDA_DEVICE, D::HOST_MEMORY};
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1), Site::at(2, 1, D::CUDA_DEVICE, 1)})) &&
           Site::chose(s.index.query(q), 2);
}
bool local_and_remote_tier() {
    Site s;
    return s.add(Site::record(1, 1, {Site::at(1, 2, D::SYNTHETIC_REMOTE, 50), Site::at(2, 1, D::HOST_MEMORY, 1)})) &&
           Site::chose(s.ask(1), 2);
}
bool replicas_on_two_nodes() {
    Site s;
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.min_replica_count = 2;
    const bool added = s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1), Site::at(2, 2, D::HOST_MEMORY, 5)}));
    const bool both = s.index.query(q).found();
    q.min_replica_count = 3;
    return added && both && !s.index.query(q).found();
}
bool stale_replica() {
    Site s;
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1, Health::HEALTHY, Freshness::STALE),
                                     Site::at(2, 2, D::HOST_MEMORY, 5)})) && Site::chose(s.ask(1), 2);
}
bool degraded_replica() {
    Site s;
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1, Health::DEGRADED), Site::at(2, 1, D::HOST_MEMORY, 1)})) &&
           Site::chose(s.ask(1), 2);
}
QueryOutcome ask_compatible(CompatibilityOutcome outcome, CompatibilityRequirement need, Freshness f = Freshness::CURRENT) {
    Site s;
    StateRecord r = Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)});
    r.compatibility = Site::compat(outcome, 1, f);
    if (!s.add(r)) return QueryOutcome::UNKNOWN;
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.compatibility = need;
    return s.index.query(q).outcome;
}
bool incompatible_candidate() {
    return ask_compatible(CompatibilityOutcome::INCOMPATIBLE, CompatibilityRequirement::COMPATIBLE) == QueryOutcome::INCOMPATIBLE_ONLY;
}
bool adaptation_candidate() {
    return ask_compatible(CompatibilityOutcome::COMPATIBLE_WITH_ADAPTATION, CompatibilityRequirement::COMPATIBLE) == QueryOutcome::INCOMPATIBLE_ONLY &&
           ask_compatible(CompatibilityOutcome::COMPATIBLE_WITH_ADAPTATION, CompatibilityRequirement::COMPATIBLE_WITH_ADAPTATION) == QueryOutcome::FOUND_COMPATIBLE;
}
// An exact candidate on node 2 and a compatible one on node 1.
StateId far_or_near(CompatibilityRequirement need) {
    Site s;
    StateRecord far = Site::record(1, 1, {Site::at(1, 2, D::HOST_MEMORY, 40)});
    far.compatibility = Site::compat(CompatibilityOutcome::EXACT);
    StateRecord near = Site::record(2, 1, {Site::at(2, 1, D::HOST_MEMORY, 1)});
    near.compatibility = Site::compat(CompatibilityOutcome::COMPATIBLE);
    if (!s.add(far) || !s.add(near)) return StateId();
    QueryDescriptor q;
    q.kind = StateKind::KV_STATE;
    q.compatibility = need;
    return s.index.query(q).selected_state_id.value_or(StateId());
}
bool exact_farther_away() { return far_or_near(CompatibilityRequirement::EXACT) == StateId(1); }
bool compatible_local() { return far_or_near(CompatibilityRequirement::COMPATIBLE) == StateId(2); }
bool large_and_small() {
    Site s;
    StateLocation large = Site::at(1, 1, D::HOST_MEMORY, 1), small = Site::at(2, 1, D::HOST_MEMORY, 1);
    large.retrieval.transfer_bytes = 1e9;
    small.retrieval.transfer_bytes = 1e3;
    QueryDescriptor q;
    q.kind = StateKind::KV_STATE;
    return s.add(Site::record(1, 1, {large})) && s.add(Site::record(2, 1, {small})) &&
           s.index.query(q).selected_state_id == StateId(2);
}
bool backend_rollover() {
    Site s;
    StateLocation moved = Site::at(1, 2, D::HOST_MEMORY, 1);
    moved.location_generation = LocationGeneration(2);
    const StateLocation old = Site::at(1, 1, D::HOST_MEMORY, 1);
    const auto put = [&](const StateLocation& l) { return s.index.add_location(StateId(1), l, s.envelope()).verdict == MutationVerdict::ACCEPTED; };
    return s.add(Site::record(1, 1, {old})) && put(moved) && !put(old) &&
           s.index.locations_of(StateId(1)).at(0).node_id == NodeId(2);
}
bool node_restart() {
    Site s;
    if (!s.add(Site::record(1, 5, {Site::at(1, 1, D::HOST_MEMORY, 1)}))) return false;
    const MutationEnvelope before = s.envelope();
    s.boot = WorkerBootId(2);
    s.index.register_worker(WorkerId(1), s.boot);
    const bool old_refused = s.index.register_state(Site::record(1, 6, {}), before).verdict == MutationVerdict::REJECTED_STALE_BOOT;
    return old_refused && s.add(Site::record(1, 1, {Site::at(2, 1, D::HOST_MEMORY, 1)})) &&
           s.ask(1).selected_generation == StateGeneration(1);
}
bool dependency_invalidation() {
    Site s;
    StateRecord user = Site::record(2, 1, {Site::at(2, 1, D::HOST_MEMORY, 1)});
    DependencyRef d;
    d.target_state = StateId(1);
    d.required_generation = StateGeneration(1);
    user.dependencies = {d};
    if (!s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)})) || !s.add(user) || !s.ask(2).found()) return false;
    InvalidationRecord inv;
    inv.state_id = StateId(1);
    inv.bound_generation = StateGeneration(1);
    inv.evidence = Evidence::SYNTHETIC;
    return s.index.invalidate(inv, s.envelope()).verdict == MutationVerdict::ACCEPTED && !s.ask(2).found();
}
bool compatibility_rollover() {
    Site s;
    StateRecord first = Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)});
    first.compatibility = Site::compat(CompatibilityOutcome::EXACT, 1);
    StateRecord second = Site::record(1, 2, {Site::at(2, 1, D::HOST_MEMORY, 1)});
    second.compatibility = Site::compat(CompatibilityOutcome::INCOMPATIBLE, 2);
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.compatibility = CompatibilityRequirement::EXACT;
    return s.add(first) && s.index.query(q).found() && s.add(second) &&
           s.index.query(q).outcome == QueryOutcome::INCOMPATIBLE_ONLY;
}
bool provenance_rollover() {
    Site s;
    StateLocation next = Site::at(1, 1, D::HOST_MEMORY, 1);
    next.location_generation = LocationGeneration(2);
    MutationEnvelope e = s.envelope();
    e.provenance_generation = ProvenanceGeneration(7);
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)})) &&
           s.index.add_location(StateId(1), next, e).verdict == MutationVerdict::ACCEPTED &&
           s.index.locations_of(StateId(1)).at(0).provenance_generation == ProvenanceGeneration(7);
}
bool tombstone_holds() {
    Site s;
    TombstoneRecord t;
    t.state_id = StateId(1);
    t.floor_generation = StateGeneration(3);
    t.evidence = Evidence::SYNTHETIC;
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)})) &&
           s.index.tombstone(t, s.envelope()).verdict == MutationVerdict::ACCEPTED &&
           !s.add(Site::record(1, 3, {Site::at(2, 1, D::HOST_MEMORY, 1)})) && !s.ask(1).found() &&
           s.add(Site::record(1, 4, {Site::at(3, 1, D::HOST_MEMORY, 1)}));
}
bool historical_query() {
    Site s;
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.historical_only = true;
    q.generation_rule = GenerationRule::EXACT;
    q.exact_generation = StateGeneration(1);
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1)})) &&
           s.add(Site::record(1, 2, {Site::at(2, 1, D::HOST_MEMORY, 1)})) &&
           s.index.query(q).selected_generation == StateGeneration(1) && s.ask(1).selected_generation == StateGeneration(2);
}
bool deterministic_tie() {
    Site s;
    QueryDescriptor q;
    q.kind = StateKind::KV_STATE;
    for (const std::uint64_t state : {3, 1, 2})
        if (!s.add(Site::record(state, 1, {Site::at(state, 1, D::HOST_MEMORY, 1)}))) return false;
    const QueryResult r = s.index.query(q);
    return r.outcome == QueryOutcome::FOUND_MULTIPLE && r.selected_state_id == StateId(1);
}
bool unknown_freshness() {
    Site s;
    QueryDescriptor q;
    q.state_id = StateId(1);
    q.required_freshness = Freshness::CURRENT;
    return s.add(Site::record(1, 1, {Site::at(1, 1, D::HOST_MEMORY, 1, Health::HEALTHY, Freshness::UNKNOWN)})) &&
           s.ask(1).freshness == Freshness::UNKNOWN && !s.index.query(q).found();
}
bool unknown_compatibility() {
    return ask_compatible(CompatibilityOutcome::UNKNOWN, CompatibilityRequirement::COMPATIBLE) == QueryOutcome::INSUFFICIENT_EVIDENCE &&
           ask_compatible(CompatibilityOutcome::EXACT, CompatibilityRequirement::EXACT, Freshness::STALE) == QueryOutcome::INSUFFICIENT_EVIDENCE;
}

}  // namespace

int simulate_distributed(std::ostream& out) {
    const std::vector<std::pair<const char*, bool (*)()>> scenarios = {
        {"same state on GPU + host", gpu_and_host},
        {"same state on local + remote tier", local_and_remote_tier},
        {"two nodes with replicas", replicas_on_two_nodes},
        {"stale replica", stale_replica},
        {"degraded replica", degraded_replica},
        {"incompatible candidate", incompatible_candidate},
        {"compatible-with-adaptation candidate", adaptation_candidate},
        {"exact candidate farther away", exact_farther_away},
        {"compatible candidate local", compatible_local},
        {"large object vs small object retrieval cost", large_and_small},
        {"backend generation rollover", backend_rollover},
        {"node restart", node_restart},
        {"dependency invalidation", dependency_invalidation},
        {"compatibility generation rollover", compatibility_rollover},
        {"provenance generation rollover", provenance_rollover},
        {"tombstone prevents stale resurrection", tombstone_holds},
        {"historical query", historical_query},
        {"multiple equal candidates deterministic tie-break", deterministic_tie},
        {"unknown freshness", unknown_freshness},
        {"unknown compatibility", unknown_compatibility},
    };
    int failed = 0;
    for (const auto& [name, run] : scenarios) {
        const bool ok = run();
        failed += ok ? 0 : 1;
        out << "  scenario: " << name << ": " << (ok ? "ok" : "FAILED") << " provenance=SYNTHETIC\n";
    }
    out << scenarios.size() << " scenarios, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace stateindex
