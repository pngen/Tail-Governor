#include "tailgovernor/governor.hpp"

#include "state_file.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <vector>
#include <mutex>


namespace tailgovernor {
namespace {

// CRC-32 (IEEE) for persistence integrity.
std::uint32_t crc32(const std::uint8_t* data, std::size_t len, std::uint32_t crc = 0xFFFFFFFFu) {
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            std::uint32_t mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

struct GovernorWindowKey {
    TailObjectiveId objective;
    RequestClassId cls;
    bool operator<(const GovernorWindowKey& o) const {
        if (objective != o.objective) return objective < o.objective;
        return cls < o.cls;
    }
    bool operator==(const GovernorWindowKey& o) const {
        return objective == o.objective && cls == o.cls;
    }
};

const std::size_t kPersistMagic = 0x54474F56u;  // TGOV
const std::uint32_t kPersistVersion = 2u;   // version 1 is still loaded
const std::size_t kMaxPersistBytes = 256u * 1024u * 1024u;
const std::uint32_t kMaxObjectives = 8192u;
// How far the clock of a source may be ahead of the governor's.
const std::int64_t kMaxClockSkewNs = 1'000'000'000LL;

struct PercentileSet {
    std::optional<Duration> p50, p95, p99, p999, mean;
    bool p50_suff = false, p95_suff = false, p99_suff = false, p999_suff = false;
    std::uint64_t count = 0;
};

std::optional<Duration> q_aux(const std::vector<Duration>& sorted, Percentile p, std::uint64_t min_samples) {
    if (sorted.size() < min_samples) return std::nullopt;
    auto q = exact_quantile(sorted, p);
    if (!q) return std::nullopt;
    return *q;
}

PercentileSet compute_set(const std::vector<Duration>& sorted) {
    PercentileSet s;
    s.count = static_cast<std::uint64_t>(sorted.size());
    if (sorted.empty()) return s;
    s.p50 = q_aux(sorted, Percentile(50.0), 1u);
    s.p50_suff = s.p50.has_value();
    s.p95 = q_aux(sorted, Percentile(95.0), derived_min_samples(Percentile(95.0)));
    s.p95_suff = s.p95.has_value();
    s.p99 = q_aux(sorted, Percentile(99.0), derived_min_samples(Percentile(99.0)));
    s.p99_suff = s.p99.has_value();
    s.p999 = q_aux(sorted, Percentile(99.9), derived_min_samples(Percentile(99.9)));
    s.p999_suff = s.p999.has_value();
    long double sum = 0.0L;
    for (const auto& d : sorted) sum += static_cast<long double>(d.nanos());
    long double mean = sum / static_cast<long double>(sorted.size());
    s.mean = Duration(static_cast<std::int64_t>(mean));
    return s;
}

void decompose_tail(std::vector<PhaseContribution>& out, std::vector<TailCause>& causes,
                    ObservationWindow& w, std::int64_t now, Duration cutoff, Duration target);
void select_intervention(TailEvaluation& ev, const TailObjective& obj, const ResourceFacts& facts, std::int64_t now);
void build_what_would_change(TailEvaluation& ev, const TailObjective& obj, const ResourceFacts& facts);

Status validate_policy(const TailPolicy& p) {
    const auto bad = [](const char* why) { return Status(StatusCode::INVALID_INPUT, why); };
    if (p.objectives.size() > kMaxObjectives) return bad("too many objectives");
    std::set<TailObjectiveId> ids;
    for (const auto& o : p.objectives) {
        if (!ids.insert(o.id).second) return bad("objective id used twice");
        if (!Percentile::validate(o.percentile.value())) return bad("objective percentile outside (0, 100]");
        if (o.target.nanos() < 0 || o.freshness.nanos() < 0 || o.cool_down.nanos() < 0) return bad("negative objective duration");
        if (!(o.recovery_fraction >= 0.0 && o.recovery_fraction <= 1.0)) return bad("recovery fraction outside [0, 1]");
        const bool counted = o.window.mode == WindowMode::ROLLING_COUNT || o.window.mode == WindowMode::FIXED_RECENT;
        if (o.window.mode < WindowMode::ROLLING_TIME || o.window.mode > WindowMode::FIXED_RECENT) return bad("undefined window mode");
        if (o.window.mode != WindowMode::ROLLING_COUNT && o.window.window_duration.nanos() <= 0) return Status(StatusCode::WINDOW_INVALID, "window without a duration");
        if ((counted && o.window.fixed_count == 0) || o.window.max_samples == 0) return Status(StatusCode::WINDOW_INVALID, "window without room for a sample");
    }
    return Status();
}

// The level of an observed tail, before hysteresis. A violation begins above the target.
TailState classify(Duration observed, Duration target, Duration recovery) {
    if (observed > target) return observed.nanos() / 2 >= target.nanos() ? TailState::SEVERE : TailState::VIOLATING;
    return observed > recovery ? TailState::AT_RISK : TailState::HEALTHY;
}

std::int64_t add_saturated(std::int64_t a, std::int64_t b) { return (Duration(a) + Duration(b)).nanos(); }

// Serializes access to a governor from public operations. Recursive so
// composed public calls (evaluate_all -> evaluate) do not self-deadlock.
#define TG_LOCK() std::lock_guard<std::recursive_mutex> tg_lock_(impl_->mtx)

} // namespace

struct TailGovernor::Impl {
    GovernorConfig cfg;
    std::deque<TailPolicy> policies{TailPolicy{}};   // the last one is current; references to the others stay valid
    const TailPolicy& pol() const { return policies.back(); }
    ResourceFacts facts;
    std::map<WorkerId, WorkerBootId> worker_boots;
    std::map<GovernorWindowKey, ObservationWindow> windows;
    std::map<WorkerId, std::set<WorkerBootId>> replaced_boots;
    std::map<TailObjectiveId, std::size_t> class_windows;   // windows of a single request class
    std::set<RequestId> seen;
    std::deque<RequestId> seen_order;
    std::map<InterventionId, Intervention> interventions;
    std::map<TailObjectiveId, std::int64_t> last_intervention_ns;
    std::map<TailObjectiveId, bool> degraded;               // until a sustained recovery, also across gaps in the evidence
    std::map<TailObjectiveId, int> recover_streak;
    std::map<TailObjectiveId, std::uint64_t> evidence_count;   // samples taken into the window of the objective
    std::map<TailObjectiveId, std::uint64_t> streak_evidence;  // of these, the ones the streak has counted
    std::map<TailObjectiveId, EvaluationId> latest_evaluation;
    std::map<TailObjectiveId, bool> revalidate_needed;
    std::map<InterventionId, PostOutcome> outcomes;
    std::vector<TailEvaluation> evaluations;

    ResourceGeneration resource_gen = ResourceGeneration(0);
    QueueGeneration queue_gen = QueueGeneration(0);
    BatchGeneration batch_gen = BatchGeneration(0);
    RecoveryGeneration recovery_gen = RecoveryGeneration(0);
    TopologyGeneration topology_gen = TopologyGeneration(0);
    EngineIncarnationId engine_inc = EngineIncarnationId(0);
    bool shutting_down = false;
    std::uint64_t next_eval_id = 1;
    std::uint64_t next_int_id = 1;
    std::uint64_t next_dispatch_id = 1;

    // Serializes all public operations. Recursive so internal composition
    // (evaluate_all -> evaluate, decide -> authorize) does not self-deadlock.
    mutable std::recursive_mutex mtx;

    std::int64_t now() const { return cfg.clock ? cfg.clock->now_ns() : 0; }

    const TailObjective* find_objective(TailObjectiveId id) const {
        for (const auto& o : pol().objectives) if (o.id == id) return &o;
        return nullptr;
    }

    ObservationWindow& ensure_window(TailObjectiveId objective, RequestClassId cls) {
        GovernorWindowKey key{objective, cls};
        auto it = windows.find(key);
        if (it != windows.end()) return it->second;
        const TailObjective* obj = find_objective(objective);
        WindowConfig wc;
        if (obj) wc = obj->window;
        auto res = windows.emplace(key, ObservationWindow(wc));
        if (cls != RequestClassId(0)) ++class_windows[objective];
        return res.first->second;
    }

    // Whether evidence of a class gets a window of its own.
    bool keeps_class(const TailObjective& obj, RequestClassId cls) const {
        if (cls == RequestClassId(0)) return false;
        if (obj.class_scope == cls || windows.count(GovernorWindowKey{obj.id, cls})) return true;
        const auto it = class_windows.find(obj.id);
        return (it == class_windows.end() ? 0 : it->second) < cfg.max_classes_per_objective;
    }

    void remember_request(RequestId id) {
        std::uint64_t keep = cfg.max_history;   // and never fewer than a window can hold
        for (const auto& o : pol().objectives) keep = std::max(keep, o.window.capacity());
        seen.insert(id);
        seen_order.push_back(id);
        while (seen_order.size() > keep) { seen.erase(seen_order.front()); seen_order.pop_front(); }
    }

    // Dynamic observations of an earlier epoch, or of an earlier state, are gone.
    void forget_observations() {
        windows.clear();
        class_windows.clear();
        seen.clear();
        seen_order.clear();
        latest_evaluation.clear();
        recover_streak.clear();
        for (const auto& o : pol().objectives) revalidate_needed[o.id] = true;
    }

    static bool open(const Intervention& i) { return !i.is_terminal(); }

    // The authority of what is still open has ended. What was not dispatched is void; of
    // what was dispatched the outcome is not known.
    static void close(std::map<InterventionId, Intervention>& all, std::map<InterventionId, PostOutcome>& results) {
        for (auto& kv : all) {
            Intervention& i = kv.second;
            if (!open(i)) continue;
            const bool dispatched = i.status == InterventionStatus::DISPATCHED || i.status == InterventionStatus::ACKNOWLEDGED;
            i.status = dispatched ? InterventionStatus::OUTCOME_UNKNOWN : InterventionStatus::SUPERSEDED;
            if (dispatched) results[i.id] = PostOutcome::OUTCOME_UNKNOWN;
        }
    }

    // Keeps at most max_history finished interventions, the latest ones.
    void trim_interventions() {
        std::size_t finished = 0;
        for (const auto& kv : interventions) if (!open(kv.second)) ++finished;
        for (auto it = interventions.begin(); finished > cfg.max_history && it != interventions.end();) {
            if (open(it->second)) { ++it; continue; }
            outcomes.erase(it->first);
            it = interventions.erase(it);
            --finished;
        }
    }

    AuthorityContext current_authority(const TailObjective& obj) const {
        AuthorityContext a;
        a.epoch = cfg.epoch;
        a.service = cfg.service;
        a.service_generation = cfg.service_generation;
        a.workload = cfg.workload;
        a.workload_generation = cfg.workload_generation;
        a.policy = pol().id;
        a.policy_generation = pol().generation;
        a.objective = obj.id;
        a.objective_generation = obj.generation;
        a.queue_generation = queue_gen;
        a.batch_generation = batch_gen;
        a.resource_generation = resource_gen;
        a.recovery_generation = recovery_gen;
        a.topology_generation = topology_gen;
        a.engine_incarnation = engine_inc;
        return a;
    }
};

TailGovernor::TailGovernor(GovernorConfig cfg) : impl_(std::make_unique<Impl>()) {
    impl_->cfg = std::move(cfg);
    // Without a clock nothing would ever become stale, expire or cool down.
    if (!impl_->cfg.clock) impl_->cfg.clock = std::make_shared<SystemClock>();
}

TailGovernor::TailGovernor(TailGovernor&&) noexcept = default;
TailGovernor& TailGovernor::operator=(TailGovernor&&) noexcept = default;
TailGovernor::~TailGovernor() = default;

Status TailGovernor::register_worker(WorkerId id, WorkerBootId boot) {
    TG_LOCK();
    if (impl_->shutting_down) return Status(StatusCode::SHUTTING_DOWN, "register during shutdown");
    std::set<WorkerBootId>& replaced = impl_->replaced_boots[id];
    if (replaced.count(boot)) return Status(StatusCode::STALE_AUTHORITY, "worker boot has been replaced");
    const auto it = impl_->worker_boots.find(id);
    if (it != impl_->worker_boots.end() && it->second != boot) replaced.insert(it->second);
    impl_->worker_boots[id] = boot;
    return Status();
}

Status TailGovernor::unregister_worker(WorkerId id) {
    TG_LOCK();
    impl_->worker_boots.erase(id);
    return Status();
}

Status TailGovernor::set_policy(TailPolicy policy) {
    TG_LOCK();
    if (Status s = validate_policy(policy); !s.ok()) return s;
    if (policy.id == impl_->pol().id && policy.generation < impl_->pol().generation)
        return Status(StatusCode::POLICY_SUPERSEDED, "a later generation of the policy is current");
    impl_->policies.push_back(std::move(policy));
    // The evidence stays, under the windows of the new policy.
    impl_->class_windows.clear();
    for (auto it = impl_->windows.begin(); it != impl_->windows.end();) {
        const TailObjective* obj = impl_->find_objective(it->first.objective);
        if (!obj) { it = impl_->windows.erase(it); continue; }
        if (!(it->second.config() == obj->window)) it->second.set_config(obj->window);
        if (it->first.cls != RequestClassId(0)) ++impl_->class_windows[obj->id];
        ++it;
    }
    return Status();
}
const TailPolicy& TailGovernor::policy() const { TG_LOCK(); return impl_->pol(); }

void TailGovernor::advance_epoch() {
    TG_LOCK();
    impl_->cfg.epoch = CoordinatorEpoch(impl_->cfg.epoch.value() + 1);
    impl_->forget_observations();
    Impl::close(impl_->interventions, impl_->outcomes);
}

namespace {
template <typename Generation>
Status advance(Generation& current, Generation next) {
    if (next < current) return Status(StatusCode::STALE_AUTHORITY, "generation must not go back");
    current = next;
    return Status();
}
} // namespace

Status TailGovernor::set_resource_generation(ResourceGeneration g) { TG_LOCK(); return advance(impl_->resource_gen, g); }
Status TailGovernor::set_queue_generation(QueueGeneration g) { TG_LOCK(); return advance(impl_->queue_gen, g); }
Status TailGovernor::set_batch_generation(BatchGeneration g) { TG_LOCK(); return advance(impl_->batch_gen, g); }
Status TailGovernor::set_recovery_generation(RecoveryGeneration g) { TG_LOCK(); return advance(impl_->recovery_gen, g); }
Status TailGovernor::set_topology_generation(TopologyGeneration g) { TG_LOCK(); return advance(impl_->topology_gen, g); }
void TailGovernor::set_engine_incarnation(EngineIncarnationId e) { TG_LOCK(); impl_->engine_inc = e; }

void TailGovernor::set_resource_facts(const ResourceFacts& facts) { TG_LOCK(); impl_->facts = facts; }
ResourceFacts TailGovernor::resource_facts() const { TG_LOCK(); return impl_->facts; }

Status TailGovernor::ingest(const RequestLatency& ev) {
    TG_LOCK();
    if (impl_->shutting_down) return Status(StatusCode::SHUTTING_DOWN, "ingest during shutdown");
    if (ev.epoch != impl_->cfg.epoch)
        return Status(StatusCode::STALE_AUTHORITY, "evidence epoch is not current");
    if (ev.service_generation != impl_->cfg.service_generation)
        return Status(StatusCode::STALE_AUTHORITY, "evidence service generation is stale");
    if (ev.workload_generation != impl_->cfg.workload_generation)
        return Status(StatusCode::STALE_AUTHORITY, "evidence workload generation is stale");
    if ((ev.service && ev.service != impl_->cfg.service) || (ev.workload && ev.workload != impl_->cfg.workload))
        return Status(StatusCode::INVALID_INPUT, "evidence is about another service or workload");
    auto boot_it = impl_->worker_boots.find(ev.worker);
    if (boot_it == impl_->worker_boots.end())
        return Status(StatusCode::STALE_AUTHORITY, "evidence source worker is not registered");
    if (boot_it->second != ev.worker_boot)
        return Status(StatusCode::STALE_AUTHORITY, "evidence source worker boot is stale");
    if (!ev.is_authoritative_completion())
        return Status(StatusCode::INVALID_INPUT, "non-authoritative completion is not valid tail evidence");
    if (impl_->seen.find(ev.request_id) != impl_->seen.end())
        return Status(StatusCode::INVALID_INPUT, "duplicate completion");
    if (!ev.lifecycle_ordered()) return Status(StatusCode::INVALID_INPUT, "lifecycle timestamps out of order");
    if (ev.total_latency.nanos() < 0) return Status(StatusCode::INVALID_INPUT, "negative total latency");
    auto total = ev.total_latency.nanos() > 0 ? Result<Duration>(ev.total_latency) : ev.resolved_total();
    if (!total) return Status(total.error().code, total.error().message);
    // A stated total is what the user saw: publication - arrival, where both are known.
    if (ev.arrival_ns > 0 && *total != Duration(ev.publication_ns - ev.arrival_ns))
        return Status(StatusCode::INVALID_INPUT, "total latency does not match the lifecycle timestamps");
    std::int64_t phase_sum = 0;
    for (const auto& ph : ev.phases) {
        if (ph.phase < Phase::ADMISSION_WAIT || ph.phase > Phase::OTHER) return Status(StatusCode::INVALID_INPUT, "undefined latency phase");
        if (ph.duration.nanos() < 0) return Status(StatusCode::INVALID_INPUT, "negative phase duration");
        if (ph.duration.nanos() > total->nanos() - phase_sum) return Status(StatusCode::INVALID_INPUT, "impossible phase sum exceeds total");
        phase_sum += ph.duration.nanos();
    }
    const std::int64_t captured = ev.captured_ns > 0 ? ev.captured_ns : ev.publication_ns;
    if (captured > add_saturated(impl_->now(), kMaxClockSkewNs)) return Status(StatusCode::INVALID_INPUT, "evidence is dated in the future");
    TailSample s;
    s.latency = *total;
    s.captured_ns = captured;
    s.arrival_ns = ev.arrival_ns;
    for (const auto& ph : ev.phases) s.phases.push_back(ph);
    s.request_class = ev.request_class;
    s.worker_boot = ev.worker_boot;
    s.epoch = ev.epoch;
    s.retry_count = ev.retry_count;
    for (const auto& obj : impl_->pol().objectives) {
        if (!obj.enabled) continue;
        impl_->ensure_window(obj.id, RequestClassId(0)).insert(s);
        if (impl_->keeps_class(obj, ev.request_class)) impl_->ensure_window(obj.id, ev.request_class).insert(s);
        // Fresh current-epoch evidence clears the post-restart revalidation flag of the
        // objectives it is about.
        if (obj.class_scope && *obj.class_scope != RequestClassId(0) && *obj.class_scope != ev.request_class) continue;
        impl_->revalidate_needed[obj.id] = false;
        ++impl_->evidence_count[obj.id];
    }
    impl_->remember_request(ev.request_id);
    return Status();
}

Result<TailEvaluation> TailGovernor::evaluate(const TailObjectiveId& id) {
    TG_LOCK();
    if (impl_->shutting_down) return Result<TailEvaluation>::err(StatusCode::SHUTTING_DOWN, "shutdown");
    const TailObjective* obj = impl_->find_objective(id);
    if (!obj) return Result<TailEvaluation>::err(StatusCode::INVALID_INPUT, "unknown objective");
    if (!obj->enabled) return Result<TailEvaluation>::err(StatusCode::OBJECTIVE_INACTIVE, "objective disabled");
    const std::int64_t now = impl_->now();
    ObservationWindow& w = impl_->ensure_window(obj->id, obj->class_scope.value_or(RequestClassId(0)));
    const std::vector<Duration>& sorted = w.sorted(now);
    TailEvaluation ev;
    ev.id = EvaluationId(impl_->next_eval_id++);
    ev.generation = EvaluationGeneration(impl_->next_eval_id);
    ev.objective = obj->id;
    ev.objective_generation = obj->generation;
    ev.percentile = obj->percentile;
    ev.target = obj->target;
    ev.recovered_threshold = obj->recovery_threshold();
    ev.min_required = obj->effective_min_samples();
    ev.sample_count = w.size();
    ev.window_end_ns = now;
    ev.window_begin_ns = now - obj->window.window_duration.nanos();
    ev.latest_capture_ns = w.latest_captured_ns();
    ev.authority = impl_->current_authority(*obj);
    ev.revalidation_required = impl_->revalidate_needed[obj->id];
    const std::int64_t age = ev.latest_capture_ns == 0 ? 0 : std::max<std::int64_t>(0, now - ev.latest_capture_ns);
    bool stale = false;
    if (obj->freshness.nanos() > 0 && ev.latest_capture_ns > 0 && age > obj->freshness.nanos()) stale = true;
    ev.freshness_age_ms = static_cast<double>(age) / 1.0e6;
    PercentileSet set = compute_set(sorted);
    const std::uint64_t required = obj->effective_min_samples();
    const std::size_t n = sorted.size();
    bool obs_suff = n >= required;
    if (obs_suff) {
        auto q = exact_quantile(sorted, obj->percentile);
        if (q) ev.observed = *q; else obs_suff = false;
    }
    Sufficiency suff;
    if (impl_->revalidate_needed[obj->id]) suff = Sufficiency::STALE;
    else if (stale) suff = Sufficiency::STALE;
    else if (obj->window.capacity() < required) suff = Sufficiency::INSUFFICIENT_WINDOW;   // no evidence can ever suffice
    else if (n == 0 || !obs_suff) suff = Sufficiency::INSUFFICIENT_SAMPLES;
    else suff = Sufficiency::SUFFICIENT;
    ev.sufficiency = suff;
    ev.p50 = set.p50; ev.p95 = set.p95; ev.p999 = set.p999;
    if (obj->percentile == Percentile(95.0)) ev.p99_for_p95 = set.p99;
    ev.amplification = compute_amplification(set.p50, set.p95, set.p99, set.p999, set.mean);
    TailState state;
    if (impl_->revalidate_needed[obj->id]) state = TailState::REVALIDATION_REQUIRED;
    else if (suff == Sufficiency::STALE) state = TailState::STALE;
    else if (suff != Sufficiency::SUFFICIENT) state = TailState::INSUFFICIENT_EVIDENCE;
    else {
        state = classify(ev.observed, obj->target, obj->recovery_threshold());
        bool& degraded = impl_->degraded[obj->id];
        int& streak = impl_->recover_streak[obj->id];
        const std::uint64_t evidence = impl_->evidence_count[obj->id];
        std::uint64_t& counted = impl_->streak_evidence[obj->id];
        if (state != TailState::HEALTHY) {
            degraded = true; streak = 0; counted = evidence;
        } else if (degraded) {
            // Hysteresis: recovery requires a sustained run below the recovery
            // threshold before returning to HEALTHY, so the tail does not flap.
            // Looking at the same evidence again does not prolong the run.
            if (evidence != counted) { ++streak; counted = evidence; }
            if (streak >= 2) { degraded = false; streak = 0; }
            else state = TailState::RECOVERING;
        }
    }
    ev.state = state;
    impl_->latest_evaluation[obj->id] = ev.id;
    decompose_tail(ev.phase_contributions, ev.causes, w, now, ev.observed, ev.target);
    select_intervention(ev, *obj, impl_->facts, now);
    if (state != TailState::VIOLATING && state != TailState::SEVERE && state != TailState::AT_RISK) {
        ev.selected_intervention = InterventionType::NO_ACTION;
        ev.expected_tail_reduction = Duration(0);
        ev.expected_collateral = Duration(0);
    }
    if (impl_->evaluations.size() >= std::max<std::size_t>(1, impl_->cfg.max_history))   // the oldest go, several at a time
        impl_->evaluations.erase(impl_->evaluations.begin(), impl_->evaluations.begin() + static_cast<std::ptrdiff_t>(impl_->evaluations.size() / 8 + 1));
    impl_->evaluations.push_back(ev);
    return Result<TailEvaluation>(std::move(ev));
}

namespace {

void decompose_tail(std::vector<PhaseContribution>& out, std::vector<TailCause>& causes,
                    ObservationWindow& w, std::int64_t now, Duration cutoff, Duration target) {
    const std::vector<TailSample>& samples = w.samples_pruned(now);
    if (samples.empty()) return;
    // Select tail samples: those at/above cutoff, else the slowest handful.
    std::vector<const TailSample*> tail;
    for (const auto& s : samples) if (cutoff.nanos() > 0 && s.latency >= cutoff) tail.push_back(&s);
    if (tail.empty()) {
        // Take the slowest up to 64 samples.
        std::vector<const TailSample*> sorted_c;
        for (const auto& s : samples) sorted_c.push_back(&s);
        std::stable_sort(sorted_c.begin(), sorted_c.end(),
            [](const TailSample* a, const TailSample* b) { return a->latency.nanos() > b->latency.nanos(); });
        std::size_t k = std::min<std::size_t>(64, sorted_c.size());
        tail.assign(sorted_c.begin(), sorted_c.begin() + static_cast<std::ptrdiff_t>(k));
    }
    std::map<Phase, std::int64_t> totals;
    std::int64_t total_latency = 0;
    Phase dominant = Phase::OTHER;
    std::int64_t dominant_ns = -1;
    for (const auto* s : tail) {
        total_latency = add_saturated(total_latency, s->latency.nanos());
        for (const auto& ph : s->phases) {
            std::int64_t& sum = totals[ph.phase];
            sum = add_saturated(sum, ph.duration.nanos());
        }
    }
    // Determine dominant phase deterministically.
    for (const auto& kv : totals) {
        if (kv.second > dominant_ns || (kv.second == dominant_ns && static_cast<int>(kv.first) < static_cast<int>(dominant))) {
            dominant_ns = kv.second; dominant = kv.first;
        }
    }
    // Per-phase contributions.
    if (total_latency > 0) {
        for (const auto& kv : totals) {
            if (kv.second <= 0) continue;
            PhaseContribution pc;
            pc.phase = kv.first;
            pc.total = Duration(kv.second);
            pc.share = static_cast<double>(kv.second) / static_cast<double>(total_latency);
            pc.dominant = (kv.first == dominant);
            out.push_back(pc);
        }
    }
    // Cause classification with explicit attribution.
    if (totals.empty()) {
        TailCause uc; uc.category = TailCauseCategory::UNKNOWN; uc.attribution = Attribution::UNKNOWN_CAUSE;
        uc.confidence = 0.0; uc.evidence = "no phase evidence present";
        causes.push_back(uc);
        return;
    }
    // Confidence: fraction of tail samples whose dominant phase matches dominant.
    std::size_t matching = 0;
    for (const auto* s : tail) {
        Phase dp = s->dominant_phase();
        if (dp == dominant) ++matching;
    }
    double conf = tail.empty() ? 0.0 : static_cast<double>(matching) / static_cast<double>(tail.size());
    // Latency no phase accounts for is evidence too: a phase dominates only when it
    // explains more than what stays unexplained.
    std::int64_t unexplained = total_latency;
    for (const auto& kv : totals) if (kv.first != Phase::OTHER) unexplained -= std::min(unexplained, kv.second);
    TailCause primary;
    primary.excess = cutoff > target ? cutoff - target : Duration(0);
    primary.share = Duration(dominant_ns);
    if (phase_to_cause(dominant) != TailCauseCategory::UNKNOWN && dominant_ns >= unexplained && dominant_ns > 0) {
        primary.category = phase_to_cause(dominant);
        primary.attribution = Attribution::DOMINANT_CONTRIBUTOR;
        primary.confidence = conf;
        primary.evidence = std::string(to_string(dominant)) + " dominates tail samples";
    } else {
        primary.evidence = "most of the tail latency is not explained by a phase";
    }
    causes.push_back(primary);
    for (const auto& kv : totals) {
        if ((kv.first == dominant && primary.attribution == Attribution::DOMINANT_CONTRIBUTOR) || kv.first == Phase::OTHER) continue;
        double share = static_cast<double>(kv.second) / static_cast<double>(total_latency);
        if (share >= 0.20) {
            TailCause sc;
            sc.category = phase_to_cause(kv.first);
            sc.attribution = Attribution::ASSOCIATED_CONTRIBUTOR;
            sc.confidence = share;
            sc.excess = primary.excess;
            sc.share = Duration(kv.second);
            sc.evidence = std::string(to_string(kv.first)) + " is an associated contributor";
            causes.push_back(sc);
        }
    }
}

Infeasibility infeasibility_of(InterventionType t, const ResourceFacts& f) {
    switch (t) {
        case InterventionType::PREEMPT_LOWER_PRIORITY:
            if (!f.preemptible_work) return Infeasibility::NON_PREEMPTIBLE;
            if (!(f.budget_preemptions > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        case InterventionType::WARM_RESIDENCY:
        case InterventionType::PROMOTE_WARM_ENGINE:
            if (!f.engine_available || !f.warm_engine_ready) return Infeasibility::ENGINE_UNAVAILABLE;
            if (!f.memory_headroom) return Infeasibility::CAPACITY_UNAVAILABLE;
            if (!(f.budget_residency_changes > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        case InterventionType::PIN_RESIDENCY:
            if (!f.engine_available) return Infeasibility::ENGINE_UNAVAILABLE;
            if (!f.memory_headroom) return Infeasibility::CAPACITY_UNAVAILABLE;
            if (!(f.budget_residency_changes > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        case InterventionType::RESERVE_CAPACITY:
            if (!f.capacity_available) return Infeasibility::CAPACITY_UNAVAILABLE;
            return Infeasibility::NONE;
        case InterventionType::FAILOVER:
            if (!f.failover_candidate) return Infeasibility::NO_FAILOVER_CANDIDATE;
            if (!(f.budget_failovers > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        case InterventionType::CHANGE_PLACEMENT:
            if (!f.target_compatible) return Infeasibility::INCOMPATIBLE_TARGET;
            return Infeasibility::NONE;
        case InterventionType::REDUCE_BATCH_SIZE:
        case InterventionType::SPLIT_BATCH:
        case InterventionType::DISABLE_BATCH_FOR_CLASS:
            if (!f.batch_above_min) return Infeasibility::BELOW_MIN_BATCH;
            if (!(f.budget_batch_changes > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        case InterventionType::SHED_LOAD:
        case InterventionType::DEFER_LOW_PRIORITY:
            if (f.protected_traffic_present) return Infeasibility::PROTECTED_TRAFFIC;
            if (!(f.budget_load_shedding > 0.0)) return Infeasibility::EXCEEDS_HARD_ECONOMY;
            return Infeasibility::NONE;
        default: return Infeasibility::NONE;
    }
}

double effect_factor(InterventionType t) {
    switch (t) {
        case InterventionType::BOUND_QUEUE_WAIT: return 0.8;
        case InterventionType::QUEUE_SHAPE: return 0.7;
        case InterventionType::LIMIT_QUEUE_DEPTH: return 0.6;
        case InterventionType::QUEUE_REPRIORITIZE: return 0.5;
        case InterventionType::SPLIT_BATCH: return 0.8;
        case InterventionType::REDUCE_BATCH_SIZE: return 0.6;
        case InterventionType::DISABLE_BATCH_FOR_CLASS: return 0.5;
        case InterventionType::WARM_RESIDENCY: return 0.8;
        case InterventionType::PIN_RESIDENCY: return 0.5;
        case InterventionType::PROMOTE_WARM_ENGINE: return 0.7;
        case InterventionType::RESERVE_CAPACITY: return 0.7;
        case InterventionType::RESERVE_BANDWIDTH: return 0.6;
        case InterventionType::PREEMPT_LOWER_PRIORITY: return 0.7;
        case InterventionType::DEFER_LOW_PRIORITY: return 0.4;
        case InterventionType::SHED_LOAD: return 0.5;
        case InterventionType::RECLAIM_MEMORY: return 0.4;
        case InterventionType::CHANGE_PLACEMENT: return 0.6;
        case InterventionType::ACCELERATE_RECOVERY: return 0.7;
        case InterventionType::REPLAN_RECOVERY: return 0.6;
        case InterventionType::FAILOVER: return 0.8;
        case InterventionType::ESCALATE: return 0.3;
        case InterventionType::MANUAL_INTERVENTION_REQUIRED: return 0.2;
        default: return 0.0;
    }
}

std::vector<InterventionType> candidates_for_cause(TailCauseCategory c) {
    switch (c) {
        case TailCauseCategory::QUEUEING: return {InterventionType::BOUND_QUEUE_WAIT, InterventionType::QUEUE_SHAPE, InterventionType::LIMIT_QUEUE_DEPTH, InterventionType::QUEUE_REPRIORITIZE};
        case TailCauseCategory::BATCHING: return {InterventionType::SPLIT_BATCH, InterventionType::REDUCE_BATCH_SIZE, InterventionType::DISABLE_BATCH_FOR_CLASS};
        case TailCauseCategory::COLD_RESIDENCY: return {InterventionType::WARM_RESIDENCY, InterventionType::PIN_RESIDENCY, InterventionType::PROMOTE_WARM_ENGINE};
        case TailCauseCategory::MODEL_OR_STATE_LOAD: return {InterventionType::WARM_RESIDENCY, InterventionType::PROMOTE_WARM_ENGINE, InterventionType::CHANGE_PLACEMENT};
        case TailCauseCategory::TRANSFER: return {InterventionType::RESERVE_BANDWIDTH, InterventionType::CHANGE_PLACEMENT, InterventionType::DEFER_LOW_PRIORITY};
        case TailCauseCategory::MEMORY_PRESSURE: return {InterventionType::RECLAIM_MEMORY, InterventionType::DEFER_LOW_PRIORITY, InterventionType::RESERVE_CAPACITY};
        case TailCauseCategory::RESOURCE_CONTENTION: return {InterventionType::RESERVE_CAPACITY, InterventionType::CHANGE_PLACEMENT, InterventionType::PROMOTE_WARM_ENGINE};
        case TailCauseCategory::EXECUTION_VARIANCE: return {InterventionType::CHANGE_PLACEMENT, InterventionType::RESERVE_CAPACITY, InterventionType::WARM_RESIDENCY};
        case TailCauseCategory::PREEMPTION: return {InterventionType::PREEMPT_LOWER_PRIORITY};
        case TailCauseCategory::RECOVERY: return {InterventionType::ACCELERATE_RECOVERY, InterventionType::REPLAN_RECOVERY, InterventionType::FAILOVER};
        case TailCauseCategory::RETRY: return {InterventionType::DEFER_LOW_PRIORITY, InterventionType::RESERVE_CAPACITY, InterventionType::ESCALATE};
        case TailCauseCategory::BACKEND_STALL: return {InterventionType::CHANGE_PLACEMENT, InterventionType::ACCELERATE_RECOVERY};
        case TailCauseCategory::PUBLICATION_DELAY: return {InterventionType::ESCALATE, InterventionType::MANUAL_INTERVENTION_REQUIRED};
        case TailCauseCategory::CAPACITY_SHORTAGE: return {InterventionType::RESERVE_CAPACITY, InterventionType::SHED_LOAD, InterventionType::DEFER_LOW_PRIORITY};
        case TailCauseCategory::PRIORITY_INVERSION: return {InterventionType::QUEUE_REPRIORITIZE, InterventionType::DEFER_LOW_PRIORITY, InterventionType::PREEMPT_LOWER_PRIORITY};
        case TailCauseCategory::UNKNOWN: return {};
    }
    return {};
}

double collateral_of(InterventionType t) {
    switch (t) {
        case InterventionType::PREEMPT_LOWER_PRIORITY: return 120'000'000.0;
        case InterventionType::SHED_LOAD: return 200'000'000.0;
        case InterventionType::FAILOVER: return 500'000'000.0;
        case InterventionType::RECLAIM_MEMORY: return 40'000'000.0;
        case InterventionType::BOUND_QUEUE_WAIT: return 10'000'000.0;
        case InterventionType::QUEUE_SHAPE: return 8'000'000.0;
        case InterventionType::SPLIT_BATCH: return 30'000'000.0;
        case InterventionType::DEFER_LOW_PRIORITY: return 60'000'000.0;
        default: return 5'000'000.0;
    }
}

void select_intervention(TailEvaluation& ev, const TailObjective& obj, const ResourceFacts& facts, std::int64_t now) {
    (void)now;
    ev.rejected_alternatives.clear();
    TailCauseCategory cause = TailCauseCategory::UNKNOWN;
    for (const auto& c : ev.causes) if (c.attribution == Attribution::DOMINANT_CONTRIBUTOR) { cause = c.category; break; }
    std::vector<InterventionType> cands = candidates_for_cause(cause);
    // With an UNKNOWN cause we do not guess a tail-specific action; the absence of
    // evidence must stay UNKNOWN rather than become a fabricated intervention.
    std::int64_t excess = ev.observed.nanos() - ev.recovered_threshold.nanos();
    if (excess < 0) excess = 0;
    struct Cand { InterventionType type; double eff; double collateral; };
    std::vector<Cand> feasible;
    for (auto t : cands) {
        Infeasibility inf = infeasibility_of(t, facts);
        double eff = effect_factor(t) * static_cast<double>(excess);  // nanoseconds
        double collateral = collateral_of(t);
        if (inf != Infeasibility::NONE) {
            RejectedAlternative ra;
            ra.type = t; ra.reason = inf;
            ra.detail = std::string(to_string(t)) + " rejected: " + to_string(inf);
            ev.rejected_alternatives.push_back(ra);
            if (!ev.binding_hard_constraint.has_value()) {
                if (inf == Infeasibility::VIOLATES_HARD_SLO || inf == Infeasibility::EXCEEDS_HARD_ECONOMY ||
                    inf == Infeasibility::PROTECTED_TRAFFIC || inf == Infeasibility::NON_PREEMPTIBLE ||
                    inf == Infeasibility::ENGINE_UNAVAILABLE || inf == Infeasibility::CAPACITY_UNAVAILABLE ||
                    inf == Infeasibility::NO_FAILOVER_CANDIDATE || inf == Infeasibility::INCOMPATIBLE_TARGET ||
                    inf == Infeasibility::BELOW_MIN_BATCH) {
                    ev.binding_hard_constraint = inf;
                }
            }
        } else {
            feasible.push_back({t, eff, collateral});
        }
    }
    std::stable_sort(feasible.begin(), feasible.end(), [](const Cand& a, const Cand& b) {
        if (a.eff != b.eff) return a.eff > b.eff;
        if (static_cast<int>(a.type) != static_cast<int>(b.type)) return static_cast<int>(a.type) < static_cast<int>(b.type);
        return a.collateral < b.collateral;
    });
    if (!feasible.empty()) {
        ev.selected_intervention = feasible[0].type;
        ev.expected_tail_reduction = Duration(static_cast<std::int64_t>(feasible[0].eff));
        ev.expected_collateral = Duration(static_cast<std::int64_t>(feasible[0].collateral));
        ev.uncertainty = 0.3;
        ev.uncertainty_reason = "modeled estimate, not measured";
        for (std::size_t i = 1; i < feasible.size(); ++i) {
            RejectedAlternative ra;
            ra.type = feasible[i].type; ra.reason = Infeasibility::NONE;
            ra.detail = std::string(to_string(feasible[i].type)) + " rejected: lower modeled effect";
            ev.rejected_alternatives.push_back(ra);
        }
    } else {
        ev.selected_intervention = InterventionType::NO_ACTION;
        if (!ev.binding_hard_constraint.has_value()) ev.uncertainty = 0.5;
        if (ev.uncertainty_reason.empty()) ev.uncertainty_reason = "no feasible intervention";
    }
    build_what_would_change(ev, obj, facts);
}

void build_what_would_change(TailEvaluation& ev, const TailObjective& obj, const ResourceFacts& facts) {
    (void)obj;
    ev.what_would_change.clear();
    auto add = [&ev](WhatWouldChange t, const char* n) { ev.what_would_change.push_back({t, n}); };
    if (ev.observed.nanos() > ev.recovered_threshold.nanos())
        add(WhatWouldChange::P99_BELOW_RECOVERY, "p99/p999 falls below the recovery threshold");
    if (!facts.capacity_available) add(WhatWouldChange::MORE_CAPACITY, "additional capacity appears");
    if (ev.sufficiency == Sufficiency::INSUFFICIENT_SAMPLES || ev.sufficiency == Sufficiency::INSUFFICIENT_WINDOW)
        add(WhatWouldChange::TAIL_SUFFICIENCY_IMPROVES, "sample sufficiency improves");
    if (!ev.p999.has_value()) add(WhatWouldChange::P999_EVIDENCE_FRESH, "p999 evidence becomes fresh");
    for (const auto& c : ev.causes) {
        if (c.category == TailCauseCategory::QUEUEING) add(WhatWouldChange::QUEUE_DEPTH_DROPS, "queue depth drops");
        if (c.category == TailCauseCategory::BATCHING) add(WhatWouldChange::BATCH_WAIT_DISAPPEARS, "batch wait disappears");
        if (c.category == TailCauseCategory::COLD_RESIDENCY) add(WhatWouldChange::WARM_ENGINE_READY, "warm engine becomes ready");
        if (c.category == TailCauseCategory::TRANSFER) add(WhatWouldChange::TRANSFER_PATH_CLEARS, "transfer path clears");
        if (c.category == TailCauseCategory::MEMORY_PRESSURE) add(WhatWouldChange::MEMORY_PRESSURE_FALLS, "memory pressure falls");
    }
    if (!facts.preemptible_work) add(WhatWouldChange::PREEMPTION_SAFE, "candidate preemption becomes safe");
    if (ev.binding_hard_constraint.has_value())
        add(WhatWouldChange::HARD_SLO_BLOCKS, "stronger SLO/cost constraint relaxes");
    if (ev.state == TailState::HEALTHY && !obj.class_scope.has_value())
        add(WhatWouldChange::HIGHER_PRIORITY_CLASS_ARRIVES, "a higher-priority request class arrives");
}


} // namespace

namespace {
struct Writer {
    std::vector<std::uint8_t> buf;
    void u8(std::uint8_t v) { buf.push_back(v); }
    void u32(std::uint32_t v) { for (int i = 0; i < 4; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); }
    void u64(std::uint64_t v) { for (int i = 0; i < 8; ++i) buf.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF)); }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
    void f64(double v) { std::uint64_t b; std::memcpy(&b, &v, 8); u64(b); }
    void str(const std::string& s) { u32(static_cast<std::uint32_t>(s.size())); buf.insert(buf.end(), s.begin(), s.end()); }
    template <typename Tag> void id(Id<Tag> v) { u64(v.value()); }
    template <typename Tag> void opt(const std::optional<Id<Tag>>& v) { u8(v ? 1 : 0); if (v) u64(v->value()); }
};
struct Reader {
    const std::uint8_t* p; std::size_t n; std::size_t pos = 0; bool ok = true;
    bool take(std::size_t k) { if (!ok || k > n - pos) { ok = false; return false; } pos += k; return true; }
    std::uint8_t u8() { if (!take(1)) return 0; return p[pos - 1]; }
    std::uint32_t u32() { if (!take(4)) return 0; std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= (static_cast<std::uint32_t>(p[pos - 4 + i]) << (8 * i)); return v; }
    std::uint64_t u64() { if (!take(8)) return 0; std::uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= (static_cast<std::uint64_t>(p[pos - 8 + i]) << (8 * i)); return v; }
    std::int64_t i64() { return static_cast<std::int64_t>(u64()); }
    double f64() { std::uint64_t b = u64(); double v; std::memcpy(&v, &b, 8); return v; }
    bool flag() { const std::uint8_t v = u8(); if (v > 1) ok = false; return v == 1; }
    std::string str() { const std::uint32_t k = u32(); if (!take(k)) return {}; return std::string(reinterpret_cast<const char*>(p + pos - k), k); }
    // A number of the enumeration, up to its last value.
    template <typename E> E choice(E last) { const std::uint32_t v = u32(); if (v > static_cast<std::uint32_t>(last)) { ok = false; return E{}; } return static_cast<E>(v); }
    // How many items follow, each of at least `least` bytes.
    std::uint32_t count(std::size_t least) { const std::uint32_t v = u32(); if (ok && v > (n - pos) / least) ok = false; return ok ? v : 0; }
    template <typename Tag> void id(Id<Tag>& v) { v = Id<Tag>(u64()); }
    template <typename Tag> void opt(std::optional<Id<Tag>>& v) { v.reset(); if (flag()) v = Id<Tag>(u64()); }
};

// The durable part of a governor.
struct DurableState {
    std::uint64_t epoch = 0;
    TailPolicy policy;
    std::map<InterventionId, Intervention> interventions;
    std::map<InterventionId, PostOutcome> outcomes;
    std::map<TailObjectiveId, std::int64_t> last_intervention_ns;
    std::map<TailObjectiveId, bool> degraded;
    std::uint64_t next_eval_id = 1;
    std::uint64_t next_int_id = 1;
};

// Writes and reads the same fields in the same order.
template <typename Io, typename Authority>
void authority_fields(Io& io, Authority& a) {
    io.id(a.epoch); io.id(a.service); io.id(a.service_generation); io.id(a.workload); io.id(a.workload_generation);
    io.id(a.policy); io.id(a.policy_generation); io.id(a.objective); io.id(a.objective_generation);
    io.opt(a.queue_generation); io.opt(a.batch_generation); io.opt(a.resource_generation); io.opt(a.worker_boot);
    io.opt(a.engine_incarnation); io.opt(a.recovery_generation); io.opt(a.topology_generation);
}
template <typename Economics, typename Field>
void economics_fields(Economics& e, Field field) {
    for (auto* v : {&e.expected_p99_reduction, &e.expected_p999_reduction, &e.p50_p95_impact, &e.throughput_impact, &e.capacity_cost,
                    &e.memory_cost, &e.transfer_cost, &e.displaced_work, &e.fairness_impact, &e.recovery_risk, &e.preemption_resume_cost,
                    &e.expected_effect_duration, &e.uncertainty}) field(*v);
}

std::vector<std::uint8_t> encode(const DurableState& st) {
    Writer w;
    w.u64(st.epoch);
    w.id(st.policy.id); w.id(st.policy.generation); w.str(st.policy.name);
    w.u32(static_cast<std::uint32_t>(st.policy.objectives.size()));
    for (const auto& o : st.policy.objectives) {
        w.id(o.id); w.id(o.generation);
        w.f64(o.percentile.value()); w.i64(o.target.nanos());
        w.u32(static_cast<std::uint32_t>(o.window.mode));
        w.i64(o.window.window_duration.nanos());
        w.u64(o.window.max_samples); w.u64(o.window.fixed_count);
        w.u64(o.min_samples); w.i64(o.freshness.nanos());
        w.u8(o.hard ? 1 : 0); w.f64(o.recovery_fraction);
        w.i64(o.cool_down.nanos());
        w.opt(o.class_scope);
        w.u32(static_cast<std::uint32_t>(static_cast<std::int32_t>(o.priority)));
        w.u8(o.enabled ? 1 : 0);
    }
    w.u32(static_cast<std::uint32_t>(st.interventions.size()));
    for (const auto& kv : st.interventions) {
        const Intervention& inv = kv.second;
        w.id(inv.id); w.id(inv.generation);
        w.u32(static_cast<std::uint32_t>(inv.type));
        w.u32(static_cast<std::uint32_t>(inv.status));
        w.id(inv.objective); w.id(inv.objective_generation);
        w.u32(static_cast<std::uint32_t>(inv.target_cause));
        w.id(inv.target_class);
        w.i64(inv.proposed_at_ns); w.i64(inv.expiry_at_ns); w.i64(inv.estimated_tail_effect.nanos());
        w.u32(static_cast<std::uint32_t>(inv.feasibility));
        w.f64(inv.confidence);
        authority_fields(w, inv.authority);
        economics_fields(inv.economics, [&w](double v) { w.f64(v); });
        w.str(inv.reason);
        w.id(inv.source_evaluation); w.id(inv.source_evaluation_generation);
    }
    w.u32(static_cast<std::uint32_t>(st.outcomes.size()));
    for (const auto& kv : st.outcomes) { w.id(kv.first); w.u32(static_cast<std::uint32_t>(kv.second)); }
    w.u32(static_cast<std::uint32_t>(st.last_intervention_ns.size()));
    for (const auto& kv : st.last_intervention_ns) { w.id(kv.first); w.i64(kv.second); }
    w.u32(static_cast<std::uint32_t>(st.degraded.size()));
    for (const auto& kv : st.degraded) { w.id(kv.first); w.u8(kv.second ? 1 : 0); }
    w.u64(st.next_eval_id); w.u64(st.next_int_id);
    return std::move(w.buf);
}

// Reads a body of version 1 or 2. Nothing of the governor has changed when it is refused.
Status decode(const std::uint8_t* data, std::size_t size, std::uint32_t version, DurableState& st) {
    const auto corrupt = [](const char* why) { return Status(StatusCode::PERSISTENCE_CORRUPT, why); };
    Reader r{data, size, 0, true};
    st.epoch = r.u64();
    r.id(st.policy.id); r.id(st.policy.generation);
    if (version >= 2) st.policy.name = r.str();
    for (std::uint32_t i = r.count(80); r.ok && i > 0; --i) {
        TailObjective o;
        r.id(o.id); r.id(o.generation);
        o.percentile = Percentile(r.f64());
        o.target = Duration(r.i64());
        o.window.mode = r.choice(WindowMode::FIXED_RECENT);
        o.window.window_duration = Duration(r.i64());
        o.window.max_samples = r.u64();
        o.window.fixed_count = r.u64();
        o.min_samples = r.u64();
        o.freshness = Duration(r.i64());
        o.hard = r.flag();
        o.recovery_fraction = r.f64();
        o.cool_down = Duration(r.i64());
        r.opt(o.class_scope);
        o.priority = static_cast<std::int32_t>(r.u32());
        o.enabled = r.flag();
        st.policy.objectives.push_back(o);
    }
    if (!r.ok) return corrupt("damaged objectives");
    if (const Status s = validate_policy(st.policy); !s.ok()) return corrupt(("invalid policy: " + s.message).c_str());
    for (std::uint32_t i = r.count(80); r.ok && i > 0; --i) {
        Intervention inv;
        r.id(inv.id); r.id(inv.generation);
        inv.type = r.choice(InterventionType::MANUAL_INTERVENTION_REQUIRED);
        inv.status = r.choice(InterventionStatus::OUTCOME_UNKNOWN);
        r.id(inv.objective); r.id(inv.objective_generation);
        inv.target_cause = r.choice(TailCauseCategory::UNKNOWN);
        r.id(inv.target_class);
        inv.proposed_at_ns = r.i64();
        inv.expiry_at_ns = r.i64();
        inv.estimated_tail_effect = Duration(r.i64());
        if (version < 2) (void)r.flag();   // repeated what the feasibility says
        inv.feasibility = r.choice(Infeasibility::SHUTTING_DOWN);
        inv.confidence = r.f64();
        if (version >= 2) {
            authority_fields(r, inv.authority);
            economics_fields(inv.economics, [&r](double& v) { v = r.f64(); });
            inv.reason = r.str();
            r.id(inv.source_evaluation); r.id(inv.source_evaluation_generation);
        }
        if (!r.ok || !st.interventions.emplace(inv.id, inv).second) return corrupt("damaged interventions");
        if (version < 2) {   // did not say when an objective was last acted on
            std::int64_t& last = st.last_intervention_ns.emplace(inv.objective, inv.proposed_at_ns).first->second;
            last = std::max(last, inv.proposed_at_ns);
        }
    }
    for (std::uint32_t i = r.count(12); r.ok && i > 0; --i) {
        InterventionId id;
        r.id(id);
        if (!st.outcomes.emplace(id, r.choice(PostOutcome::OUTCOME_UNKNOWN)).second) return corrupt("damaged outcomes");
    }
    if (version < 2) {
        for (std::uint32_t i = r.count(9); r.ok && i > 0; --i) { (void)r.u64(); (void)r.flag(); }   // everything is revalidated
    } else {
        for (std::uint32_t i = r.count(16); r.ok && i > 0; --i) { TailObjectiveId id; r.id(id); st.last_intervention_ns[id] = r.i64(); }
        for (std::uint32_t i = r.count(9); r.ok && i > 0; --i) { TailObjectiveId id; r.id(id); st.degraded[id] = r.flag(); }
    }
    st.next_eval_id = r.u64();
    st.next_int_id = r.u64();
    if (!r.ok) return corrupt("truncated body");
    if (r.pos != r.n) return corrupt("data after the end of the body");
    for (const auto& kv : st.interventions)
        if (kv.first.value() < std::numeric_limits<std::uint64_t>::max()) st.next_int_id = std::max(st.next_int_id, kv.first.value() + 1);
    return Status();
}
} // namespace

Status TailGovernor::save(const std::string& path) const {
    TG_LOCK();
    DurableState st;
    st.epoch = impl_->cfg.epoch.value();
    st.policy = impl_->pol();
    st.interventions = impl_->interventions;
    st.outcomes = impl_->outcomes;
    st.last_intervention_ns = impl_->last_intervention_ns;
    st.degraded = impl_->degraded;
    st.next_eval_id = impl_->next_eval_id;
    st.next_int_id = impl_->next_int_id;
    const std::vector<std::uint8_t> body = encode(st);
    // A state that would not load back must not replace one that does.
    if (body.size() + 20 > kMaxPersistBytes) return Status(StatusCode::RESOURCE_EXHAUSTED, "state too large");
    DurableState back;
    if (const Status s = decode(body.data(), body.size(), kPersistVersion, back); !s.ok()) return Status(StatusCode::INVALID_INPUT, "state would not load back: " + s.message);
    Writer file;
    file.u32(static_cast<std::uint32_t>(kPersistMagic));
    file.u32(kPersistVersion);
    file.u64(static_cast<std::uint64_t>(body.size()));
    file.u32(crc32(body.data(), body.size()));
    file.buf.insert(file.buf.end(), body.begin(), body.end());
    if (const char* failed = state_file::save(path, file.buf)) return Status(StatusCode::PERSISTENCE_CORRUPT, failed);
    return Status();
}

Status TailGovernor::load(const std::string& path) {
    TG_LOCK();
    std::ifstream is(path, std::ios::binary | std::ios::ate);
    if (!is) return Status(StatusCode::PERSISTENCE_CORRUPT, "cannot open state file");
    std::streamsize fsize = is.tellg();
    if (fsize < 20) return Status(StatusCode::PERSISTENCE_CORRUPT, "file too small");
    if (static_cast<std::size_t>(fsize) > kMaxPersistBytes) return Status(StatusCode::PERSISTENCE_CORRUPT, "file too large");
    is.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> file(static_cast<std::size_t>(fsize));
    is.read(reinterpret_cast<char*>(file.data()), fsize);
    if (!is) return Status(StatusCode::PERSISTENCE_CORRUPT, "read failed");

    Reader header{file.data(), 20, 0, true};
    const std::uint32_t magic = header.u32();
    const std::uint32_t version = header.u32();
    const std::uint64_t body_len = header.u64();
    const std::uint32_t stored_crc = header.u32();
    if (magic != kPersistMagic) return Status(StatusCode::PERSISTENCE_CORRUPT, "bad magic");
    if (version < 1 || version > kPersistVersion) return Status(StatusCode::PERSISTENCE_CORRUPT, "unsupported version");
    if (body_len != file.size() - 20) return Status(StatusCode::PERSISTENCE_CORRUPT, "trailing garbage / truncated");
    if (stored_crc != crc32(file.data() + 20, file.size() - 20)) return Status(StatusCode::PERSISTENCE_CORRUPT, "checksum mismatch");
    DurableState st;
    if (Status s = decode(file.data() + 20, file.size() - 20, version, st); !s.ok()) return s;

    // Saved CoordinatorEpoch: the caller chooses the post-restart epoch, but it
    // never falls below the persisted one, so advancing it after a restart moves
    // past every epoch issued before (also across repeated restarts).
    if (st.epoch > impl_->cfg.epoch.value()) impl_->cfg.epoch = CoordinatorEpoch(st.epoch);
    impl_->policies.push_back(std::move(st.policy));
    impl_->interventions = std::move(st.interventions);
    impl_->outcomes = std::move(st.outcomes);
    impl_->last_intervention_ns = std::move(st.last_intervention_ns);
    impl_->degraded = std::move(st.degraded);
    impl_->next_eval_id = std::max(impl_->next_eval_id, st.next_eval_id);
    impl_->next_int_id = std::max(impl_->next_int_id, st.next_int_id);
    // Recovered state is not current: observations are gone and must be published again,
    // and nothing that was open keeps its authority.
    impl_->forget_observations();
    Impl::close(impl_->interventions, impl_->outcomes);
    impl_->trim_interventions();
    return Status();
}

Result<Intervention> TailGovernor::authorize(const Intervention& proposed) {
    TG_LOCK();
    if (impl_->shutting_down) return Result<Intervention>::err(StatusCode::SHUTTING_DOWN, "shutdown");
    if (proposed.type <= InterventionType::NO_ACTION || proposed.type > InterventionType::MANUAL_INTERVENTION_REQUIRED)
        return Result<Intervention>::err(StatusCode::INVALID_INPUT, "not an intervention that can be authorized");
    if (proposed.status != InterventionStatus::PROPOSED) return Result<Intervention>::err(StatusCode::INVALID_INPUT, "must be PROPOSED to authorize");
    const TailObjective* obj = impl_->find_objective(proposed.objective);
    if (!obj || !obj->enabled) return Result<Intervention>::err(StatusCode::OBJECTIVE_INACTIVE, "objective not active");
    AuthorityContext cur = impl_->current_authority(*obj);
    if (!AuthorityContext::same(proposed.authority, cur)) return Result<Intervention>::err(StatusCode::STALE_AUTHORITY, "intervention authority is stale");
    if (proposed.objective_generation != TailObjectiveGeneration(0) && proposed.objective_generation != obj->generation)
        return Result<Intervention>::err(StatusCode::STALE_AUTHORITY, "intervention is for an earlier objective generation");
    if (proposed.source_evaluation != EvaluationId(0) && proposed.source_evaluation != impl_->latest_evaluation[obj->id])
        return Result<Intervention>::err(StatusCode::STALE_EVIDENCE, "a later evaluation of the objective has been made");
    if (proposed.expiry_at_ns > 0 && impl_->now() >= proposed.expiry_at_ns)
        return Result<Intervention>::err(StatusCode::STALE_AUTHORITY, "intervention has expired");
    Infeasibility inf = infeasibility_of(proposed.type, impl_->facts);
    if (inf != Infeasibility::NONE) return Result<Intervention>::err(StatusCode::INTERVENTION_INFEASIBLE, std::string("intervention infeasible: ") + to_string(inf));
    auto it = impl_->last_intervention_ns.find(proposed.objective);
    if (it != impl_->last_intervention_ns.end() && obj->cool_down.nanos() > 0) {
        // After a clock that went back the cooldown starts again; it never waits for the
        // old time to come round.
        if (impl_->now() < it->second) it->second = impl_->now();
        const std::int64_t elapsed = impl_->now() - it->second;
        if (elapsed < obj->cool_down.nanos()) return Result<Intervention>::err(StatusCode::INVALID_INPUT, "intervention cooldown active");
    }
    // A proposal never replaces an intervention already on record (which could
    // revive a cancelled, superseded or completed one).
    if (proposed.id != InterventionId(0) && impl_->interventions.count(proposed.id))
        return Result<Intervention>::err(StatusCode::INVALID_INPUT, "intervention id already exists");
    if (proposed.id.value() == std::numeric_limits<std::uint64_t>::max())
        return Result<Intervention>::err(StatusCode::INVALID_INPUT, "intervention id out of range");
    const std::size_t pending = static_cast<std::size_t>(std::count_if(impl_->interventions.begin(), impl_->interventions.end(),
        [](const auto& kv) { return Impl::open(kv.second); }));
    if (pending >= impl_->cfg.max_pending_interventions)
        return Result<Intervention>::err(StatusCode::RESOURCE_EXHAUSTED, "too many interventions without an outcome");
    Intervention out = proposed;
    out.status = InterventionStatus::AUTHORIZED;
    if (out.id == InterventionId(0)) out.id = InterventionId(impl_->next_int_id++);
    impl_->next_int_id = std::max(impl_->next_int_id, out.id.value() + 1);   // a number is given once
    if (out.generation == InterventionGeneration(0)) out.generation = InterventionGeneration(impl_->next_int_id);
    out.proposed_at_ns = impl_->now();
    impl_->interventions[out.id] = out;
    impl_->last_intervention_ns[out.objective] = impl_->now();
    impl_->trim_interventions();
    return Result<Intervention>(out);
}

Result<Intervention> TailGovernor::dispatch(InterventionId id) {
    TG_LOCK();
    if (impl_->shutting_down) return Result<Intervention>::err(StatusCode::SHUTTING_DOWN, "shutdown");
    auto it = impl_->interventions.find(id);
    if (it == impl_->interventions.end()) return Result<Intervention>::err(StatusCode::INVALID_INPUT, "unknown intervention");
    Intervention& inv = it->second;
    if (inv.status != InterventionStatus::AUTHORIZED) return Result<Intervention>::err(StatusCode::INVALID_INPUT, "must be AUTHORIZED to dispatch");
    if (inv.expiry_at_ns > 0 && impl_->now() >= inv.expiry_at_ns) {
        inv.status = InterventionStatus::EXPIRED;
        return Result<Intervention>::err(StatusCode::STALE_AUTHORITY, "intervention expired before dispatch");
    }
    const TailObjective* obj = impl_->find_objective(inv.objective);
    if (!obj || !obj->enabled) { inv.status = InterventionStatus::FAILED; return Result<Intervention>::err(StatusCode::OBJECTIVE_INACTIVE, "objective no longer active"); }
    AuthorityContext cur = impl_->current_authority(*obj);
    if (!AuthorityContext::same(inv.authority, cur)) {
        inv.status = InterventionStatus::SUPERSEDED;
        return Result<Intervention>::err(StatusCode::STALE_AUTHORITY, "intervention superseded by authority change");
    }
    Infeasibility inf = infeasibility_of(inv.type, impl_->facts);
    if (inf != Infeasibility::NONE) { inv.status = InterventionStatus::FAILED; return Result<Intervention>::err(StatusCode::INTERVENTION_INFEASIBLE, "resources no longer support it"); }
    inv.status = InterventionStatus::DISPATCHED;
    return Result<Intervention>(inv);
}

Status TailGovernor::acknowledge(InterventionId id) {
    TG_LOCK();
    auto it = impl_->interventions.find(id);
    if (it == impl_->interventions.end()) return Status(StatusCode::INVALID_INPUT, "unknown intervention");
    Intervention& inv = it->second;
    if (inv.status != InterventionStatus::DISPATCHED) return Status(StatusCode::INVALID_INPUT, "must be DISPATCHED to acknowledge");
    inv.status = InterventionStatus::ACKNOWLEDGED;
    return Status();
}

PostOutcome TailGovernor::record_outcome(InterventionId id, PostOutcome outcome) {
    TG_LOCK();
    auto it = impl_->interventions.find(id);
    if (it == impl_->interventions.end()) return PostOutcome::OUTCOME_UNKNOWN;
    if (outcome < PostOutcome::EFFECTIVE || outcome > PostOutcome::OUTCOME_UNKNOWN) return PostOutcome::OUTCOME_UNKNOWN;
    Intervention& inv = it->second;
    if (inv.is_terminal()) return PostOutcome::OUTCOME_UNKNOWN;
    // Post-action outcomes exist only for interventions that were dispatched.
    if (inv.status != InterventionStatus::DISPATCHED && inv.status != InterventionStatus::ACKNOWLEDGED)
        return PostOutcome::OUTCOME_UNKNOWN;
    switch (outcome) {
        case PostOutcome::EFFECTIVE: inv.status = InterventionStatus::EFFECTIVE; break;
        case PostOutcome::PARTIALLY_EFFECTIVE: inv.status = InterventionStatus::INEFFECTIVE; break;
        case PostOutcome::INEFFECTIVE: inv.status = InterventionStatus::INEFFECTIVE; break;
        case PostOutcome::WORSENED_TAIL: inv.status = InterventionStatus::INEFFECTIVE; break;
        case PostOutcome::CREATED_SECONDARY_VIOLATION: inv.status = InterventionStatus::FAILED; break;
        case PostOutcome::INSUFFICIENT_POST_ACTION_EVIDENCE: inv.status = InterventionStatus::OUTCOME_UNKNOWN; break;
        case PostOutcome::OUTCOME_UNKNOWN: inv.status = InterventionStatus::OUTCOME_UNKNOWN; break;
    }
    impl_->outcomes[id] = outcome;
    return outcome;
}

Status TailGovernor::cancel(InterventionId id) {
    TG_LOCK();
    auto it = impl_->interventions.find(id);
    if (it == impl_->interventions.end()) return Status(StatusCode::INVALID_INPUT, "unknown intervention");
    Intervention& inv = it->second;
    if (inv.status == InterventionStatus::CANCELLED) return Status();
    if (inv.is_terminal()) return Status(StatusCode::INVALID_INPUT, "intervention is already finished");
    if (inv.status == InterventionStatus::PROPOSED || inv.status == InterventionStatus::AUTHORIZED || inv.status == InterventionStatus::DISPATCHED) {
        inv.status = InterventionStatus::CANCELLED;
        return Status();
    }
    return Status(StatusCode::INVALID_INPUT, "past irreversible cancellation boundary");
}

Status TailGovernor::supersede(InterventionId id, const std::string& reason) {
    TG_LOCK();
    auto it = impl_->interventions.find(id);
    if (it == impl_->interventions.end()) return Status(StatusCode::INVALID_INPUT, "unknown intervention");
    Intervention& inv = it->second;
    if (inv.status == InterventionStatus::SUPERSEDED) return Status();
    if (inv.is_terminal()) return Status(StatusCode::INVALID_INPUT, "intervention is already finished");
    inv.status = InterventionStatus::SUPERSEDED;
    if (!reason.empty()) inv.reason += " (superseded: " + reason + ")";
    return Status();
}

namespace {
TailEvaluation summary_from_window(const TailObjective& obj, ObservationWindow& w, std::int64_t now) {
    TailEvaluation ev;
    ev.objective = obj.id;
    ev.objective_generation = obj.generation;
    ev.percentile = obj.percentile;
    ev.target = obj.target;
    ev.recovered_threshold = obj.recovery_threshold();
    ev.min_required = obj.effective_min_samples();
    ev.window_end_ns = now;
    ev.window_begin_ns = now - obj.window.window_duration.nanos();
    const std::vector<Duration>& sorted = w.sorted(now);   // what has left the window does not count
    ev.sample_count = w.size();
    ev.latest_capture_ns = w.latest_captured_ns();
    if (sorted.empty()) { ev.state = TailState::INSUFFICIENT_EVIDENCE; ev.sufficiency = Sufficiency::INSUFFICIENT_SAMPLES; return ev; }
    auto setq = [&](Percentile p, std::uint64_t minv, std::optional<Duration>& out) {
        if (sorted.size() >= minv) { auto q = exact_quantile(sorted, p); if (q) out = *q; }
    };
    setq(Percentile(50.0), 1u, ev.p50);
    setq(Percentile(95.0), derived_min_samples(Percentile(95.0)), ev.p95);
    setq(Percentile(99.0), derived_min_samples(Percentile(99.0)), ev.p99_for_p95);
    setq(Percentile(99.9), derived_min_samples(Percentile(99.9)), ev.p999);
    std::uint64_t required = obj.effective_min_samples();
    if (sorted.size() >= required) { auto q = exact_quantile(sorted, obj.percentile); if (q) ev.observed = *q; ev.sufficiency = Sufficiency::SUFFICIENT; }
    else { ev.sufficiency = Sufficiency::INSUFFICIENT_SAMPLES; }
    if (ev.sufficiency == Sufficiency::SUFFICIENT) {
        ev.state = classify(ev.observed, obj.target, obj.recovery_threshold());
    } else {
        ev.state = TailState::INSUFFICIENT_EVIDENCE;
    }
    return ev;
}
} // namespace

std::vector<TailEvaluation> TailGovernor::evaluate_all() {
    TG_LOCK();
    std::vector<TailEvaluation> out;
    for (const auto& o : impl_->pol().objectives) {
        if (!o.enabled) continue;
        auto r = evaluate(o.id);
        if (r) out.push_back(*r);
    }
    return out;
}

Result<InterventionDecision> TailGovernor::decide() {
    TG_LOCK();
    if (impl_->shutting_down) return Result<InterventionDecision>::err(StatusCode::SHUTTING_DOWN, "shutdown");
    auto evs = evaluate_all();
    // The binding objective: hard before soft, then the more severe tail, then the higher
    // priority, then the larger excess, and in the end the lower id.
    const auto level = [](const TailEvaluation& ev) {
        return ev.state == TailState::SEVERE ? 3 : ev.state == TailState::VIOLATING ? 2 : ev.state == TailState::AT_RISK ? 1 : 0;
    };
    const TailEvaluation* bind = nullptr;
    const TailObjective* bound = nullptr;
    const auto before = [&](const TailEvaluation& a, const TailObjective& oa, const TailEvaluation& b, const TailObjective& ob) {
        if ((level(a) >= 2) != (level(b) >= 2)) return level(a) > level(b);   // a violation before any risk
        if (oa.hard != ob.hard) return oa.hard;
        if (level(a) != level(b)) return level(a) > level(b);
        if (oa.priority != ob.priority) return oa.priority > ob.priority;
        const Duration ea = a.observed - a.recovered_threshold, eb = b.observed - b.recovered_threshold;
        return ea != eb ? ea > eb : a.objective < b.objective;
    };
    for (const auto& ev : evs) {
        const TailObjective* obj = impl_->find_objective(ev.objective);
        if (level(ev) == 0 || !obj) continue;
        if (!bind || before(ev, *obj, *bind, *bound)) { bind = &ev; bound = obj; }
    }
    InterventionDecision d;
    if (!bind) {
        d.evaluation = evs.empty() ? TailEvaluation{} : evs.front();
        d.would_act = false;
        return Result<InterventionDecision>(std::move(d));
    }
    d.evaluation = *bind;
    // A soft objective advises: its evaluation names the intervention, nothing is authorized.
    if (bound->hard && bind->selected_intervention != InterventionType::NO_ACTION && bind->sufficiency == Sufficiency::SUFFICIENT) {
        Intervention prop;
        prop.type = bind->selected_intervention;
        prop.target_class = bound->class_scope.value_or(RequestClassId(0));
        prop.source_evaluation = bind->id;
        prop.source_evaluation_generation = bind->generation;
        for (const auto& c : bind->causes) if (c.attribution == Attribution::DOMINANT_CONTRIBUTOR) prop.target_cause = c.category;
        prop.objective = bind->objective;
        prop.objective_generation = bind->objective_generation;
        prop.authority = bind->authority;
        prop.estimated_tail_effect = bind->expected_tail_reduction;
        prop.confidence = 1.0 - bind->uncertainty;
        prop.proposed_at_ns = impl_->now();
        prop.expiry_at_ns = add_saturated(impl_->now(), 5'000'000'000LL);
        prop.reason = std::string("governed tail: ") + to_string(prop.type);
        auto ar = authorize(prop);
        if (ar) { d.would_act = true; d.intervention = *ar; d.evaluation.selected_intervention_id = ar->id; }
    }
    for (const auto& ra : bind->rejected_alternatives) {
        if (ra.reason != Infeasibility::NONE) d.infeasible_alternatives.push_back(ra);
        else d.rejected_alternatives.push_back(ra);
    }
    return Result<InterventionDecision>(std::move(d));
}

void TailGovernor::begin_shutdown() { TG_LOCK(); impl_->shutting_down = true; }

std::vector<Intervention> TailGovernor::intervention_history() const {
    TG_LOCK();
    std::vector<Intervention> all;
    for (const auto& kv : impl_->interventions) all.push_back(kv.second);
    return all;
}

std::vector<TailEvaluation> TailGovernor::evaluations() const { TG_LOCK(); return impl_->evaluations; }
CoordinatorEpoch TailGovernor::epoch() const { TG_LOCK(); return impl_->cfg.epoch; }
std::size_t TailGovernor::window_count() const { TG_LOCK(); return impl_->windows.size(); }

std::optional<ObservationWindow> TailGovernor::window_copy(TailObjectiveId objective, RequestClassId cls) const {
    TG_LOCK();
    auto it = impl_->windows.find(GovernorWindowKey{objective, cls});
    if (it == impl_->windows.end()) return std::nullopt;
    return it->second;
}

std::vector<TailEvaluation> TailGovernor::inspect_window(TailObjectiveId objective, RequestClassId cls) {
    TG_LOCK();
    const TailObjective* obj = impl_->find_objective(objective);
    if (!obj) return {};
    auto w = window_copy(objective, cls);
    if (!w) { /* create empty */ w = ObservationWindow(obj->window); }
    std::vector<TailEvaluation> out;
    out.push_back(summary_from_window(*obj, *w, impl_->now()));
    return out;
}

std::string TailExplanation::render_markdown() const {
    std::ostringstream os;
    const TailEvaluation& e = evaluation;
    os << "## Tail Evaluation\n";
    os << "- objective: " << e.objective.to_string() << "\n";
    os << "- percentile: " << e.percentile.value() << "\n";
    os << "- target: " << e.target.to_string() << "\n";
    os << "- observed: " << e.observed.to_string() << "\n";
    os << "- state: " << to_string(e.state) << "\n";
    os << "- sufficiency: " << to_string(e.sufficiency) << "\n";
    os << "- samples: " << e.sample_count << " (min " << e.min_required << ")\n";
    os << "- freshness age (ms): " << e.freshness_age_ms << "\n";
    if (e.amplification.p99_over_p50) os << "- p99/p50: " << *e.amplification.p99_over_p50 << "\n";
    if (e.amplification.p999_over_p50) os << "- p999/p50: " << *e.amplification.p999_over_p50 << "\n";
    os << "- selected intervention: " << to_string(e.selected_intervention) << "\n";
    if (e.binding_hard_constraint) os << "- binding hard constraint: " << to_string(*e.binding_hard_constraint) << "\n";
    os << "- expected tail reduction: " << e.expected_tail_reduction.to_string() << "\n";
    os << "- uncertainty: " << e.uncertainty << "\n";
    os << "- what-would-change:\n";
    for (const auto& w : e.what_would_change) os << "  - " << to_string(w.trigger) << ": " << w.note << "\n";
    return os.str();
}

std::string TailExplanation::render_json() const {
    std::ostringstream os;
    const TailEvaluation& e = evaluation;
    os << "{\"objective\":\"" << e.objective.to_string() << "\",";
    os << "\"percentile\":" << e.percentile.value() << ",";
    os << "\"target_ns\":" << e.target.nanos() << ",";
    os << "\"observed_ns\":" << e.observed.nanos() << ",";
    os << "\"state\":\"" << to_string(e.state) << "\",";
    os << "\"sufficiency\":\"" << to_string(e.sufficiency) << "\",";
    os << "\"samples\":" << e.sample_count << ",\"min_required\":" << e.min_required << ",";
    os << "\"selected_intervention\":\"" << to_string(e.selected_intervention) << "\"}";
    return os.str();
}

} // namespace tailgovernor

