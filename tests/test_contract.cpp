// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
// Regression tests for the documented contract: which mutations take effect,
// what a query may return, and what a recovered index still knows.
// Run one case with: test_contract --only <case>
#include "test_util.hpp"
#include "scenarios.hpp"
#include "stateindex/protocol.hpp"
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <thread>

using namespace stateindex;
using namespace siscenario;

namespace {

const WorkerBootId kBoot(1);

LocationSpec spec(MemoryDomain domain = MemoryDomain::HOST_MEMORY, std::uint64_t node = 1) {
    return {domain, NodeId(node), DeviceId(), Health::HEALTHY, Freshness::CURRENT, Evidence::SYNTHETIC, 1.0, 1000.0, 1024.0, 0.0, ""};
}
StateLocation place(std::uint64_t placement, std::uint64_t gen = 1, LocationSpec s = spec()) {
    return make_location(s, PlacementId(placement), LocationGeneration(gen));
}
StateRecord record(std::uint64_t state, std::uint64_t gen, std::vector<StateLocation> locations) {
    StateRecord r = make_record(StateId(state), StateGeneration(gen), RecordOpts{});
    r.locations = std::move(locations);
    r.semantic_digest = r.compute_semantic_digest();
    return r;
}

// An index with one live worker.
struct Site {
    StateIndexEngine index{CoordinatorEpoch(1)};
    WorkerBootId boot = kBoot;
    Site() { index.register_worker(WorkerId(1), boot); }
    MutationEnvelope envelope() const { return env(index.epoch(), boot); }
    MutationVerdict add(const StateRecord& r) { return index.register_state(r, envelope()).verdict; }
    bool added(const StateRecord& r) { return add(r) == MutationVerdict::ACCEPTED; }
    bool placed(std::uint64_t state, const StateLocation& l) {
        return index.add_location(StateId(state), l, envelope()).verdict == MutationVerdict::ACCEPTED;
    }
    bool removed(std::uint64_t state, std::uint64_t placement) {
        return index.remove_location(StateId(state), PlacementId(placement), envelope()).verdict == MutationVerdict::ACCEPTED;
    }
    MutationVerdict invalidate(std::uint64_t state, std::uint64_t bound) {
        InvalidationRecord inv;
        inv.state_id = StateId(state);
        inv.bound_generation = StateGeneration(bound);
        return index.invalidate(inv, envelope()).verdict;
    }
    MutationVerdict tombstone(std::uint64_t state, std::uint64_t floor, bool current = true) {
        TombstoneRecord t;
        t.state_id = StateId(state);
        t.floor_generation = StateGeneration(floor);
        t.current = current;
        return index.tombstone(t, envelope()).verdict;
    }
    // A new incarnation of the worker.
    void restart(std::uint64_t boot_number) {
        boot = WorkerBootId(boot_number);
        index.register_worker(WorkerId(1), boot);
    }
};

QueryDescriptor about(std::uint64_t state) {
    QueryDescriptor q;
    q.query_id = QueryId(1);
    q.state_id = StateId(state);
    return q;
}
QueryDescriptor any_kv() {
    QueryDescriptor q;
    q.query_id = QueryId(1);
    q.kind = StateKind::KV_STATE;
    return q;
}
Lifecycle lifecycle(const Site& s, std::uint64_t state, std::uint64_t gen) {
    return s.index.get_record(record_id_of(StateId(state), StateGeneration(gen)))->lifecycle;
}
bool throws(const std::function<void()>& f) {
    try { f(); } catch (const std::exception&) { return true; }
    return false;
}

// A file of its own for one case.
struct File {
    std::filesystem::path path;
    explicit File(const std::string& name) : path("contract_" + name) { clean(); }
    ~File() { clean(); }
    void clean() const { std::error_code ec; std::filesystem::remove_all(path, ec); }
    std::string str() const { return path.string(); }
    std::vector<std::uint8_t> bytes() const {
        std::ifstream f(path, std::ios::binary);
        return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
};
// Puts the header and the checksums of `version` around a payload.
void write_image(const File& f, const std::vector<std::uint8_t>& payload, std::uint16_t version, std::uint16_t reserved = 0) {
    ByteWriter w;
    w.push_u32(0x53494944u);
    w.push_u16(version);
    w.push_u16(reserved);
    w.push_span(ByteSpan(payload));
    w.push_u32(crc32(payload.data(), payload.size()));
    const auto sha = sha256(payload.data(), payload.size());
    w.push_bytes(sha.data(), sha.size());
    std::ofstream out(f.path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(w.data().data()), static_cast<std::streamsize>(w.size()));
}
// The payload that version 1 of the format has for these records.
std::vector<std::uint8_t> payload_v1(const std::vector<StateRecord>& records, std::uint64_t epoch = 1) {
    ByteWriter p;
    p.push_u64(records.size());
    for (const auto& r : records) r.serialize(p);
    p.push_u64(0);
    p.push_u64(0);
    CoordinatorEpoch(epoch).serialize(p);
    p.push_u64(0);
    Accounting().serialize(p);
    return p.data();
}

// ---------------------------------------------------------------- authority
void fresh_incarnation_becomes_current() {
    Site s;
    CHECK(s.added(record(1, 5, {place(1)})));
    s.restart(2);
    CHECK(s.added(record(1, 1, {place(2)})));
    CHECK(s.index.query(about(1)).selected_generation == StateGeneration(1));
    CHECK(lifecycle(s, 1, 5) == Lifecycle::SUPERSEDED);
    CHECK(s.index.invariant_check().empty());
}

void replaced_boot_stays_replaced() {
    Site s;
    s.restart(2);
    s.index.register_worker(WorkerId(1), WorkerBootId(1));
    CHECK(!s.index.authority().is_live(WorkerBootId(1)));
    CHECK(s.index.authority().is_live(WorkerBootId(2)));
    // Nor does another worker get hold of a live incarnation.
    s.index.register_worker(WorkerId(9), WorkerBootId(2));
    MutationEnvelope e = s.envelope();
    e.worker_id = WorkerId(9);
    CHECK(s.index.register_state(record(1, 1, {place(1)}), e).verdict == MutationVerdict::REJECTED_STALE_BOOT);
    CHECK(s.added(record(1, 1, {place(1)})));
}

void generation_is_published_once() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    s.restart(2);
    StateRecord again = record(1, 1, {place(2)});
    again.record_id = StateRecordId(77);
    CHECK(s.add(again) == MutationVerdict::REJECTED_DUPLICATE);
    File f("once.bin");
    s.index.save(f.str());
    StateIndexEngine next;
    CHECK(!throws([&] { next.load(f.str()); }));
}

void envelope_names_the_same_generation() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.index.register_state(record(1, 3, {place(2)}), env(s.index.epoch(), s.boot, StateGeneration(2))).verdict !=
          MutationVerdict::ACCEPTED);
    CHECK(s.added(record(1, 2, {place(3)})));
    // Content of generation 1 is not a location of generation 2.
    const MutationEnvelope late = env(s.index.epoch(), s.boot, StateGeneration(1));
    CHECK(s.index.add_location(StateId(1), place(4), late).verdict != MutationVerdict::ACCEPTED);
    CHECK(s.index.remove_location(StateId(1), PlacementId(3), late).verdict != MutationVerdict::ACCEPTED);
    CHECK_EQ(s.index.locations_of(StateId(1)).size(), 1u);
}

// ------------------------------------------------------------ nothing returns
void invalidated_generation_does_not_return() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.invalidate(1, 3) == MutationVerdict::ACCEPTED);
    CHECK(!s.added(record(1, 2, {place(2)})));
    CHECK(!s.index.query(about(1)).found());
    File f("invalidated.bin");
    s.index.save(f.str());
    Site next;
    next.index.load(f.str());
    next.index.register_worker(WorkerId(1), next.boot);
    CHECK(!next.added(record(1, 3, {place(3)})));
    CHECK(next.added(record(1, 4, {place(4)})));
}

void removed_location_does_not_return() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1), place(2)})));
    CHECK(s.removed(1, 2));
    CHECK(!s.placed(1, place(2)));
    CHECK(!s.added(record(1, 2, {place(2)})));
    File f("removed.bin");
    s.index.save(f.str());
    Site next;
    next.index.load(f.str());
    next.index.register_worker(WorkerId(1), next.boot);
    CHECK(!next.placed(1, place(2)));
    CHECK(next.placed(1, place(2, 2)));
}

void location_generation_always_counts() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1, 5)})));
    CHECK(!s.placed(1, place(1, 5)));
    CHECK(!s.placed(1, place(1, 3)));
    CHECK(!s.placed(1, place(2, 0)));
    CHECK(s.placed(1, place(1, 6)));
    // A late removal of generation 5 leaves generation 6 where it is.
    MutationEnvelope late = s.envelope();
    late.location_generation = LocationGeneration(5);
    CHECK(s.index.remove_location(StateId(1), PlacementId(1), late).verdict != MutationVerdict::ACCEPTED);
    CHECK_EQ(s.index.locations_of(StateId(1)).size(), 1u);
}

void placement_has_one_state() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(!s.added(record(2, 1, {place(1)})));
    CHECK(s.added(record(2, 1, {place(2)})));
    CHECK(!s.placed(2, place(1, 9)));
    CHECK(!s.added(record(3, 1, {place(3), place(3)})));
    // It moves on with its state.
    CHECK(s.added(record(1, 2, {place(1, 2)})));
    CHECK(s.index.indexes().location_owner(PlacementId(1)) == record_id_of(StateId(1), StateGeneration(2)));
    CHECK(s.index.invariant_check().empty());
}

void meaningless_requests_are_refused() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.tombstone(1, 0) != MutationVerdict::ACCEPTED);
    CHECK(s.invalidate(2, 0) != MutationVerdict::ACCEPTED);
    CHECK(!s.added(record(0, 1, {place(5)})));
    StateRecord dead = record(3, 1, {place(3)});
    dead.lifecycle = Lifecycle::TOMBSTONED;
    CHECK(!s.added(dead));
    StateLocation odd = place(4);
    odd.retrieval.expected_latency_ms = std::nan("");
    CHECK(!s.added(record(4, 1, {odd})));
    CHECK(!s.placed(1, odd));
}

void every_tombstone_takes_effect() {
    Site s;
    CHECK(s.added(record(1, 2, {place(1)})));
    CHECK(s.tombstone(1, 2, false) == MutationVerdict::ACCEPTED);
    CHECK(!s.index.query(about(1)).found());
    CHECK(s.tombstone(1, 2) == MutationVerdict::REJECTED_DUPLICATE);
    CHECK(s.tombstone(1, 1) == MutationVerdict::REJECTED_NON_MONOTONIC);
    // Tombstoned is final: a later invalidation does not change it.
    CHECK(s.invalidate(1, 2) == MutationVerdict::ACCEPTED);
    CHECK(lifecycle(s, 1, 2) == Lifecycle::TOMBSTONED);
}

void more_locations_than_recoverable() {
    Site s;
    std::vector<StateLocation> many;
    for (std::uint64_t i = 1; i <= kMaxLocationsPerRecord + 1; ++i) many.push_back(place(i));
    CHECK(!s.added(record(1, 1, many)));
    many.pop_back();
    CHECK(s.added(record(1, 1, many)));
    CHECK(!s.placed(1, place(99999)));
}

// -------------------------------------------------------------- availability
void available_needs_a_usable_location() {
    Site s;
    CHECK(s.added(record(1, 1, {})));
    CHECK(lifecycle(s, 1, 1) != Lifecycle::AVAILABLE);
    CHECK(s.index.invariant_check().empty());
    CHECK(s.placed(1, place(1)));
    CHECK(lifecycle(s, 1, 1) == Lifecycle::AVAILABLE);
    CHECK(s.removed(1, 1));
    CHECK(lifecycle(s, 1, 1) != Lifecycle::AVAILABLE);
    CHECK(s.index.indexes().by_lifecycle(Lifecycle::AVAILABLE).empty());
    CHECK(s.index.invariant_check().empty());
}

void accounting_follows_the_records() {
    Site s;
    LocationSpec gpu = spec(MemoryDomain::CUDA_DEVICE);
    CHECK(s.added(record(1, 1, {place(1), place(2, 1, gpu)})));
    CHECK(s.added(record(1, 2, {place(3)})));
    CHECK(s.placed(1, place(3, 2)));
    CHECK(s.placed(1, place(4, 1, gpu)));
    CHECK(s.removed(1, 4));
    s.index.query(about(1));
    s.index.query(any_kv());
    s.index.query(about(9));
    s.restart(2);
    const Accounting& a = s.index.accounting();
    CHECK_EQ(a.logical_states, 1u);
    CHECK_EQ(a.current_states, 1u);
    CHECK_EQ(a.historical_records, 1u);
    CHECK_EQ(a.locations, 3u);
    CHECK_EQ(a.replicas, 3u);
    CHECK_EQ(a.cuda_locations, 1u);
    CHECK_EQ(a.host_locations, 2u);
    CHECK_EQ(a.exact_queries, 2u);
    CHECK_EQ(a.predicate_queries, 1u);
    CHECK_EQ(a.query_hits, 2u);
    CHECK_EQ(a.query_misses, 1u);
    CHECK_EQ(a.worker_restarts, 1u);
}

// ------------------------------------------------------------------- queries
void former_generation_is_not_current() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.added(record(1, 2, {place(2)})));
    QueryDescriptor q = about(1);
    q.include_invalidated = true;
    q.generation_rule = GenerationRule::ANY;
    const QueryResult r = s.index.query(q);
    CHECK_EQ(r.ranked_candidates.size(), 1u);
    CHECK(r.selected_generation == StateGeneration(2));
}

void stale_record_is_not_a_candidate() {
    Site s;
    StateRecord r = record(1, 1, {place(1)});
    r.lifecycle = Lifecycle::STALE;
    CHECK(s.added(r));
    CHECK(s.index.query(about(1)).outcome == QueryOutcome::STALE_ONLY);
}

void historical_flags_are_honoured() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.added(record(1, 2, {place(2)})));
    CHECK(s.invalidate(1, 2) == MutationVerdict::ACCEPTED);
    QueryDescriptor q = about(1);
    q.historical_only = true;
    CHECK(s.index.query(q).ranked_candidates.empty());
    q.include_invalidated = true;
    CHECK_EQ(s.index.query(q).ranked_candidates.size(), 2u);
}

void as_of_names_the_generation_of_that_time() {
    Site s;
    LocationSpec far = spec(MemoryDomain::SYNTHETIC_REMOTE, 2);
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.added(record(1, 2, {place(2, 1, far)})));
    CHECK(s.added(record(1, 3, {place(3)})));
    QueryDescriptor q = about(1);
    q.generation_rule = GenerationRule::AS_OF;
    q.as_of_generation = StateGeneration(2);
    const QueryResult r = s.index.query_historical(q);
    CHECK_EQ(r.ranked_candidates.size(), 1u);
    CHECK(r.selected_generation == StateGeneration(2));
}

void rule_needs_its_generation() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    QueryDescriptor q = about(1);
    for (const auto rule : {GenerationRule::EXACT, GenerationRule::MINIMUM, GenerationRule::AS_OF}) {
        q.generation_rule = rule;
        CHECK(s.index.query(q).outcome == QueryOutcome::INSUFFICIENT_EVIDENCE);
    }
}

void wildcard_matches_any_state() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    CHECK(s.added(record(2, 1, {place(2)})));
    QueryDescriptor q = about(1);
    q.wildcard_state_id = true;
    CHECK_EQ(s.index.query(q).ranked_candidates.size(), 2u);
}

void requirements_hold_for_one_location() {
    Site s;
    LocationSpec near = spec(), far = spec(MemoryDomain::HOST_MEMORY, 2);
    near.health = Health::DEGRADED;
    near.freshness = Freshness::REVALIDATION_REQUIRED;
    near.latency_ms = 9.0;
    far.latency_ms = 2.0;
    StateLocation a = place(1, 1, near), b = place(2, 1, far);
    b.access_class = AccessClass::REMOTE;
    CHECK(s.added(record(1, 1, {a, b})));
    CHECK(s.index.query(about(1)).selected_placement == PlacementId(1));
    QueryDescriptor q = about(1);
    q.required_health = Health::HEALTHY;
    CHECK(s.index.query(q).selected_placement == PlacementId(2));
    q = about(1);
    q.required_freshness = Freshness::CURRENT;
    CHECK(s.index.query(q).selected_placement == PlacementId(2));
    q = about(1);
    q.max_retrieval_cost = 5.0;
    CHECK(s.index.query(q).selected_placement == PlacementId(2));
    q = about(1);
    q.location_constraint.preferred_access = AccessClass::REMOTE;
    CHECK(s.index.query(q).selected_placement == PlacementId(2));
}

void answer_describes_its_location() {
    Site s;
    LocationSpec old = spec();
    old.freshness = Freshness::REVALIDATION_REQUIRED;
    old.health = Health::DEGRADED;
    CHECK(s.added(record(1, 1, {place(1, 1, old)})));
    const QueryResult r = s.index.query(about(1));
    CHECK(r.freshness == Freshness::REVALIDATION_REQUIRED);
    CHECK(r.health == Health::DEGRADED);
}

void unknown_cost_is_not_free() {
    Site s;
    StateLocation unknown = place(1);
    unknown.retrieval = RetrievalEstimate();
    CHECK(s.added(record(1, 1, {unknown})));
    CHECK(s.added(record(2, 1, {place(2)})));
    CHECK(s.index.query(any_kv()).selected_state_id == StateId(2));
    QueryDescriptor q = about(1);
    q.max_retrieval_cost = 100.0;
    CHECK(s.index.query(q).outcome == QueryOutcome::INSUFFICIENT_EVIDENCE);
}

void small_cost_limit_survives_the_wire() {
    QueryDescriptor q = about(1);
    q.max_retrieval_cost = 0.0004;
    ByteWriter w;
    q.serialize(w);
    ByteReader r(ByteSpan(w.data()));
    CHECK(QueryDescriptor::deserialize(r).max_retrieval_cost > 0.0);
}

void outcome_is_about_the_subject() {
    Site s;
    StateRecord mine = record(1, 1, {place(1)});
    mine.owner_id = OwnerId(5);
    mine.compatibility = CompatibilityRef{CompatibilityId(1), CompatibilityGeneration(1), CompatibilityOutcome::EXACT,
                                          Freshness::CURRENT, Evidence::MEASURED, ""};
    CHECK(s.added(mine));
    QueryDescriptor q = any_kv();
    q.owner_id = OwnerId(6);
    CHECK(s.index.query(q).outcome == QueryOutcome::NOT_FOUND);
    // The current generation decides, not the one it superseded.
    StateRecord next = record(1, 2, {place(2)});
    next.compatibility = CompatibilityRef{CompatibilityId(1), CompatibilityGeneration(2), CompatibilityOutcome::INCOMPATIBLE,
                                          Freshness::CURRENT, Evidence::MEASURED, ""};
    CHECK(s.added(next));
    q = about(1);
    q.compatibility = CompatibilityRequirement::EXACT;
    CHECK(s.index.query(q).outcome == QueryOutcome::INCOMPATIBLE_ONLY);
}

void stale_dependency_makes_ineligible() {
    Site s;
    StateRecord target = record(1, 1, {place(1)});
    target.freshness = Freshness::STALE;
    CHECK(s.added(target));
    StateRecord user = record(2, 1, {place(2)});
    user.dependencies = {DependencyRef{DependencyId(1), DependencyGeneration(1), DependencyKind::STATE, StateId(1), StateGeneration(1), true}};
    CHECK(s.added(user));
    CHECK(!s.index.query(about(2)).found());
}

void stale_compatibility_is_no_evidence() {
    Site s;
    StateRecord r = record(1, 1, {place(1)});
    r.compatibility = CompatibilityRef{CompatibilityId(1), CompatibilityGeneration(1), CompatibilityOutcome::EXACT,
                                       Freshness::STALE, Evidence::MEASURED, ""};
    CHECK(s.added(r));
    QueryDescriptor q = about(1);
    q.compatibility = CompatibilityRequirement::EXACT;
    CHECK(s.index.query(q).outcome == QueryOutcome::INSUFFICIENT_EVIDENCE);
}

void large_ids_are_printed_in_full() {
    CHECK_EQ(to_string(StateId(std::numeric_limits<std::uint64_t>::max())), std::string("18446744073709551615"));
    CHECK_EQ(to_string(StateGeneration(10000000000000000001ull)), std::string("10000000000000000001"));
}

// ------------------------------------------------------------------ recovery
void refused_file_changes_nothing() {
    Site s;
    CHECK(s.added(record(1, 1, {place(1)})));
    File f("refused.bin");
    std::vector<std::uint8_t> payload = payload_v1({record(2, 1, {place(2)})});
    payload.resize(payload.size() - 8);
    write_image(f, payload, 1);
    CHECK(throws([&] { s.index.load(f.str()); }));
    CHECK(s.index.query(about(1)).found());
    CHECK(s.index.authority().is_live(s.boot));
    CHECK(s.index.invariant_check().empty());
}

void malformed_file_is_refused() {
    File f("malformed.bin");
    StateIndexEngine e;
    const std::vector<std::uint8_t> good = payload_v1({record(1, 1, {place(1)})});
    write_image(f, good, 1);
    CHECK(!throws([&] { e.load(f.str()); }));
    CHECK(e.query(about(1)).found());
    std::vector<std::uint8_t> trailing = good;
    trailing.push_back(0);
    write_image(f, trailing, 1);
    CHECK(throws([&] { e.load(f.str()); }));
    write_image(f, good, 1, 7);
    CHECK(throws([&] { e.load(f.str()); }));
    StateRecord undefined = record(1, 1, {place(1)});
    undefined.lifecycle = static_cast<Lifecycle>(200);
    undefined.semantic_digest = undefined.compute_semantic_digest();
    write_image(f, payload_v1({undefined}), 1);
    CHECK(throws([&] { e.load(f.str()); }));
}

void recovery_never_goes_back_an_epoch() {
    Site s;
    s.index.advance_epoch();
    s.index.advance_epoch();
    File f("epoch.bin");
    write_image(f, payload_v1({}, 2), 1);
    const CoordinatorEpoch before = s.index.epoch();
    s.index.load(f.str());
    CHECK(s.index.epoch() > before);
}

void recovered_authority_still_orders() {
    File f("authority.bin");
    Site s;
    CHECK(s.added(record(1, 5, {place(1)})));
    s.index.save(f.str());
    Site next;
    next.index.load(f.str());
    // The same incarnation outlived the coordinator and goes on from there.
    next.index.register_worker(WorkerId(1), next.boot);
    CHECK(next.add(record(1, 3, {place(2)})) == MutationVerdict::REJECTED_GENERATION_REGRESSION);
    CHECK(next.added(record(1, 6, {place(3)})));
}

void same_index_same_file() {
    std::vector<std::vector<std::uint8_t>> files;
    for (const bool ascending : {true, false}) {
        File f(ascending ? "same_a.bin" : "same_b.bin");
        Site s;
        for (std::uint64_t i = 1; i <= 200; ++i) CHECK(s.tombstone(ascending ? i * 97 : (201 - i) * 97, 1) == MutationVerdict::ACCEPTED);
        s.index.save(f.str());
        files.push_back(f.bytes());
    }
    CHECK(files[0] == files[1]);
}

void failed_save_leaves_no_file() {
    File f("occupied");
    std::filesystem::create_directories(f.path / "target" / "full");
    Site s;
    CHECK(throws([&] { s.index.save((f.path / "target").string()); }));
    std::size_t files = 0;
    for (const auto& e : std::filesystem::directory_iterator(f.path)) files += e.is_regular_file() ? 1u : 0u;
    CHECK_EQ(files, 0u);
}

void concurrent_saves_stay_loadable() {
    File f("saves.bin");
    Site a, b;
    CHECK(a.added(record(1, 1, {place(1)})));
    CHECK(b.added(record(1, 1, {place(1)})));
    std::atomic<int> failures{0};
    const auto work = [&](const StateIndexEngine& e) {
        for (int i = 0; i < 40; ++i)
            if (throws([&] { e.save(f.str()); })) ++failures;
    };
    std::thread one([&] { work(a.index); });
    std::thread two([&] { work(b.index); });
    one.join();
    two.join();
    CHECK_EQ(failures.load(), 0);
    StateIndexEngine next;
    CHECK(!throws([&] { next.load(f.str()); }));
}

void oversize_frame_is_not_built() {
    const std::vector<std::uint8_t> payload(kMaxFrameBytes + 1);
    CHECK(throws([&] { (void)encode_frame(MsgKind::QUERY_RESULT, payload); }));
}

struct Case {
    const char* name;
    void (*run)();
};

#define CASE(name) Case{#name, name}
const Case kCases[] = {
    CASE(fresh_incarnation_becomes_current),
    CASE(replaced_boot_stays_replaced),
    CASE(generation_is_published_once),
    CASE(envelope_names_the_same_generation),
    CASE(invalidated_generation_does_not_return),
    CASE(removed_location_does_not_return),
    CASE(location_generation_always_counts),
    CASE(placement_has_one_state),
    CASE(meaningless_requests_are_refused),
    CASE(every_tombstone_takes_effect),
    CASE(more_locations_than_recoverable),
    CASE(available_needs_a_usable_location),
    CASE(accounting_follows_the_records),
    CASE(former_generation_is_not_current),
    CASE(stale_record_is_not_a_candidate),
    CASE(historical_flags_are_honoured),
    CASE(as_of_names_the_generation_of_that_time),
    CASE(rule_needs_its_generation),
    CASE(wildcard_matches_any_state),
    CASE(requirements_hold_for_one_location),
    CASE(answer_describes_its_location),
    CASE(unknown_cost_is_not_free),
    CASE(small_cost_limit_survives_the_wire),
    CASE(outcome_is_about_the_subject),
    CASE(stale_dependency_makes_ineligible),
    CASE(stale_compatibility_is_no_evidence),
    CASE(large_ids_are_printed_in_full),
    CASE(refused_file_changes_nothing),
    CASE(malformed_file_is_refused),
    CASE(recovery_never_goes_back_an_epoch),
    CASE(recovered_authority_still_orders),
    CASE(same_index_same_file),
    CASE(failed_save_leaves_no_file),
    CASE(concurrent_saves_stay_loadable),
    CASE(oversize_frame_is_not_built),
};

}  // namespace

int main(int argc, char** argv) {
    const std::string only = argc == 3 && std::string(argv[1]) == "--only" ? argv[2] : "";
    int failures = 0;
    std::size_t ran = 0;
    for (const auto& c : kCases) {
        if (!only.empty() && only != c.name) continue;
        ++ran;
        failures += sittest::run(c.name, c.run);
    }
    std::cout << ran << " cases, " << failures << " failures\n";
    return ran > 0 && failures == 0 ? 0 : 1;
}
