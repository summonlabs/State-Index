// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include "stateindex/engine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <unordered_set>

#include "stateindex/digest.hpp"
#include "stateindex/limits.hpp"
#include "stateindex/bytebuf.hpp"
#include "persist_file.hpp"
namespace stateindex {

namespace {
constexpr std::uint32_t kPersistMagic = 0x53494944u;  // "SIID"
// Version 2 adds the removed placements and the policy; version 1 still loads.
constexpr std::uint16_t kPersistVersion = 2;
constexpr std::uint64_t kBoundedRecord = kMaxRecordCount;
double inv(double x) { return 1.0 / (x + 1.0); }

bool reusable(Lifecycle l);
// Availability follows the usable locations: the last one going takes it away,
// the first one coming gives it.
void follow_locations(StateRecord& rec, bool was_usable, bool demanded) {
    if (!demanded) return;
    const bool usable = rec.has_usable_location();
    if (was_usable == usable) return;
    const Lifecycle next = usable ? Lifecycle::AVAILABLE : Lifecycle::DEGRADED;
    if (reusable(rec.lifecycle) && can_transition(rec.lifecycle, next)) rec.lifecycle = next;
}

bool reusable(Lifecycle l) {
    return l == Lifecycle::DISCOVERED || l == Lifecycle::AVAILABLE || l == Lifecycle::DEGRADED;
}
}  // namespace

const std::vector<RankingFactor>& StateIndexEngine::factor_order() {
    static const std::vector<RankingFactor> order = {
        RankingFactor::EXACT_IDENTITY_MATCH,
        RankingFactor::LOCALITY,
        RankingFactor::COMPATIBILITY_QUALITY,
        RankingFactor::HEALTH,
        RankingFactor::FRESHNESS,
        RankingFactor::GENERATION_RECENCY,
        RankingFactor::RETRIEVAL_LATENCY,
        RankingFactor::TRANSFER_BYTES,
        RankingFactor::RETRIEVAL_BANDWIDTH,
        RankingFactor::RESTORE_COST,
        RankingFactor::REUSE_COST,
        RankingFactor::REPLICA_COUNT,
        RankingFactor::POLICY_PREFERENCE,
        RankingFactor::ADAPTATION_COST,
    };
    return order;
}

StateIndexEngine::StateIndexEngine(CoordinatorEpoch epoch) : authority_(epoch) {}

bool StateIndexEngine::register_worker(WorkerId w, WorkerBootId b) {
    std::lock_guard<std::mutex> lk(mtx_);
    const auto previous = authority_.current_boot_of(w);
    if (!authority_.register_worker(w, b)) {
        ++accounting_.stale_mutation_rejections;
        return false;
    }
    if (previous.has_value() && *previous != b) ++accounting_.worker_restarts;
    return true;
}
void StateIndexEngine::unregister_worker(WorkerBootId b) {
    std::lock_guard<std::mutex> lk(mtx_);
    authority_.unregister_worker(b);
}
void StateIndexEngine::advance_epoch() {
    std::lock_guard<std::mutex> lk(mtx_);
    authority_.advance_epoch();
}

std::optional<StateRecord> StateIndexEngine::get_record(StateRecordId id) const {
    auto it = records_.find(id);
    if (it == records_.end()) return std::nullopt;
    return it->second;
}

std::vector<StateRecord> StateIndexEngine::canonical_records() const {
    std::vector<StateRecord> out;
    out.reserve(records_.size());
    for (const auto& [id, rec] : records_) { (void)id; out.push_back(rec); }
    std::sort(out.begin(), out.end(),
              [](const StateRecord& a, const StateRecord& b) { return a.record_id < b.record_id; });
    return out;
}

std::optional<StateRecord> StateIndexEngine::find_state(const StateId& state) const {
    auto it = current_.find(state);
    if (it == current_.end()) return std::nullopt;
    return get_record(it->second);
}

bool StateIndexEngine::is_tombstoned(const StateId& state, const StateGeneration& gen) const {
    auto it = tombstones_.find(state);
    if (it == tombstones_.end()) return false;
    return it->second.covers(gen);
}

bool StateIndexEngine::dep_satisfied(const StateRecord& rec) const {
    for (const auto& dep : rec.dependencies) {
        if (!dep.required) continue;
        auto target = find_state(dep.target_state);
        if (!target.has_value()) return false;
        if (target->state_generation < dep.required_generation) return false;
        if (!reusable(target->lifecycle) || target->freshness == Freshness::STALE) return false;
    }
    return true;
}

std::vector<StateRecord> StateIndexEngine::history_of(const StateId& state) const {
    std::vector<StateRecord> out;
    auto it = history_.find(state);
    if (it == history_.end()) return out;
    for (auto rid : it->second) {
        auto r = get_record(rid);
        if (r.has_value()) out.push_back(*r);
    }
    std::sort(out.begin(), out.end(),
              [](const StateRecord& a, const StateRecord& b) { return a.state_generation > b.state_generation; });
    return out;
}

std::vector<StateLocation> StateIndexEngine::locations_of(const StateId& state) const {
    auto rec = find_state(state);
    if (!rec.has_value()) return {};
    return rec->locations;
}

std::vector<std::string> StateIndexEngine::dependencies_of(const StateId& state) const {
    auto rec = find_state(state);
    std::vector<std::string> out;
    if (!rec.has_value()) return out;
    for (const auto& d : rec->dependencies)
        out.push_back("dep:" + to_string(d.target_state) + " gen=" + to_string(d.required_generation) +
                      (d.required ? " required" : " optional"));
    return out;
}

// ---- Bookkeeping shared by all mutations ----

MutationVerdictDetail StateIndexEngine::refuse(MutationVerdict verdict, std::string reason) {
    if (verdict == MutationVerdict::REJECTED_DUPLICATE) ++accounting_.duplicate_mutation_rejections;
    else ++accounting_.stale_mutation_rejections;
    return {verdict, std::move(reason)};
}

void StateIndexEngine::count_record(const StateRecord& rec, bool add) {
    const auto change = [add](std::uint64_t& counter, const char* name) {
        if (add) ++counter;
        else Accounting::dec(counter, name);
    };
    for (std::size_t i = 0; i < rec.dependencies.size(); ++i) change(accounting_.dependencies, "dependencies");
    for (const auto& loc : rec.locations) {
        change(accounting_.locations, "locations");
        change(accounting_.replicas, "replicas");
        if (loc.domain == MemoryDomain::CUDA_DEVICE) change(accounting_.cuda_locations, "cuda_locations");
        if (loc.domain == MemoryDomain::HOST_MEMORY || loc.domain == MemoryDomain::HOST_PINNED)
            change(accounting_.host_locations, "host_locations");
        if (loc.domain == MemoryDomain::LOCAL_FILESYSTEM || loc.domain == MemoryDomain::LOCAL_NVME_CLASS ||
            loc.domain == MemoryDomain::SHARED_FILESYSTEM_CLASS || loc.domain == MemoryDomain::OBJECT_STORAGE_CLASS)
            change(accounting_.storage_locations, "storage_locations");
    }
}

void StateIndexEngine::refresh_counts() {
    accounting_.logical_states = history_.size();
    accounting_.current_states = current_.size();
    accounting_.historical_records = records_.size() - current_.size();
}

// Stores a new or changed record and keeps digest, indexes and accounting with it.
void StateIndexEngine::put_record(StateRecord rec) {
    rec.semantic_digest = rec.compute_semantic_digest();
    const auto it = records_.find(rec.record_id);
    if (it != records_.end()) {
        indexes_.remove(it->second);
        count_record(it->second, false);
    } else {
        history_[rec.state_id].push_back(rec.record_id);
    }
    indexes_.insert(rec);
    count_record(rec, true);
    const StateRecordId id = rec.record_id;
    records_[id] = std::move(rec);
}

// Why a location cannot be stored for this state; empty when it can.
std::string StateIndexEngine::location_problem(const StateId& state, const StateLocation& loc) const {
    if (!loc.placement_id) return "location without a placement id";
    if (!loc.location_generation.is_set()) return "location without a generation";
    if (!loc.retrieval.well_formed()) return "retrieval estimate is not a finite amount";
    const auto owner = indexes_.location_owner(loc.placement_id);
    if (owner.has_value()) {
        const auto rec = get_record(*owner);
        if (rec.has_value() && rec->state_id != state && !rec->is_historical)
            return "placement " + to_string(loc.placement_id) + " belongs to state " + to_string(rec->state_id);
    }
    return "";
}

// The accepted record takes over: it has a higher generation, or the current one
// belongs to an incarnation that is gone and does not fence a fresh one.
void StateIndexEngine::set_current(const StateRecord& rec) {
    const auto cit = current_.find(rec.state_id);
    if (cit != current_.end() && cit->second != rec.record_id) {
        // Supersede the previous current generation. Preserve it for history.
        StateRecord old = records_.at(cit->second);
        if (can_transition(old.lifecycle, Lifecycle::SUPERSEDED)) old.lifecycle = Lifecycle::SUPERSEDED;
        old.is_historical = true;
        put_record(std::move(old));
    }
    current_[rec.state_id] = rec.record_id;
    authority_.set_current_authority(rec.state_id, rec.state_generation, rec.authority_boot);
}

MutationVerdictDetail StateIndexEngine::register_state(StateRecord rec, const MutationEnvelope& env) {
    std::lock_guard<std::mutex> lk(mtx_);
    const auto verdict = authority_.validate_state_publication(rec.state_id, env, rec.state_generation);
    if (verdict.verdict != MutationVerdict::ACCEPTED) return refuse(verdict.verdict, verdict.reason);
    if (env.state_generation.is_set() && env.state_generation != rec.state_generation)
        return refuse(MutationVerdict::REJECTED_INVALID, "envelope and record name different state generations");
    if (!rec.state_id || !rec.record_id)
        return refuse(MutationVerdict::REJECTED_INVALID, "record without a state id or a record id");
    if (records_.count(rec.record_id) != 0)
        return refuse(MutationVerdict::REJECTED_DUPLICATE, "record id " + to_string(rec.record_id) + " already exists");
    for (const auto& known : history_of(rec.state_id))
        if (known.state_generation == rec.state_generation)
            return refuse(MutationVerdict::REJECTED_DUPLICATE,
                          "state " + to_string(rec.state_id) + " already has generation " + to_string(rec.state_generation));
    if (is_tombstoned(rec.state_id, rec.state_generation))
        return refuse(MutationVerdict::REJECTED_TOMBSTONED,
                      "tombstone floor covers generation " + to_string(rec.state_generation) + " of state " + to_string(rec.state_id));
    const auto invalidated = invalidated_through_.find(rec.state_id);
    if (invalidated != invalidated_through_.end() && rec.state_generation <= invalidated->second)
        return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                      "state " + to_string(rec.state_id) + " was invalidated through generation " + to_string(invalidated->second));
    if (rec.lifecycle == Lifecycle::INVALIDATED || rec.lifecycle == Lifecycle::SUPERSEDED ||
        rec.lifecycle == Lifecycle::TOMBSTONED || rec.lifecycle == Lifecycle::RETIRED)
        return refuse(MutationVerdict::REJECTED_INVALID,
                      "a record cannot be published as " + std::string(to_string(rec.lifecycle)));
    if (records_.size() >= kBoundedRecord || rec.locations.size() > kMaxLocationsPerRecord ||
        rec.dependencies.size() > kMaxDependenciesPerRecord)
        return refuse(MutationVerdict::REJECTED_INVALID, "more records, locations or dependencies than can be recovered");
    std::set<PlacementId> placements;
    for (const auto& loc : rec.locations) {
        std::string problem = location_problem(rec.state_id, loc);
        if (problem.empty() && !placements.insert(loc.placement_id).second)
            problem = "placement " + to_string(loc.placement_id) + " is listed twice";
        if (!problem.empty()) return refuse(MutationVerdict::REJECTED_INVALID, problem);
        const auto removed = removed_through_.find(loc.placement_id);
        if (removed != removed_through_.end() && loc.location_generation <= removed->second)
            return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                          "placement " + to_string(loc.placement_id) + " was removed through generation " + to_string(removed->second));
    }
    rec.authority_epoch = env.coordinator_epoch;
    rec.authority_boot = env.worker_boot;
    if (env.record_generation.is_set()) rec.record_generation = env.record_generation;
    rec.is_historical = false;
    // Being indexed does not make a state available: somebody has to be able to get it.
    if (policy.demand_usable_location_for_available && rec.lifecycle == Lifecycle::AVAILABLE && !rec.has_usable_location())
        rec.lifecycle = Lifecycle::DISCOVERED;
    if (const auto previous = find_state(rec.state_id); previous.has_value())
        rec.supersedes_generation = previous->state_generation;
    put_record(rec);
    set_current(rec);
    refresh_counts();
    return {MutationVerdict::ACCEPTED, "registered state " + to_string(rec.state_id) +
            " generation " + to_string(rec.state_generation)};
}


MutationVerdictDetail StateIndexEngine::add_location(const StateId& state, StateLocation loc, const MutationEnvelope& env) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (const auto v = authority_.validate_envelope(env); v.verdict != MutationVerdict::ACCEPTED)
        return refuse(v.verdict, v.reason);
    auto rec = find_state(state);
    if (!rec.has_value())
        return {MutationVerdict::REJECTED_NOT_LIVE, "state not found"};
    if (env.state_generation.is_set() && env.state_generation != rec->state_generation)
        return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                      "location of generation " + to_string(env.state_generation) + "; generation " +
                      to_string(rec->state_generation) + " is current");
    if (env.location_generation.is_set() && env.location_generation != loc.location_generation)
        return refuse(MutationVerdict::REJECTED_INVALID, "envelope and location name different location generations");
    if (const std::string problem = location_problem(state, loc); !problem.empty())
        return refuse(MutationVerdict::REJECTED_INVALID, problem);
    // Location generation must be monotonic for this placement, also after it
    // was removed: a replayed addition brings nothing back.
    LocationGeneration prior;
    if (const auto removed = removed_through_.find(loc.placement_id); removed != removed_through_.end()) prior = removed->second;
    StateLocation* existing = nullptr;
    for (auto& l : rec->locations)
        if (l.placement_id == loc.placement_id) existing = &l;
    if (existing != nullptr) prior = std::max(prior, existing->location_generation);
    if (!AuthorityRegistry::monotonic(loc.location_generation, prior))
        return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                      "location generation not monotonic for placement " + to_string(loc.placement_id));
    if (existing == nullptr && rec->locations.size() >= kMaxLocationsPerRecord)
        return refuse(MutationVerdict::REJECTED_INVALID, "more locations than can be recovered");
    loc.authority_epoch = env.coordinator_epoch;
    loc.authority_boot = env.worker_boot;
    if (env.provenance_generation.is_set()) loc.provenance_generation = env.provenance_generation;
    const PlacementId placement = loc.placement_id;
    const bool was_usable = rec->has_usable_location();
    if (existing != nullptr) *existing = std::move(loc);
    else rec->locations.push_back(std::move(loc));
    follow_locations(*rec, was_usable, policy.demand_usable_location_for_available);
    put_record(*rec);
    return {MutationVerdict::ACCEPTED, "added location " + to_string(placement) + " to " + to_string(state)};
}


MutationVerdictDetail StateIndexEngine::remove_location(const StateId& state, const PlacementId& placement, const MutationEnvelope& env) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (const auto v = authority_.validate_envelope(env); v.verdict != MutationVerdict::ACCEPTED)
        return refuse(v.verdict, v.reason);
    auto rec = find_state(state);
    if (!rec.has_value())
        return {MutationVerdict::REJECTED_NOT_LIVE, "state not found"};
    if (env.state_generation.is_set() && env.state_generation != rec->state_generation)
        return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                      "removal for generation " + to_string(env.state_generation) + "; generation " +
                      to_string(rec->state_generation) + " is current");
    const auto it = std::find_if(rec->locations.begin(), rec->locations.end(),
                                 [&](const StateLocation& l) { return l.placement_id == placement; });
    if (it == rec->locations.end()) {
        // Duplicate removal is a no-op and never double-decrements accounting.
        return {MutationVerdict::ACCEPTED, "location " + to_string(placement) + " was already absent"};
    }
    if (env.location_generation.is_set() && env.location_generation < it->location_generation)
        return refuse(MutationVerdict::REJECTED_GENERATION_REGRESSION,
                      "removal of an earlier generation of placement " + to_string(placement));
    if (removed_through_.size() >= kBoundedRecord && removed_through_.count(placement) == 0)
        return refuse(MutationVerdict::REJECTED_INVALID, "more removed placements than can be recovered");
    LocationGeneration& removed = removed_through_[placement];
    removed = std::max(removed, it->location_generation);
    const bool was_usable = rec->has_usable_location();
    rec->locations.erase(it);
    follow_locations(*rec, was_usable, policy.demand_usable_location_for_available);
    put_record(*rec);
    return {MutationVerdict::ACCEPTED, "removed location " + to_string(placement) + " from " + to_string(state)};
}


MutationVerdictDetail StateIndexEngine::invalidate(const InvalidationRecord& inv, const MutationEnvelope& env) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (const auto v = authority_.validate_envelope(env); v.verdict != MutationVerdict::ACCEPTED)
        return refuse(v.verdict, v.reason);
    if (!inv.state_id || !inv.bound_generation.is_set())
        return refuse(MutationVerdict::REJECTED_INVALID, "invalidation without a state id or a bound generation");
    if (invalidations_.size() >= kBoundedRecord)
        return refuse(MutationVerdict::REJECTED_INVALID, "more invalidations than can be recovered");
    // A stale invalidation must never invalidate fresher state: if a current
    // record has a generation above the invalidation bound, reject as stale.
    const auto rec = find_state(inv.state_id);
    if (rec.has_value() && rec->state_generation > inv.bound_generation)
        return refuse(MutationVerdict::REJECTED_NON_MONOTONIC,
                      "invalidation bound " + to_string(inv.bound_generation) +
                      " is below current generation " + to_string(rec->state_generation));
    InvalidationRecord rec_inv = inv;
    rec_inv.invalidation_seq = ++invalidation_seq_;
    rec_inv.coordinator_epoch = env.coordinator_epoch;
    rec_inv.worker_boot = env.worker_boot;
    rec_inv.current = true;
    if (env.record_generation.is_set()) rec_inv.record_generation = env.record_generation;
    invalidations_.push_back(rec_inv);
    ++accounting_.invalidations;
    StateGeneration& through = invalidated_through_[inv.state_id];
    through = std::max(through, inv.bound_generation);
    // Every generation through the bound is INVALIDATED, the current one with
    // it; superseded generations above it stay superseded.
    for (auto& r : history_of(inv.state_id)) {
        if (r.state_generation > inv.bound_generation || !can_transition(r.lifecycle, Lifecycle::INVALIDATED)) continue;
        r.lifecycle = Lifecycle::INVALIDATED;
        r.is_historical = true;
        put_record(std::move(r));
    }
    current_.erase(inv.state_id);
    authority_.clear_current_authority(inv.state_id);
    refresh_counts();
    return {MutationVerdict::ACCEPTED, "invalidated state " + to_string(inv.state_id) +
            " through generation " + to_string(inv.bound_generation)};
}


MutationVerdictDetail StateIndexEngine::tombstone(const TombstoneRecord& t, const MutationEnvelope& env) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (const auto v = authority_.validate_envelope(env); v.verdict != MutationVerdict::ACCEPTED)
        return refuse(v.verdict, v.reason);
    if (!t.state_id || !t.floor_generation.is_set())
        return refuse(MutationVerdict::REJECTED_INVALID, "tombstone without a state id or a floor generation");
    TombstoneRecord t2 = t;
    t2.coordinator_epoch = env.coordinator_epoch;
    t2.worker_boot = env.worker_boot;
    t2.current = true;
    const auto it = tombstones_.find(t.state_id);
    if (it != tombstones_.end() && it->second.floor_generation >= t2.floor_generation)
        return refuse(it->second.floor_generation == t2.floor_generation ? MutationVerdict::REJECTED_DUPLICATE
                                                                         : MutationVerdict::REJECTED_NON_MONOTONIC,
                      "existing tombstone floor " + to_string(it->second.floor_generation) +
                      " already covers " + to_string(t2.floor_generation));
    if (it == tombstones_.end() && tombstones_.size() >= kBoundedRecord)
        return refuse(MutationVerdict::REJECTED_INVALID, "more tombstones than can be recovered");
    tombstones_[t.state_id] = t2;
    authority_.set_tombstone_floor(t.state_id, t2.floor_generation);
    ++accounting_.tombstones;
    // Mark covered records TOMBSTONED and remove current if covered.
    for (auto& r : history_of(t.state_id)) {
        if (r.state_generation > t2.floor_generation || !can_transition(r.lifecycle, Lifecycle::TOMBSTONED)) continue;
        r.lifecycle = Lifecycle::TOMBSTONED;
        r.is_historical = true;
        put_record(std::move(r));
    }
    const auto cur = current_.find(t.state_id);
    if (cur != current_.end() && is_tombstoned(t.state_id, records_.at(cur->second).state_generation)) {
        current_.erase(cur);
        authority_.clear_current_authority(t.state_id);
    }
    refresh_counts();
    return {MutationVerdict::ACCEPTED, "tombstoned state " + to_string(t.state_id) +
            " through generation " + to_string(t2.floor_generation)};
}

void StateIndexEngine::recompute_current() {
    current_.clear();
    std::unordered_map<StateId, StateGeneration> max_gen;
    for (const auto& [id, rec] : records_) {
        if (rec.lifecycle == Lifecycle::INVALIDATED || rec.lifecycle == Lifecycle::TOMBSTONED ||
            rec.lifecycle == Lifecycle::SUPERSEDED || rec.lifecycle == Lifecycle::RETIRED)
            continue;
        if (is_tombstoned(rec.state_id, rec.state_generation)) continue;
        auto it = max_gen.find(rec.state_id);
        if (it == max_gen.end() || rec.state_generation > it->second) {
            max_gen[rec.state_id] = rec.state_generation;
            current_[rec.state_id] = id;
        }
    }
    // Mark non-current records historical, and give the current ones back their
    // place in the authority registry.
    for (auto& [id, rec] : records_) {
        auto it = current_.find(rec.state_id);
        rec.is_historical = it == current_.end() || it->second != id;
        if (!rec.is_historical) authority_.set_current_authority(rec.state_id, rec.state_generation, rec.authority_boot);
    }
}

std::vector<StateRecordId> StateIndexEngine::initial_candidate_ids(const QueryDescriptor& q) const {
    if (q.exact_identity()) {
        std::vector<StateRecordId> all = indexes_.by_state(*q.state_id);
        std::sort(all.begin(), all.end());
        return all;
    }
    std::vector<StateRecordId> ids;
    if (q.kind.has_value()) {
        ids = indexes_.by_kind(*q.kind);
    } else {
        for (const auto& [id, rec] : records_) {
            (void)rec; ids.push_back(id);
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

namespace {
double freshness_score(Freshness f) {
    switch (f) {
        case Freshness::CURRENT: return 3.0;
        case Freshness::REVALIDATION_REQUIRED: return 2.0;
        case Freshness::STALE: return 1.0;
        case Freshness::UNKNOWN: return 0.0;
    }
    return 0.0;
}
double health_score(Health h) {
    switch (h) {
        case Health::HEALTHY: return 3.0;
        case Health::DEGRADED: return 2.0;
        case Health::UNKNOWN: return 1.0;
        case Health::UNHEALTHY: return 0.0;
        case Health::UNAVAILABLE: return 0.0;
    }
    return 0.0;
}
double compat_score(CompatibilityOutcome o) {
    switch (o) {
        case CompatibilityOutcome::EXACT: return 3.0;
        case CompatibilityOutcome::COMPATIBLE: return 2.0;
        case CompatibilityOutcome::COMPATIBLE_WITH_ADAPTATION: return 1.0;
        default: return 0.0;
    }
}
}  // namespace


CandidateAssessment StateIndexEngine::evaluate_candidate(const StateRecord& rec, const QueryDescriptor& q) const {
    CandidateAssessment c;
    c.record_id = rec.record_id;
    c.generation = rec.state_generation;
    const auto reject = [&](RejectionReason r, std::string note) {
        c.in_scope = false;
        c.rejection = r;
        c.rejection_note = std::move(note);
        return c;
    };

    const auto unrelated = [&](RejectionReason r, std::string note) {
        c.other_subject = true;
        return reject(r, std::move(note));
    };

    // Hard filters: state kind, namespace.
    if (q.kind.has_value() && rec.kind != *q.kind)
        return unrelated(RejectionReason::WRONG_STATE_KIND, "kind does not match requested kind");
    if (q.namespace_id.has_value() && rec.namespace_id != *q.namespace_id)
        return unrelated(RejectionReason::WRONG_NAMESPACE, "namespace does not match requested namespace");
    if (q.owner_id.has_value() && rec.owner_id != *q.owner_id)
        return unrelated(RejectionReason::INSUFFICIENT_EVIDENCE, "owner does not match requested owner");
    if (q.producer_id.has_value() && rec.producer_id != *q.producer_id)
        return unrelated(RejectionReason::INSUFFICIENT_EVIDENCE, "producer does not match requested producer");

    // Exact state identity must match when specified.
    if (q.exact_identity() && rec.state_id != *q.state_id)
        return unrelated(RejectionReason::WRONG_STATE_KIND, "state id does not match requested identity");

    // Content digest. An unknown digest is no mismatch, but no match either.
    if (!q.content_digest.empty() && rec.content_digest.empty())
        return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "content digest is unknown");
    if (!q.content_digest.empty() && rec.content_digest != q.content_digest)
        return unrelated(RejectionReason::CONTENT_DIGEST_MISMATCH, "content digest does not match requirement");

    // Tombstone and invalidation filters precede the generation rule so a
    // tombstoned record is reported as such rather than merely "not current".
    // A historical query that asks for them gets these records, too.
    if (!historical_mode_ || !q.include_invalidated) {
        if (is_tombstoned(rec.state_id, rec.state_generation))
            return reject(RejectionReason::TOMBSTONED, "generation covered by a tombstone");
        if (rec.lifecycle == Lifecycle::INVALIDATED || rec.lifecycle == Lifecycle::TOMBSTONED)
            return reject(RejectionReason::INVALIDATED, "record lifecycle is " + std::string(to_string(rec.lifecycle)));
    }
    // Whatever the generation rule, only a historical query returns a record
    // that is not the current authority.
    if (!historical_mode_) {
        const auto cur = current_.find(rec.state_id);
        if (cur == current_.end() || cur->second != rec.record_id) {
            c.former_generation = true;
            return reject(RejectionReason::NOT_CURRENT,
                          "generation " + to_string(rec.state_generation) + " is not the current authority");
        }
        if (!reusable(rec.lifecycle))
            return reject(RejectionReason::NOT_CURRENT, "record is " + std::string(to_string(rec.lifecycle)));
    }

    // Generation rule. A rule without its generation cannot be decided.
    switch (q.generation_rule) {
        case GenerationRule::CURRENT:
            break;  // decided above
        case GenerationRule::MINIMUM:
            if (!q.minimum_generation.has_value())
                return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "MINIMUM without a minimum generation");
            if (rec.state_generation < *q.minimum_generation)
                return reject(RejectionReason::STALE_GENERATION,
                              "generation " + to_string(rec.state_generation) + " below minimum " + to_string(*q.minimum_generation));
            break;
        case GenerationRule::EXACT:
            if (!q.exact_generation.has_value())
                return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "EXACT without an exact generation");
            if (rec.state_generation != *q.exact_generation)
                return reject(RejectionReason::STALE_GENERATION,
                              "generation " + to_string(rec.state_generation) + " does not equal requested " + to_string(*q.exact_generation));
            break;
        case GenerationRule::AS_OF:
            if (!q.as_of_generation.has_value())
                return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "AS_OF without a generation");
            if (rec.state_generation > *q.as_of_generation)
                return reject(RejectionReason::NOT_CURRENT,
                              "generation " + to_string(rec.state_generation) + " is after as-of generation " + to_string(*q.as_of_generation));
            // The newest generation of that time answers, not an earlier one.
            for (const auto rid : history_.at(rec.state_id)) {
                const StateGeneration other = records_.at(rid).state_generation;
                if (other > rec.state_generation && other <= *q.as_of_generation)
                    return reject(RejectionReason::NOT_CURRENT,
                                  "generation " + to_string(other) + " had superseded generation " + to_string(rec.state_generation));
            }
            break;
        case GenerationRule::ANY:
            break;
    }

    // Compatibility requirement.
    if (q.compatibility != CompatibilityRequirement::NONE) {
        if (!rec.compatibility.has_value())
            return reject(RejectionReason::INSUFFICIENT_EVIDENCE,
                          "no compatibility evidence; cannot satisfy a compatibility requirement");
        if (rec.compatibility->outcome == CompatibilityOutcome::UNKNOWN)
            return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "compatibility outcome is UNKNOWN");
        if (rec.compatibility->freshness == Freshness::STALE)
            return reject(RejectionReason::INSUFFICIENT_EVIDENCE, "compatibility evidence is stale");
        if (!rec.compatibility->satisfies(q.compatibility))
            return reject(RejectionReason::COMPATIBILITY_MISMATCH,
                          "compatibility outcome " + std::string(to_string(rec.compatibility->outcome)) +
                          " does not satisfy requirement");
    }

    // Dependency requirements requested by the query.
    for (const auto& req : q.dependency_requirements) {
        bool found = false;
        for (const auto& dep : rec.dependencies) {
            if (dep.target_state != req.target_state) continue;
            found = true;
            auto trec = find_state(req.target_state);
            if (req.required && (!trec.has_value() || trec->state_generation < req.minimum_generation))
                return reject(RejectionReason::DEPENDENCY_MISMATCH,
                              "dependency " + to_string(req.target_state) + " not at required generation");
        }
        if (!found && req.required)
            return reject(RejectionReason::MISSING_REQUIRED_DEPENDENCY,
                          "required dependency " + to_string(req.target_state) + " is absent");
    }

    // Dependency-driven invalidation: a required dependency that is invalid or
    // stale makes this record ineligible.
    if (!dep_satisfied(rec))
        return reject(RejectionReason::DEPENDENCY_MISMATCH,
                      "a required dependency is invalidated, tombstoned, or stale");

    // Location constraints. Every requirement has to hold for the same location;
    // the one that removed a location last is reported when none is left.
    std::vector<const StateLocation*> usable;
    const auto allowed = [](const auto& list, const auto& value) {
        return list.empty() || std::find(list.begin(), list.end(), value) != list.end();
    };
    RejectionReason why = RejectionReason::LOCATION_UNAVAILABLE;
    std::string why_note = "no usable location matching the location constraints";
    for (const auto& l : rec.locations) {
        if (!l.usable() || !allowed(q.location_constraint.domains, l.domain) ||
            !allowed(q.location_constraint.nodes, l.node_id) || !allowed(q.location_constraint.devices, l.device_id))
            continue;
        if ((!historical_mode_ && l.freshness == Freshness::STALE) ||
            (q.required_freshness != Freshness::UNKNOWN && freshness_score(l.freshness) < freshness_score(q.required_freshness))) {
            why = RejectionReason::FRESHNESS_BELOW_REQUIREMENT;
            why_note = "location freshness " + std::string(to_string(l.freshness)) + " is below requirement";
            continue;
        }
        if (q.required_health != Health::UNKNOWN && l.health != q.required_health) {
            why = RejectionReason::HEALTH_UNACCEPTABLE;
            why_note = "no location has the required health";
            continue;
        }
        if (q.max_retrieval_cost > 0.0 && !l.retrieval.known()) {
            why = RejectionReason::INSUFFICIENT_EVIDENCE;
            why_note = "retrieval cost is unknown";
            continue;
        }
        if (q.max_retrieval_cost > 0.0 && !(l.retrieval.local_access_cost <= q.max_retrieval_cost)) {
            why = RejectionReason::LOCATION_UNAVAILABLE;
            why_note = "retrieval cost exceeds allowed maximum";
            continue;
        }
        usable.push_back(&l);
    }
    if (usable.empty()) return reject(why, why_note);

    const AccessClass wanted_access = q.location_constraint.preferred_access != AccessClass::UNKNOWN
                                          ? q.location_constraint.preferred_access : AccessClass::LOCAL;
    // Choose best placement: prefer locality preference, then health, then low latency.
    const StateLocation* best = nullptr;
    for (auto* l : usable) {
        if (best == nullptr) { best = l; continue; }
        auto rank_of = [&](const StateLocation* x) -> double {
            double s = 0.0;
            for (std::size_t i = 0; i < q.locality_preference.size(); ++i)
                if (x->domain == q.locality_preference[i]) s += double(q.locality_preference.size() - i);
            if (x->access_class == wanted_access) s += 10.0;
            s += health_score(x->health);
            if (x->retrieval.known()) s += inv(x->retrieval.expected_latency_ms);
            return s;
        };
        if (rank_of(l) > rank_of(best)) best = l;
    }

    // Freshness requirement.
    if (q.required_freshness != Freshness::UNKNOWN &&
        freshness_score(rec.freshness) < freshness_score(q.required_freshness))
        return reject(RejectionReason::FRESHNESS_BELOW_REQUIREMENT,
                      "freshness " + std::string(to_string(rec.freshness)) + " is below requirement");

    // Min replica count.
    if (q.min_replica_count > 0 && static_cast<std::uint32_t>(usable.size()) < q.min_replica_count)
        return reject(RejectionReason::LOCATION_UNAVAILABLE, "replica count below required minimum");

    // Named ranking factors.
    c.in_scope = true;
    c.best_placement = best->placement_id;
    c.factors.resize(factor_order().size(), 0.0);
    c.factor_notes.resize(factor_order().size());
    const bool exact_id = q.state_id.has_value() && !q.wildcard_state_id && rec.state_id == *q.state_id;
    for (std::size_t i = 0; i < factor_order().size(); ++i) {
        switch (factor_order()[i]) {
            case RankingFactor::EXACT_IDENTITY_MATCH:
                c.factors[i] = exact_id ? 1.0 : 0.0;
                c.factor_notes[i] = exact_id ? "exact identity match" : "identity not exact";
                break;
            case RankingFactor::COMPATIBILITY_QUALITY:
                c.factors[i] = rec.compatibility ? compat_score(rec.compatibility->outcome) : 0.0;
                c.factor_notes[i] = rec.compatibility ? std::string(to_string(rec.compatibility->outcome)) : "no compatibility evidence";
                break;
            case RankingFactor::HEALTH:
                c.factors[i] = health_score(best->health);
                c.factor_notes[i] = std::string(to_string(best->health));
                break;
            case RankingFactor::FRESHNESS:
                c.factors[i] = freshness_score(best->freshness);
                c.factor_notes[i] = std::string(to_string(best->freshness));
                break;
            case RankingFactor::LOCALITY: {
                double s = 0.0;
                for (std::size_t j = 0; j < q.locality_preference.size(); ++j)
                    if (best->domain == q.locality_preference[j]) s += double(q.locality_preference.size() - j);
                if (best->access_class == wanted_access) s += 10.0;
                c.factors[i] = s;
                c.factor_notes[i] = std::string(to_string(best->domain)) + " access=" + to_string(best->access_class);
                break;
            }
            case RankingFactor::GENERATION_RECENCY:
                c.factors[i] = static_cast<double>(rec.state_generation.value());
                c.factor_notes[i] = "generation " + to_string(rec.state_generation);
                break;
            case RankingFactor::RETRIEVAL_LATENCY:
                c.factors[i] = inv(best->retrieval.expected_latency_ms);
                c.factor_notes[i] = "latency " + std::to_string(best->retrieval.expected_latency_ms) + "ms";
                break;
            case RankingFactor::TRANSFER_BYTES:
                c.factors[i] = inv(best->retrieval.transfer_bytes);
                c.factor_notes[i] = "transfer " + std::to_string(best->retrieval.transfer_bytes) + "B";
                break;
            case RankingFactor::RETRIEVAL_BANDWIDTH:
                c.factors[i] = best->retrieval.expected_bandwidth_mbps;
                c.factor_notes[i] = "bandwidth " + std::to_string(best->retrieval.expected_bandwidth_mbps) + "MB/s";
                break;
            case RankingFactor::RESTORE_COST:
                c.factors[i] = inv(best->retrieval.restore_cost);
                c.factor_notes[i] = "restore cost " + std::to_string(best->retrieval.restore_cost);
                break;
            case RankingFactor::REUSE_COST:
                c.factors[i] = inv(best->retrieval.recompute_cost);
                c.factor_notes[i] = "reuse cost " + std::to_string(best->retrieval.recompute_cost);
                break;
            case RankingFactor::REPLICA_COUNT:
                c.factors[i] = static_cast<double>(usable.size());
                c.factor_notes[i] = std::to_string(usable.size()) + " replicas";
                break;
            case RankingFactor::POLICY_PREFERENCE:
                c.factors[i] = q.policy_generation.is_set() && rec.policy_generation == q.policy_generation ? 1.0 : 0.0;
                c.factor_notes[i] = q.policy_generation.is_set() ? "policy match" : "policy not compared";
                break;
            case RankingFactor::ADAPTATION_COST:
                c.factors[i] = inv(best->retrieval.adaptation_cost);
                c.factor_notes[i] = "adaptation cost " + std::to_string(best->retrieval.adaptation_cost);
                break;
        }
        // An estimate nobody made is not a cost of zero.
        const RankingFactor f = factor_order()[i];
        const bool estimate = f == RankingFactor::RETRIEVAL_LATENCY || f == RankingFactor::TRANSFER_BYTES ||
                              f == RankingFactor::RETRIEVAL_BANDWIDTH || f == RankingFactor::RESTORE_COST ||
                              f == RankingFactor::REUSE_COST || f == RankingFactor::ADAPTATION_COST;
        if (estimate && !best->retrieval.known()) {
            c.factors[i] = 0.0;
            c.factor_notes[i] = "no retrieval estimate";
        }
        if (std::isnan(c.factors[i])) c.factors[i] = -std::numeric_limits<double>::infinity();
    }
    return c;
}


namespace {
bool candidate_less(const CandidateAssessment& a, const CandidateAssessment& b) {
    const auto& order = StateIndexEngine::factor_order();
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (a.factors[i] != b.factors[i]) return a.factors[i] > b.factors[i];
    }
    if (a.generation != b.generation) return a.generation > b.generation;
    return a.record_id < b.record_id;
}
}  // namespace

QueryResult StateIndexEngine::run_query(const QueryDescriptor& q, const bool historical) {
    historical_mode_ = historical;
    QueryResult result;
    result.query_id = q.query_id;
    result.query_generation = q.query_generation;
    result.query_plan_id = QueryPlanId();

    const std::vector<StateRecordId> ids = initial_candidate_ids(q);
    std::vector<CandidateAssessment> in_scope;
    std::vector<EliminatedCandidate> eliminated;
    std::vector<RejectionReason> reasons;   // of records that are what was asked about
    bool saw_former = false;
    for (const auto rid : ids) {
        auto rec = get_record(rid);
        if (!rec.has_value()) continue;
        CandidateAssessment ca = evaluate_candidate(*rec, q);
        if (ca.in_scope) in_scope.push_back(std::move(ca));
        else {
            if (ca.former_generation) saw_former = true;
            else if (!ca.other_subject) reasons.push_back(ca.rejection);
            eliminated.push_back({ca.record_id, ca.rejection, ca.rejection_note});
        }
    }
    std::sort(in_scope.begin(), in_scope.end(), candidate_less);

    for (const auto& c : in_scope) {
        CandidateRanking cr;
        cr.record_id = c.record_id;
        cr.generation = c.generation;
        cr.best_placement = c.best_placement;
        const auto& order = factor_order();
        for (std::size_t i = 0; i < order.size(); ++i) {
            cr.factors.emplace_back(order[i], c.factors[i]);
            cr.factor_notes.push_back(c.factor_notes[i]);
        }
        cr.summary = "StateGeneration " + to_string(c.generation) + " candidate";
        result.ranked_candidates.push_back(std::move(cr));
    }
    result.eliminated = std::move(eliminated);

    // Determine outcome.
    if (in_scope.empty()) {
        bool saw_inval = false, saw_stale = false, saw_incompat = false, saw_insuff = false, saw_other = false;
        for (const auto reason : reasons) {
            switch (reason) {
                case RejectionReason::INVALIDATED: case RejectionReason::TOMBSTONED: saw_inval = true; break;
                case RejectionReason::STALE_GENERATION: case RejectionReason::NOT_CURRENT:
                case RejectionReason::FRESHNESS_BELOW_REQUIREMENT: saw_stale = true; break;
                case RejectionReason::COMPATIBILITY_MISMATCH: case RejectionReason::DEPENDENCY_MISMATCH:
                case RejectionReason::MISSING_REQUIRED_DEPENDENCY: saw_incompat = true; break;
                case RejectionReason::INSUFFICIENT_EVIDENCE: saw_insuff = true; break;
                default: saw_other = true; break;
            }
        }
        // "only" outcomes require the single category to be present alone.
        // Former generations only decide when there is nothing else to go by.
        if (reasons.empty())
            result.outcome = saw_former ? QueryOutcome::STALE_ONLY : QueryOutcome::NOT_FOUND;
        else if (saw_inval && !saw_stale && !saw_incompat && !saw_insuff && !saw_other)
            result.outcome = QueryOutcome::INVALIDATED_ONLY;
        else if (saw_incompat && !saw_stale && !saw_insuff && !saw_inval && !saw_other)
            result.outcome = QueryOutcome::INCOMPATIBLE_ONLY;
        else if (saw_stale && !saw_insuff && !saw_other)
            result.outcome = QueryOutcome::STALE_ONLY;
        else if (saw_insuff || saw_other)
            result.outcome = QueryOutcome::INSUFFICIENT_EVIDENCE;
        else
            result.outcome = QueryOutcome::NOT_FOUND;
    } else if (in_scope.size() == 1) {
        const auto& c = in_scope[0];
        result.selected_record_id = c.record_id;
        result.selected_generation = c.generation;
        result.selected_placement = c.best_placement;
        auto rec = get_record(c.record_id);
        if (rec.has_value()) {
            result.selected_state_id = rec->state_id;
            const bool exact = q.state_id.has_value() && !q.wildcard_state_id &&
                               rec->state_id == *q.state_id &&
                               (q.compatibility == CompatibilityRequirement::NONE ||
                                (rec->compatibility.has_value() && rec->compatibility->outcome == CompatibilityOutcome::EXACT)) &&
                               (q.content_digest.empty() || rec->content_digest == q.content_digest);
            result.outcome = exact ? QueryOutcome::FOUND_EXACT : QueryOutcome::FOUND_COMPATIBLE;
        }
    } else {
        const auto& c = in_scope[0];
        result.selected_record_id = c.record_id;
        result.selected_generation = c.generation;
        result.selected_placement = c.best_placement;
        result.outcome = QueryOutcome::FOUND_MULTIPLE;
        if (auto rec = get_record(c.record_id); rec.has_value()) result.selected_state_id = rec->state_id;
    }

    // Fill selected metadata.
    if (result.selected_record_id.has_value()) {
        auto rec = get_record(*result.selected_record_id);
        if (rec.has_value()) {
            result.freshness = rec->freshness;
            result.health = rec->health;
            result.compatibility_outcome = rec->compatibility ? std::string(to_string(rec->compatibility->outcome)) : "NONE";
            result.authority_boot = to_string(rec->authority_boot);
            result.semantic_digest = rec->semantic_digest;
            if (result.selected_placement.has_value()) {
                for (const auto& l : rec->locations) {
                    if (l.placement_id == *result.selected_placement) {
                        // The answer is as fresh and healthy as the copy it names.
                        if (freshness_score(l.freshness) < freshness_score(result.freshness)) result.freshness = l.freshness;
                        if (health_score(l.health) < health_score(result.health)) result.health = l.health;
                        result.retrieval = l.retrieval;
                        result.provenance = l.provenance;
                        result.source = l.provenance == Evidence::SYNTHETIC ? "SYNTHETIC"
                                      : l.provenance == Evidence::UNKNOWN ? "UNKNOWN" : "PHYSICAL";
                        break;
                    }
                }
            }
            if (rec->provenance.has_value() && result.provenance == Evidence::UNKNOWN)
                result.provenance = rec->provenance->quality;
        }
    }

    if (historical) {
        result.notes.push_back("historical query: results are labelled non-current; they are not eligible for current ranking");
        if (!q.include_invalidated)
            result.notes.push_back("invalidated and tombstoned records excluded from this historical view");
    }

    ++(q.exact_identity() ? accounting_.exact_queries : accounting_.predicate_queries);
    ++(result.found() ? accounting_.query_hits : accounting_.query_misses);
    if (result.outcome == QueryOutcome::STALE_ONLY) ++accounting_.stale_only_outcomes;
    if (result.outcome == QueryOutcome::INCOMPATIBLE_ONLY) ++accounting_.incompatible_only_outcomes;

    // Summary.
    std::string sum = "outcome=" + std::string(to_string(result.outcome));
    if (result.selected_record_id.has_value())
        sum += " selected=" + to_string(*result.selected_record_id) + " gen=" + to_string(result.selected_generation.value_or(StateGeneration()));
    sum += " candidates=" + std::to_string(result.ranked_candidates.size());
    sum += " eliminated=" + std::to_string(result.eliminated.size());
    result.summary = sum;

    return result;
}


QueryResult StateIndexEngine::query(const QueryDescriptor& q) { std::lock_guard<std::mutex> lk(mtx_); return run_query(q, q.historical_only); }

QueryResult StateIndexEngine::query_historical(const QueryDescriptor& q) { std::lock_guard<std::mutex> lk(mtx_); return run_query(q, true); }


void StateIndexEngine::verify_semantic_digest(const StateRecord& rec) const {
    const std::string computed = rec.compute_semantic_digest();
    if (computed != rec.semantic_digest)
        throw std::runtime_error("persistence: semantic digest mismatch for record " + to_string(rec.record_id));
}

void StateIndexEngine::save(const std::string& path) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const std::vector<StateRecord> records = canonical_records();
    ByteWriter payload;
    payload.push_u64(records.size());
    for (const auto& rec : records) rec.serialize(payload);
    payload.push_u64(invalidations_.size());
    for (const auto& inv : invalidations_) inv.serialize(payload);
    std::vector<TombstoneRecord> tombs;
    for (const auto& [sid, t] : tombstones_) { (void)sid; tombs.push_back(t); }
    std::sort(tombs.begin(), tombs.end(), [](const auto& a, const auto& b) { return a.state_id < b.state_id; });
    payload.push_u64(tombs.size());
    for (const auto& t : tombs) t.serialize(payload);
    authority_.epoch().serialize(payload);
    payload.push_u64(invalidation_seq_);
    accounting_.serialize(payload);
    std::vector<std::pair<PlacementId, LocationGeneration>> removed(removed_through_.begin(), removed_through_.end());
    std::sort(removed.begin(), removed.end());
    payload.push_u64(removed.size());
    for (const auto& [placement, gen] : removed) { placement.serialize(payload); gen.serialize(payload); }
    payload.push_byte(policy.allow_historical_current_visibility ? 1 : 0);
    payload.push_byte(policy.demand_usable_location_for_available ? 1 : 0);

    const auto& p = payload.data();
    const std::uint32_t crc = crc32(p.data(), p.size());
    const std::array<std::uint8_t, 32> sha = sha256(p.data(), p.size());

    ByteWriter file;
    file.push_u32(kPersistMagic);
    file.push_u16(kPersistVersion);
    file.push_u16(0);
    file.push_bytes(p.data(), p.size());
    file.push_u32(crc);
    file.push_bytes(sha.data(), sha.size());

    write_file_atomically(path, file.data());
}

void StateIndexEngine::load(const std::string& path) {
    const std::vector<std::uint8_t> bytes = read_whole_file(path);
    if (bytes.size() < 8u + 4u + 32u)
        throw std::runtime_error("persistence: file too short");
    ByteReader hdr(ByteSpan{bytes});
    const std::uint32_t magic = hdr.read_u32();
    if (magic != kPersistMagic) throw std::runtime_error("persistence: bad magic");
    const std::uint16_t version = hdr.read_u16();
    const std::uint16_t reserved = hdr.read_u16();
    if (reserved != 0) throw std::runtime_error("persistence: malformed header");
    if (version < 1 || version > kPersistVersion) throw std::runtime_error("persistence: unsupported version");

    const std::size_t payload_start = hdr.position();
    if (payload_start > bytes.size() || bytes.size() - payload_start < 4u + 32u)
        throw std::runtime_error("persistence: payload truncated");
    const std::size_t payload_len = bytes.size() - payload_start - 4u - 32u;
    ByteReader tail(ByteSpan{bytes.data() + payload_start + payload_len, 4u + 32u});
    const std::uint32_t stored_crc = tail.read_u32();
    const ByteSpan stored_sha = tail.read_bytes(32);

    const std::uint32_t computed_crc = crc32(bytes.data() + payload_start, payload_len);
    if (computed_crc != stored_crc) throw std::runtime_error("persistence: CRC-32 mismatch");
    const std::array<std::uint8_t, 32> computed_sha = sha256(bytes.data() + payload_start, payload_len);
    if (!std::equal(computed_sha.begin(), computed_sha.end(), stored_sha.data))
        throw std::runtime_error("persistence: SHA-256 semantic digest mismatch");

    ByteReader pr(ByteSpan(bytes.data() + payload_start, payload_len));
    // Read and checked aside: a refused file leaves this index as it is.
    StateIndexEngine next;

    const std::uint64_t nrec = pr.read_u64();
    if (nrec > kBoundedRecord) throw std::runtime_error("persistence: record count exceeds bound");
    std::unordered_set<StateRecordId> seen_ids;
    std::unordered_map<StateId, std::unordered_set<std::uint64_t>> seen_gens;
    for (std::uint64_t i = 0; i < nrec; ++i) {
        StateRecord rec = StateRecord::deserialize(pr);
        if (!seen_ids.insert(rec.record_id).second)
            throw std::runtime_error("persistence: duplicate record id " + to_string(rec.record_id));
        if (!seen_gens[rec.state_id].insert(rec.state_generation.value()).second)
            throw std::runtime_error("persistence: duplicate or regressing generation for state " + to_string(rec.state_id));
        if (!rec.state_generation.is_set()) throw std::runtime_error("persistence: record without a state generation");
        next.verify_semantic_digest(rec);
        next.records_[rec.record_id] = rec;
    }
    // Rebuild the per-state history map from the canonical records.
    for (const auto& [rid, rec] : next.records_) next.history_[rec.state_id].push_back(rid);

    const std::uint64_t ninv = pr.read_u64();
    if (ninv > kBoundedRecord) throw std::runtime_error("persistence: invalidation count exceeds bound");
    for (std::uint64_t i = 0; i < ninv; ++i) {
        const InvalidationRecord inv = InvalidationRecord::deserialize(pr);
        StateGeneration& through = next.invalidated_through_[inv.state_id];
        through = std::max(through, inv.bound_generation);
        next.invalidations_.push_back(inv);
    }

    const std::uint64_t ntom = pr.read_u64();
    if (ntom > kBoundedRecord) throw std::runtime_error("persistence: tombstone count exceeds bound");
    for (std::uint64_t i = 0; i < ntom; ++i) {
        TombstoneRecord t = TombstoneRecord::deserialize(pr);
        if (!next.tombstones_.emplace(t.state_id, t).second)
            throw std::runtime_error("persistence: two tombstones for state " + to_string(t.state_id));
    }

    const CoordinatorEpoch persisted_epoch = CoordinatorEpoch::deserialize(pr);
    next.invalidation_seq_ = pr.read_u64();
    next.accounting_ = Accounting::deserialize(pr);
    next.policy = policy;
    if (version >= 2) {
        const std::uint64_t nrem = pr.read_u64();
        if (nrem > kBoundedRecord) throw std::runtime_error("persistence: removed placement count exceeds bound");
        for (std::uint64_t i = 0; i < nrem; ++i) {
            const PlacementId placement = PlacementId::deserialize(pr);
            next.removed_through_[placement] = LocationGeneration::deserialize(pr);
        }
        next.policy.allow_historical_current_visibility = pr.read_u8() != 0;
        next.policy.demand_usable_location_for_available = pr.read_u8() != 0;
    }
    if (pr.remaining() != 0) throw std::runtime_error("persistence: trailing bytes in payload");

    // Recovery: physical machine-local freshness must be re-validated. This
    // transition is idempotent: it only mutates locations that are not already
    // marked REVALIDATION_REQUIRED, so a second recovery makes no change.
    for (auto& [id, rec] : next.records_) {
        (void)id;
        bool changed = false;
        for (auto& l : rec.locations) {
            if (l.domain == MemoryDomain::HOST_MEMORY || l.domain == MemoryDomain::HOST_PINNED ||
                l.domain == MemoryDomain::CUDA_DEVICE) {
                if (l.freshness != Freshness::REVALIDATION_REQUIRED) {
                    l.freshness = Freshness::REVALIDATION_REQUIRED;
                    changed = true;
                }
            }
            if (l.process_handle.has_value()) {
                l.process_handle.reset();
                l.process_scope.reset();
                changed = true;
            }
        }
        if (changed) rec.semantic_digest = rec.compute_semantic_digest();
    }

    std::lock_guard<std::mutex> lk(mtx_);
    records_ = std::move(next.records_);
    history_ = std::move(next.history_);
    invalidations_ = std::move(next.invalidations_);
    tombstones_ = std::move(next.tombstones_);
    invalidated_through_ = std::move(next.invalidated_through_);
    removed_through_ = std::move(next.removed_through_);
    invalidation_seq_ = next.invalidation_seq_;
    policy = next.policy;
    // The recovered index is a new coordinator incarnation: no worker is live,
    // and nothing issued under an earlier epoch, of either index, is current.
    authority_.clear_live_workers();
    authority_.clear_state_authority();
    authority_.set_epoch(std::max(authority_.epoch(), persisted_epoch).next());
    for (const auto& [sid, t] : tombstones_) authority_.set_tombstone_floor(sid, t.floor_generation);
    recompute_current();
    indexes_.rebuild(canonical_records());
    // The totals follow from the records; the history of events is kept.
    accounting_ = next.accounting_;
    accounting_.dependencies = accounting_.locations = accounting_.replicas = 0;
    accounting_.cuda_locations = accounting_.host_locations = accounting_.storage_locations = 0;
    for (const auto& [id, rec] : records_) { (void)id; count_record(rec, true); }
    refresh_counts();
}


std::vector<std::string> StateIndexEngine::index_verification() const {
    return indexes_.verify(canonical_records());
}

std::vector<std::string> StateIndexEngine::invariant_check() const {
    std::vector<std::string> errors;
    std::unordered_set<StateId> current_seen;
    for (const auto& [sid, rid] : current_) {
        if (!current_seen.insert(sid).second) {
            errors.push_back("duplicate current authority for state " + to_string(sid));
            continue;
        }
        auto rec = get_record(rid);
        if (!rec.has_value()) {
            errors.push_back("current record " + to_string(rid) + " does not exist");
            continue;
        }
        if (rec->state_id != sid) errors.push_back("current record belongs to a different state");
        if (rec->lifecycle == Lifecycle::INVALIDATED || rec->lifecycle == Lifecycle::TOMBSTONED ||
            rec->lifecycle == Lifecycle::SUPERSEDED)
            errors.push_back("current record " + to_string(rid) + " has terminal lifecycle " + to_string(rec->lifecycle));
        if (is_tombstoned(sid, rec->state_generation))
            errors.push_back("current record " + to_string(rid) + " is covered by a tombstone");
        if (policy.demand_usable_location_for_available && rec->lifecycle == Lifecycle::AVAILABLE && !rec->has_usable_location())
            errors.push_back("available record " + to_string(rid) + " for state " + to_string(sid) + " has no usable location");
        if (!dep_satisfied(*rec))
            errors.push_back("current record " + to_string(rid) + " has an unsatisfied required dependency");
    }

    // No two records of the same state may share a current generation.
    std::unordered_map<StateId, StateGeneration> max_gen;
    for (const auto& [id, rec] : records_) {
        (void)id;
        if (rec.lifecycle == Lifecycle::INVALIDATED || rec.lifecycle == Lifecycle::TOMBSTONED ||
            rec.lifecycle == Lifecycle::SUPERSEDED)
            continue;
        if (is_tombstoned(rec.state_id, rec.state_generation)) continue;
        auto it = max_gen.find(rec.state_id);
        if (it == max_gen.end() || rec.state_generation > it->second)
            max_gen[rec.state_id] = rec.state_generation;
    }
    for (const auto& [sid, rid] : current_) {
        auto it = max_gen.find(sid);
        auto rec = get_record(rid);
        if (it == max_gen.end() || !rec.has_value()) {
            errors.push_back("current " + to_string(rid) + " is not a max generation for state " + to_string(sid));
            continue;
        }
        if (rec->state_generation != it->second)
            errors.push_back("current " + to_string(rid) + " is not the highest eligible generation for state " + to_string(sid));
    }

    for (const auto& e : index_verification()) errors.push_back(e);

    for (const auto& [id, rec] : records_) {
        (void)id;
        const std::string computed = rec.compute_semantic_digest();
        if (computed != rec.semantic_digest)
            errors.push_back("semantic digest mismatch for record " + to_string(rec.record_id));
    }
    return errors;
}

std::string StateIndexEngine::explain_query(const QueryDescriptor& q, const QueryResult& r) const {
    std::string out;
    out += "Query " + to_string(q.query_id) + " (" + to_string(q.query_generation) + ") -> " + to_string(r.outcome) + "\n";
    out += r.summary + "\n";
    if (r.selected_record_id.has_value()) {
        out += "Selected " + to_string(*r.selected_record_id) + " gen " + to_string(r.selected_generation.value_or(StateGeneration())) +
               " at placement " + (r.selected_placement ? to_string(*r.selected_placement) : "none") + "\n";
        out += "authority boot " + r.authority_boot + " provenance " + to_string(r.provenance) + "\n";
    }
    for (std::size_t i = 0; i < r.ranked_candidates.size(); ++i) {
        const auto& c = r.ranked_candidates[i];
        out += "  rank[" + std::to_string(i) + "] " + to_string(c.record_id) + " gen " + to_string(c.generation) + ": ";
        for (const auto& [f, v] : c.factors) out += std::string(to_string(f)) + "=" + std::to_string(v) + " ";
        out += "\n";
    }
    for (const auto& e : r.eliminated)
        out += "  eliminated " + to_string(e.record_id) + ": " + to_string(e.reason) + " (" + e.note + ")\n";
    return out;
}

std::string StateIndexEngine::explain_candidate(const CandidateAssessment& c) const {
    std::string out = "StateGeneration " + to_string(c.generation) + " of record " + to_string(c.record_id);
    if (c.in_scope) {
        out += " selected because it is current, compatible, and its location is usable";
        for (std::size_t i = 0; i < c.factor_notes.size(); ++i)
            out += " [" + std::string(to_string(factor_order()[i])) + ": " + c.factor_notes[i] + "]";
    } else {
        out += " rejected: " + std::string(to_string(c.rejection)) + " (" + c.rejection_note + ")";
    }
    return out;
}

std::string StateIndexEngine::explain_rejection(RejectionReason r, const std::string& note) const {
    return "Candidate rejected: " + std::string(to_string(r)) + ". " + note;
}

std::string StateIndexEngine::explain_invalidation(const InvalidationRecord& inv) const {
    std::string out = "State invalidation for " + to_string(inv.state_id) + " through generation " + to_string(inv.bound_generation);
    out += " by boot " + to_string(inv.worker_boot) + " at epoch " + to_string(inv.coordinator_epoch);
    out += " reason: " + inv.reason;
    return out;
}

std::string StateIndexEngine::explain_tombstone(const TombstoneRecord& t) const {
    std::string out = "State tombstone " + to_string(t.tombstone_id) + " for " + to_string(t.state_id);
    out += " floor generation " + to_string(t.floor_generation) + " by boot " + to_string(t.worker_boot);
    out += " reason: " + t.reason;
    return out;
}

std::string StateIndexEngine::explain_supersession(const StateRecord& current, const StateRecord& previous) const {
    return "State " + to_string(current.state_id) + " generation " + to_string(current.state_generation) +
           " supersedes generation " + to_string(previous.state_generation) +
           " (" + to_string(previous.record_id) + " retained as historical)";
}

std::string StateIndexEngine::explain_recovery(const std::string& note) const {
    return "Recovered: " + note +
           ". Live worker authority cleared; physical locations require revalidation.";
}

std::string StateIndexEngine::explain_location(const StateLocation& loc) const {
    std::string out = "Location " + to_string(loc.placement_id) + " node " + to_string(loc.node_id);
    if (loc.device_id) out += " device " + to_string(loc.device_id);
    out += " domain " + std::string(to_string(loc.domain)) + " health " + to_string(loc.health);
    out += " freshness " + to_string(loc.freshness) + " provenance " + to_string(loc.provenance);
    return out;
}

}  // namespace stateindex