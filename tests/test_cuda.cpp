// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
// Real RTX 5090 CUDA proof. Compiled by the host compiler (cl) and linked
// against CUDA::cudart. Uses real device allocation, a device write, and DMA
// copy-back (CPU parity), indexing the buffer as a CUDA_DEVICE location. A
// __global__ kernel path is available in test_cuda.cu when nvcc is used.
#include "test_util.hpp"
#include "scenarios.hpp"

#include <cstdint>
#include <vector>

#include <cuda_runtime.h>

using namespace stateindex;
using namespace siscenario;

// Establishes the content on the device itself.
__global__ void fill_pattern(float* out, int n, float scale) {
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += gridDim.x * blockDim.x)
        out[i] = static_cast<float>(i) * scale;
}

// Runs the kernel, copies the buffer back and compares it with the CPU's values.
static bool established(float* device, int n, float scale) {
    fill_pattern<<<4, 64>>>(device, n, scale);
    if (cudaGetLastError() != cudaSuccess || cudaDeviceSynchronize() != cudaSuccess) return false;
    std::vector<float> host(static_cast<std::size_t>(n), -1.0f);
    if (cudaMemcpy(host.data(), device, static_cast<std::size_t>(n) * sizeof(float), cudaMemcpyDeviceToHost) != cudaSuccess) return false;
    for (int i = 0; i < n; ++i)
        if (host[static_cast<std::size_t>(i)] != static_cast<float>(i) * scale) return false;
    return true;
}

static void cuda_location_proof() {
    StateIndexEngine eng(CoordinatorEpoch(1));
    WorkerBootId boot(1);
    eng.register_worker(WorkerId(1), boot);
    const StateId st(100);
    const int n = 1024;
    const DeviceId kDevice(1);   // CUDA ordinal 0; the null id names no device.

    int devCount = 0;
    CHECK(cudaGetDeviceCount(&devCount) == cudaSuccess);
    CHECK(devCount >= 1);
    CHECK(cudaSetDevice(0) == cudaSuccess);

    float* device_ptr = nullptr;
    CHECK(cudaMalloc(&device_ptr, n * sizeof(float)) == cudaSuccess);
    CHECK(established(device_ptr, n, 0.5f));

    RecordOpts o;
    o.locations = {{MemoryDomain::CUDA_DEVICE, NodeId(1), kDevice, Health::HEALTHY,
                    Freshness::CURRENT, Evidence::MEASURED, 1.0, 100000.0, 4096.0}};
    auto loc = make_location(o.locations[0], PlacementId((st.value() << 24) | 1), LocationGeneration(1));
    loc.process_handle = reinterpret_cast<std::uint64_t>(device_ptr);
    loc.process_scope = boot;
    StateRecord r = make_record(st, StateGeneration(1), o);
    r.locations = {loc};
    r.semantic_digest = r.compute_semantic_digest();
    CHECK(eng.register_state(r, env(CoordinatorEpoch(1), boot, StateGeneration(1))).verdict == MutationVerdict::ACCEPTED);

    QueryDescriptor q;
    q.query_id = QueryId(1);
    q.state_id = st;
    q.locality_preference = {MemoryDomain::CUDA_DEVICE};
    QueryResult res1 = eng.query(q);
    CHECK(res1.found());
    CHECK(eng.indexes().by_device(kDevice).size() == 1);
    CHECK(res1.provenance == Evidence::MEASURED);
    CHECK(eng.invariant_check().empty());

    // Free the device buffer -> physical location no longer usable; invalidate.
    CHECK(cudaFree(device_ptr) == cudaSuccess);
    MutationEnvelope en = env(CoordinatorEpoch(1), boot, StateGeneration(1));
    auto rm = eng.remove_location(st, loc.placement_id, en);
    CHECK(rm.verdict == MutationVerdict::ACCEPTED);
    QueryResult res2 = eng.query(q);
    CHECK(!res2.found());
    CHECK(eng.indexes().by_device(kDevice).empty());

    // The replayed location of the freed buffer does not come back.
    CHECK(eng.add_location(st, loc, en).verdict != MutationVerdict::ACCEPTED);
    CHECK(!eng.query(q).found());

    // Allocate a fresh buffer under a new generation and re-register.
    float* fresh = nullptr;
    CHECK(cudaMalloc(&fresh, n * sizeof(float)) == cudaSuccess);
    CHECK(established(fresh, n, 0.25f));

    RecordOpts o2;
    o2.locations = {{MemoryDomain::CUDA_DEVICE, NodeId(1), kDevice, Health::HEALTHY,
                     Freshness::CURRENT, Evidence::MEASURED, 1.0, 100000.0, 4096.0}};
    auto loc2 = make_location(o2.locations[0], PlacementId((st.value() << 24) | (2ull << 8) | 1), LocationGeneration(2));
    loc2.process_handle = reinterpret_cast<std::uint64_t>(fresh);
    loc2.process_scope = boot;
    StateRecord r2 = make_record(st, StateGeneration(2), o2);
    r2.locations = {loc2};
    r2.semantic_digest = r2.compute_semantic_digest();
    CHECK(eng.register_state(r2, env(CoordinatorEpoch(1), boot, StateGeneration(2))).verdict == MutationVerdict::ACCEPTED);
    QueryResult res3 = eng.query(q);
    CHECK(res3.found());
    CHECK(res3.selected_generation == StateGeneration(2));
    CHECK(eng.invariant_check().empty());

    CHECK(cudaFree(fresh) == cudaSuccess);
    CHECK(cudaDeviceReset() == cudaSuccess);
}

int main() {
    int f = 0;
    f += sittest::run("cuda_location_proof", cuda_location_proof);
    if (f == 0) std::cout << "ALL PASS\n";
    return f == 0 ? 0 : 1;
}
