// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "stateindex/stateindex.hpp"
#include "msgs.hpp"
#include "simulate.hpp"

using namespace stateindex;

namespace {

std::uint64_t g_boot = 9000;
std::string g_persist = "state-index.bin";

StateKind parse_kind(const std::string& s) {
    if (s == "kv") return StateKind::KV_STATE;
    if (s == "tensor") return StateKind::TENSOR_STATE;
    if (s == "artifact") return StateKind::MODEL_ARTIFACT;
    if (s == "kernel") return StateKind::COMPILED_KERNEL;
    if (s == "graph") return StateKind::EXECUTION_GRAPH;
    if (s == "checkpoint") return StateKind::CHECKPOINT;
    if (s == "adapter") return StateKind::ADAPTER;
    if (s == "generic") return StateKind::GENERIC_STATE;
    throw std::invalid_argument("unknown kind: " + s + " (kv tensor artifact kernel graph checkpoint adapter generic)");
}

MemoryDomain parse_domain(const std::string& s) {
    if (s == "mem") return MemoryDomain::HOST_MEMORY;
    if (s == "file") return MemoryDomain::LOCAL_FILESYSTEM;
    if (s == "cuda") return MemoryDomain::CUDA_DEVICE;
    if (s == "sync-remote") return MemoryDomain::SYNTHETIC_REMOTE;
    throw std::invalid_argument("unknown domain: " + s + " (mem file cuda sync-remote)");
}

StateLocation make_loc(const StateId& st, const StateGeneration& gen, const std::string& domain,
                       std::uint64_t node, std::uint64_t device) {
    StateLocation l;
    l.placement_id = PlacementId((st.value() << 24) | (gen.value() << 8) | 1);
    l.replica_id = ReplicaId(l.placement_id.value());
    l.node_id = NodeId(node);
    l.device_id = device ? DeviceId(device) : DeviceId();
    l.domain = parse_domain(domain);
    l.backend = l.domain == MemoryDomain::CUDA_DEVICE ? StorageBackend::CUDA
               : l.domain == MemoryDomain::LOCAL_FILESYSTEM ? StorageBackend::FILE : StorageBackend::MEMORY;
    l.tier = StorageTier::HOT;
    l.location_generation = LocationGeneration(gen.value());
    l.placement_generation = PlacementGeneration(gen.value());
    l.replica_generation = ReplicaGeneration(gen.value());
    l.address = "cli://" + std::to_string(l.placement_id.value());
    l.byte_size = 1024;
    l.access_class = l.domain == MemoryDomain::SYNTHETIC_REMOTE ? AccessClass::REMOTE : AccessClass::LOCAL;
    l.health = Health::HEALTHY;
    l.freshness = Freshness::CURRENT;
    // What the user says is reported; nothing was measured here.
    l.provenance = l.domain == MemoryDomain::SYNTHETIC_REMOTE ? Evidence::SYNTHETIC : Evidence::REPORTED;
    l.authority_epoch = CoordinatorEpoch(1);
    l.authority_boot = WorkerBootId(g_boot);
    return l;
}

StateRecord make_rec(const StateId& st, const StateGeneration& gen, const std::string& kind,
                     const std::string& domain, std::uint64_t node, std::uint64_t device) {
    StateRecord r;
    r.record_id = StateRecordId((st.value() << 32) | gen.value());
    r.state_id = st;
    r.state_generation = gen;
    r.record_generation = RecordGeneration(gen.value());
    r.kind = parse_kind(kind);
    r.namespace_id = NamespaceId(1);
    r.owner_id = OwnerId(1);
    r.producer_id = ProducerId(1);
    r.logical_size = 1024;
    r.lifecycle = Lifecycle::AVAILABLE;
    r.freshness = Freshness::CURRENT;
    r.health = Health::HEALTHY;
    r.policy_generation = PolicyGeneration(1);
    r.created_at = 1000; r.updated_at = 1000;
    r.description = "cli record";
    r.locations.push_back(make_loc(st, gen, domain, node, device));
    r.semantic_digest = r.compute_semantic_digest();
    return r;
}

MutationEnvelope env_for(const StateIndexEngine& eng) {
    MutationEnvelope e;
    e.coordinator_epoch = eng.epoch();
    e.worker_boot = WorkerBootId(g_boot);
    e.attempt_generation = AttemptGeneration(1);
    e.dispatch_generation = DispatchGeneration(1);
    return e;
}

void print_record(const StateRecord& r) {
    std::cout << "StateId=" << to_string(r.state_id) << " Gen=" << to_string(r.state_generation)
              << " Kind=" << to_string(r.kind) << " Lifecycle=" << to_string(r.lifecycle)
              << " Freshness=" << to_string(r.freshness) << " Health=" << to_string(r.health)
              << " Compatibility=" << (r.compatibility ? std::string(to_string(r.compatibility->outcome)) : "NONE")
              << " Authority=" << to_string(r.authority_boot) << " Digest=" << r.semantic_digest.substr(0, 16) << "\n";
    for (const auto& l : r.locations)
        std::cout << "  Location=" << to_string(l.placement_id) << " Domain=" << to_string(l.domain)
                  << " Node=" << to_string(l.node_id)
                  << (l.device_id ? " Device=" + to_string(l.device_id) : "")
                  << " Health=" << to_string(l.health) << " Freshness=" << to_string(l.freshness)
                  << " Provenance=" << to_string(l.provenance) << "\n";
}

std::uint64_t number(const std::string& text) {
    std::uint64_t v = 0;
    if (!parse_number(text, v)) throw std::invalid_argument("not a number: " + text);
    return v;
}

// Reports what became of a mutation; an accepted one is kept for the next call.
int settle(StateIndexEngine& eng, const MutationVerdictDetail& v) {
    std::cout << to_string(v.verdict) << " " << v.reason << "\n";
    if (v.verdict != MutationVerdict::ACCEPTED) return 1;
    eng.save(g_persist);
    return 0;
}

}  // namespace

static int benchmark_cmd(const std::string& arg) {
    const std::uint64_t n = arg.empty() ? 10000 : number(arg);
    if (n == 0) throw std::invalid_argument("benchmark needs at least one record");
    StateIndexEngine eng(CoordinatorEpoch(1));
    eng.register_worker(WorkerId(1), WorkerBootId(g_boot));
    // Register n states.
    for (std::uint64_t i = 1; i <= n; ++i) {
        StateRecord r = make_rec(StateId(i), StateGeneration(1), "kv", "mem", 1, 0);
        MutationEnvelope e = env_for(eng); e.state_generation = StateGeneration(1);
        eng.register_state(r, e);
    }
    // Completed-work measurement over a fixed number of exact queries.
    const std::uint64_t q = n;
    const auto t0 = std::chrono::steady_clock::now();
    QueryResult last;
    for (std::uint64_t i = 1; i <= q; ++i) {
        QueryDescriptor d; d.query_id = QueryId(i); d.state_id = StateId(i);
        last = eng.query(d);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    const double ops = static_cast<double>(q) / secs;
    const double ns = secs * 1e9 / static_cast<double>(q);
    std::cout << "records=" << n << " candidate_count=1 threads=1"
              << " ops/s=" << static_cast<std::uint64_t>(ops)
              << " ns/op=" << static_cast<std::uint64_t>(ns)
              << " last_outcome=" << to_string(last.outcome) << "\n";
    return 0;
}

static int run(const std::vector<std::string>& args) {
    const std::string cmd = args.empty() ? "" : args[0];
    const auto arg = [&](std::size_t i) -> const std::string& {
        if (i >= args.size()) throw std::invalid_argument(cmd + ": missing argument " + std::to_string(i));
        return args[i];
    };
    const auto arg_or = [&](std::size_t i, const char* fallback) { return i < args.size() ? args[i] : std::string(fallback); };

    if (cmd == "benchmark") return benchmark_cmd(arg_or(1, ""));
    if (cmd == "simulate") {
#ifdef STATEINDEX_SYNTHETIC_DISTRIBUTED
        return simulate_distributed(std::cout);
#else
        std::cout << "simulate needs a build with STATEINDEX_ENABLE_SYNTHETIC_DISTRIBUTED\n";
        return 1;
#endif
    }

    StateIndexEngine eng(CoordinatorEpoch(1));
    // An index that is there but cannot be read is an error, not an empty index.
    if (cmd != "recover" && std::filesystem::exists(g_persist)) eng.load(g_persist);
    eng.register_worker(WorkerId(1), WorkerBootId(g_boot));
    int rc = 0;

    if (cmd == "add" || cmd == "supersede") {
        const StateId st(number(arg(1)));
        const StateGeneration gen(number(arg(2)));
        const StateRecord r = make_rec(st, gen, arg_or(3, "kv"), arg_or(4, "mem"), number(arg_or(5, "1")), number(arg_or(6, "0")));
        MutationEnvelope e = env_for(eng);
        e.state_generation = gen;
        rc = settle(eng, eng.register_state(r, e));
        if (rc == 0) print_record(*eng.get_record(r.record_id));
    } else if (cmd == "show" || cmd == "query" || cmd == "explain") {
        QueryDescriptor d; d.query_id = QueryId(1); d.state_id = StateId(number(arg(1)));
        const QueryResult res = eng.query(d);
        if (cmd == "explain") {
            std::cout << eng.explain_query(d, res);
        } else {
            std::cout << "outcome=" << to_string(res.outcome) << " candidates=" << res.ranked_candidates.size() << "\n";
            for (const auto& e : res.eliminated)
                std::cout << "  eliminated " << to_string(e.record_id) << ": " << to_string(e.reason) << " (" << e.note << ")\n";
            for (const auto& c : res.ranked_candidates)
                std::cout << "  candidate " << to_string(c.record_id) << " gen " << to_string(c.generation) << ": " << c.summary << "\n";
        }
        if (res.selected_record_id.has_value()) {
            auto rec = eng.get_record(*res.selected_record_id);
            if (rec.has_value()) print_record(*rec);
        }
    } else if (cmd == "query-kind") {
        QueryDescriptor d; d.query_id = QueryId(2); d.kind = parse_kind(arg(1));
        const QueryResult res = eng.query(d);
        std::cout << "outcome=" << to_string(res.outcome) << " candidates=" << res.ranked_candidates.size() << "\n";
        for (const auto& c : res.ranked_candidates)
            if (auto rec = eng.get_record(c.record_id); rec.has_value()) print_record(*rec);
    } else if (cmd == "locations") {
        const StateId st(number(arg(1)));
        const auto locations = eng.locations_of(st);
        if (locations.empty()) std::cout << "state " << to_string(st) << " has no current location\n";
        for (const auto& l : locations) std::cout << eng.explain_location(l) << "\n";
    } else if (cmd == "invalidate") {
        InvalidationRecord inv; inv.invalidation_id = InvalidationId(1);
        inv.state_id = StateId(number(arg(1)));
        inv.bound_generation = StateGeneration(number(arg(2)));
        inv.reason = "command line";
        inv.evidence = Evidence::REPORTED;
        rc = settle(eng, eng.invalidate(inv, env_for(eng)));
    } else if (cmd == "tombstone") {
        TombstoneRecord t; t.tombstone_id = TombstoneId(1);
        t.state_id = StateId(number(arg(1)));
        t.floor_generation = StateGeneration(number(arg(2)));
        t.reason = "command line";
        t.evidence = Evidence::REPORTED;
        rc = settle(eng, eng.tombstone(t, env_for(eng)));
    } else if (cmd == "history") {
        for (const auto& r : eng.history_of(StateId(number(arg(1))))) print_record(r);
    } else if (cmd == "dependencies") {
        for (const auto& d : eng.dependencies_of(StateId(number(arg(1))))) std::cout << d << "\n";
    } else if (cmd == "save") {
        const std::string path = arg_or(1, g_persist.c_str());
        eng.save(path);
        std::cout << "saved to " << path << "\n";
    } else if (cmd == "recover") {
        const std::string path = arg_or(1, g_persist.c_str());
        eng.load(path);
        eng.save(g_persist);
        std::cout << "recovered " << path << " with revalidation required for process-local locations\n";
    } else {
        std::cout << "usage: state-index <add|show|query|query-kind|locations|supersede|invalidate|tombstone|"
                     "history|dependencies|explain|simulate|save|recover|benchmark> [args]\n";
        return 2;
    }
    std::cout << "accounting: " << eng.accounting().summary() << "\n";
    return rc;
}

int main(int argc, char** argv) {
    try {
        return run(std::vector<std::string>(argv + 1, argv + argc));
    } catch (const std::invalid_argument& e) {
        std::cerr << "state-index: " << e.what() << "\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "state-index: " << e.what() << "\n";
        return 1;
    }
}
