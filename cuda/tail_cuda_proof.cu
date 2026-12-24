// Tail Governor real-CUDA proof.
// Measures completed host-observed end-to-end latency around real kernels while a
// bounded, deterministic host-side queue delay makes a tail. The governor finds the cause
// and authorizes an intervention, the host carries it out, and fresh evidence shows
// whether the tail has recovered. Host-observed latency is not device execution time.
#include <cuda_runtime.h>
#include "tailgovernor/tailgovernor.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace tailgovernor;

#define CUDA_CHECK(x) do { cudaError_t e = (x); if (e != cudaSuccess) { std::fprintf(stderr, "CUDA error at %s:%d: %s\n", __FILE__, __LINE__, cudaGetErrorString(e)); return false; } } while (0)

__global__ void saxpy(float* out, const float* a, const float* b, float alpha, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) out[i] = alpha * a[i] + b[i];
}

namespace {

constexpr int kElements = 1 << 20;
constexpr int kRequests = 400;
constexpr int kTailEvery = 20;                         // one request in twenty is queued
constexpr std::int64_t kQueueDelayNs = 30'000'000;
constexpr std::int64_t kTargetNs = 15'000'000;         // policy: far above the work, half of the delay

int g_failures = 0;
void check(bool good, const char* what) {
    std::printf("  %s: %s\n", good ? "OK" : "FAIL", what);
    if (!good) ++g_failures;
}

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Device {
    float* a = nullptr; float* b = nullptr; float* out = nullptr;
    std::vector<float> ha, hb, hout;
    std::int64_t queue_bound_ns = kQueueDelayNs;       // what the intervention sets
    std::uint64_t next_request = 0;

    bool open() {
        ha.resize(kElements); hb.resize(kElements); hout.resize(kElements);
        for (int i = 0; i < kElements; ++i) { ha[i] = static_cast<float>(i % 1000); hb[i] = static_cast<float>(i % 77); }
        const std::size_t bytes = kElements * sizeof(float);
        CUDA_CHECK(cudaMalloc(&a, bytes)); CUDA_CHECK(cudaMalloc(&b, bytes)); CUDA_CHECK(cudaMalloc(&out, bytes));
        return true;
    }
    bool close() {
        CUDA_CHECK(cudaFree(a)); CUDA_CHECK(cudaFree(b)); CUDA_CHECK(cudaFree(out));
        return true;
    }
    // H2D, kernel, synchronization and D2H; the result must be the one the CPU computes.
    bool work(float alpha) {
        const std::size_t bytes = kElements * sizeof(float);
        CUDA_CHECK(cudaMemcpy(a, ha.data(), bytes, cudaMemcpyHostToDevice));
        CUDA_CHECK(cudaMemcpy(b, hb.data(), bytes, cudaMemcpyHostToDevice));
        saxpy<<<(kElements + 255) / 256, 256>>>(out, a, b, alpha, kElements);
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaDeviceSynchronize());
        CUDA_CHECK(cudaMemcpy(hout.data(), out, bytes, cudaMemcpyDeviceToHost));
        return true;
    }
    bool correct(float alpha) const {
        for (int i = 0; i < kElements; ++i) if (hout[i] != alpha * ha[i] + hb[i]) return false;
        return true;
    }
    // Serves requests and hands their latency to the governor.
    bool serve(TailGovernor& g) {
        bool taken = true, right = true;
        for (int i = 0; i < kRequests; ++i) {
            const float alpha = static_cast<float>(i % 7 + 1);   // exact in single precision
            RequestLatency r;
            r.request_id = RequestId(++next_request);
            r.worker = WorkerId(1); r.worker_boot = WorkerBootId(1); r.epoch = g.epoch();
            r.service_generation = ServiceGeneration(1); r.workload_generation = WorkloadGeneration(1);
            r.arrival_ns = now_ns();
            if (i % kTailEvery == 0) while (now_ns() - r.arrival_ns < std::min(kQueueDelayNs, queue_bound_ns)) std::this_thread::yield();
            const std::int64_t started = now_ns();
            if (!work(alpha)) return false;
            r.completion_ns = r.publication_ns = r.captured_ns = now_ns();
            r.total_latency = Duration(r.publication_ns - r.arrival_ns);
            r.phases.push_back({Phase::QUEUE_WAIT, Duration(started - r.arrival_ns)});
            r.phases.push_back({Phase::EXECUTION, Duration(r.completion_ns - started)});
            taken = taken && g.ingest(r).ok();
            right = right && correct(alpha);
        }
        check(taken, "every completed request is evidence");
        check(right, "every GPU result matches the CPU");
        return true;
    }
};

double ms(Duration d) { return d.as_millis(); }

bool prove() {
    cudaDeviceProp prop; CUDA_CHECK(cudaGetDeviceProperties(&prop, 0));
    std::printf("CUDA device: %s (sm_%d, CC %d.%d, mem %dMB)\n", prop.name, prop.major * 10 + prop.minor, prop.major, prop.minor, static_cast<int>(prop.totalGlobalMem / (1024 * 1024)));

    GovernorConfig gc; gc.epoch = CoordinatorEpoch(1);
    gc.service = ServiceId(1); gc.service_generation = ServiceGeneration(1);
    gc.workload = WorkloadId(1); gc.workload_generation = WorkloadGeneration(1);
    TailGovernor g(gc);
    TailObjective obj; obj.id = TailObjectiveId(1); obj.generation = TailObjectiveGeneration(1);
    obj.percentile = Percentile(99.0); obj.target = Duration(kTargetNs);
    obj.window.mode = WindowMode::ROLLING_COUNT; obj.window.fixed_count = kRequests; obj.window.max_samples = kRequests;
    obj.freshness = Duration(30'000'000'000LL);
    TailPolicy pol; pol.id = TailPolicyId(1); pol.generation = TailPolicyGeneration(1); pol.name = "cuda"; pol.objectives.push_back(obj);
    check(g.set_policy(pol).ok() && g.register_worker(WorkerId(1), WorkerBootId(1)).ok(), "governor set up");

    Device dev;
    if (!dev.open()) return false;
    for (int i = 0; i < 50; ++i) if (!dev.work(1.0f)) return false;   // module load and first transfers are not the tail

    if (!dev.serve(g)) return false;
    auto decision = g.decide();
    if (!decision) return false;
    const TailEvaluation before = decision->evaluation;
    std::printf("before: p50=%.2fms p99=%.2fms state=%s intervention=%s\n", before.p50 ? ms(*before.p50) : 0.0, ms(before.observed),
        to_string(before.state), to_string(decision->intervention.type));
    check(before.state == TailState::VIOLATING || before.state == TailState::SEVERE, "the queue delay breaches the p99 target");
    check(!before.causes.empty() && before.causes[0].category == TailCauseCategory::QUEUEING, "the governor identifies queueing");
    check(decision->would_act && decision->intervention.type == InterventionType::BOUND_QUEUE_WAIT, "it authorizes a bounded queue wait");
    if (!decision->would_act) return false;
    const InterventionId id = decision->intervention.id;
    check(g.dispatch(id).is_ok(), "the intervention is dispatched");
    dev.queue_bound_ns = 0;   // the host stops queueing
    check(g.acknowledge(id).ok(), "and acknowledged");

    if (!dev.serve(g)) return false;
    const auto after = g.evaluate(TailObjectiveId(1));
    if (!after) return false;
    std::printf("after:  p50=%.2fms p99=%.2fms state=%s\n", after->p50 ? ms(*after->p50) : 0.0, ms(after->observed), to_string(after->state));
    const bool recovered = after->sample_count == static_cast<std::uint64_t>(kRequests) && after->observed <= after->recovered_threshold;
    check(recovered, "fresh evidence shows p99 below the recovery threshold");
    g.record_outcome(id, recovered ? PostOutcome::EFFECTIVE : PostOutcome::INEFFECTIVE);
    check(g.intervention_history().back().status == InterventionStatus::EFFECTIVE, "the outcome is on record");

    // What this process has taken goes back. Other programs use the device as well.
    std::size_t held = 0, freed = 0, total = 0;
    CUDA_CHECK(cudaMemGetInfo(&held, &total));
    if (!dev.close()) return false;
    CUDA_CHECK(cudaMemGetInfo(&freed, &total));
    std::printf("device memory: free %zuMB -> %zuMB\n", held / (1024 * 1024), freed / (1024 * 1024));
    return true;
}

} // namespace

int main() {
    const bool complete = prove();
    const bool ok = complete && g_failures == 0;
    std::printf("CUDA PROOF: %s\n", ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return ok ? 0 : 1;
}
