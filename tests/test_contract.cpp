// Contract tests: what the governor promises about evidence, quantiles, decisions,
// authority and its durable state. Usage: tg_test_contract [case]
#include "tg_test.hpp"
#include "tg_fixtures.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace tailgovernor;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kBase = 1'000'000'000;
constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kMs = 1'000'000;
const double kNaN = std::numeric_limits<double>::quiet_NaN();

// A governor on a clock of its own with one registered worker.
struct Rig {
    std::shared_ptr<TestClock> clock = std::make_shared<TestClock>(kBase);
    std::unique_ptr<TailGovernor> g;
    std::uint64_t next = 0;

    explicit Rig(std::vector<TailObjective> objectives = {mk_p99_objective(10 * kMs)}, const std::function<void(GovernorConfig&)>& tune = {}) {
        GovernorConfig c = mk_config(kBase);
        c.clock = clock;
        if (tune) tune(c);
        g = std::make_unique<TailGovernor>(c);
        g->set_policy(mk_policy(std::move(objectives)));
        g->register_worker(WorkerId(1), WorkerBootId(1));
    }
    // A request that has just completed.
    RequestLatency request(std::int64_t latency, std::vector<PhaseLatency> phases = {}, RequestClassId cls = RequestClassId(0)) {
        const std::int64_t now = clock->now_ns();
        return mk_req(RequestId(++next), now - latency, now, cls, WorkerId(1), WorkerBootId(1), g->epoch(), 0, std::move(phases));
    }
    std::uint64_t feed(int n, std::int64_t latency, Phase phase = Phase::QUEUE_WAIT, RequestClassId cls = RequestClassId(0)) {
        std::uint64_t taken = 0;
        for (int i = 0; i < n; ++i) taken += g->ingest(request(latency, {{phase, Duration(latency)}}, cls)).ok() ? 1u : 0u;
        return taken;
    }
    TailEvaluation eval(std::uint64_t id = 1) {
        auto r = g->evaluate(TailObjectiveId(id));
        CHECK(r.is_ok());
        return r.is_ok() ? *r : TailEvaluation{};
    }
    Intervention proposal(InterventionType type = InterventionType::QUEUE_SHAPE) {
        Intervention p;
        p.type = type;
        p.objective = TailObjectiveId(1);
        p.objective_generation = TailObjectiveGeneration(1);
        p.authority = eval().authority;
        return p;
    }
    InterventionStatus status(InterventionId id) {
        const std::vector<Intervention> all = g->intervention_history();
        for (const auto& i : all) if (i.id == id) return i.status;
        return InterventionStatus::PROPOSED;
    }
};

bool refused(const std::function<void(TailObjective&)>& change) {
    Rig r;
    TailObjective o = mk_p99_objective(5 * kMs);
    change(o);
    r.g->set_policy(mk_policy({o}, TailPolicyId(1), TailPolicyGeneration(2)));
    return r.g->policy().generation == TailPolicyGeneration(1);
}

// A state file that is gone when the case ends.
struct StateFile {
    explicit StateFile(const std::string& name) : path(name + ".contract.bin") { std::error_code ec; fs::remove_all(path, ec); }
    ~StateFile() { std::error_code ec; fs::remove_all(path, ec); }
    std::string path;
    std::string read() const { std::ifstream in(path, std::ios::binary); return std::string(std::istreambuf_iterator<char>(in), {}); }
    void write(const std::string& bytes) const { std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes; }
};

void put(std::string& s, std::uint64_t v, int bytes) { for (int i = 0; i < bytes; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF)); }
void put_real(std::string& s, double v) { std::uint64_t b; std::memcpy(&b, &v, 8); put(s, b, 8); }
std::string framed(std::uint32_t version, const std::string& body) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const char c : body) {
        crc ^= static_cast<std::uint8_t>(c);
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    std::string f;
    put(f, 0x54474F56u, 4); put(f, version, 4); put(f, body.size(), 8); put(f, crc ^ 0xFFFFFFFFu, 4);
    return f + body;
}
// A state as version 1 wrote it: one objective, one dispatched intervention.
std::string version_one(std::uint32_t intervention_type = 2, double percentile = 99.0) {
    std::string b;
    put(b, 4, 8); put(b, 1, 8); put(b, 3, 8);          // epoch 4, policy 1 generation 3
    put(b, 1, 4);
    put(b, 1, 8); put(b, 1, 8); put_real(b, percentile); put(b, 10 * kMs, 8); put(b, 0, 4); put(b, 5 * kSecond, 8);
    put(b, 1000000, 8); put(b, 1000, 8); put(b, 0, 8); put(b, 2 * kSecond, 8); put(b, 1, 1); put_real(b, 0.9); put(b, 60 * kSecond, 8);
    put(b, 0, 1); put(b, 0, 4); put(b, 1, 1);
    put(b, 1, 4);
    put(b, 7, 8); put(b, 7, 8); put(b, intervention_type, 4); put(b, 2, 4); put(b, 1, 8); put(b, 1, 8); put(b, 0, 4); put(b, 0, 8);
    put(b, kBase, 8); put(b, 0, 8); put(b, 0, 8); put(b, 0, 1); put(b, 0, 4); put_real(b, 0.7);
    put(b, 0, 4);
    put(b, 1, 4); put(b, 1, 8); put(b, 0, 1);
    put(b, 5, 8); put(b, 8, 8);
    return b;
}

} // namespace

// ---- numbers -------------------------------------------------------------------
TEST(p999_of_a_thousand_is_the_999th) {
    std::vector<Duration> v;
    for (int i = 1; i <= 5000; ++i) {
        v.push_back(Duration(i));
        if (i % 1000 == 0) CHECK_EQ(exact_quantile(v, Percentile(99.9))->nanos(), static_cast<std::int64_t>(i - i / 1000));
    }
    CHECK(!exact_quantile(v, Percentile(kNaN)).is_ok());
    CHECK(!exact_quantile(v, Percentile(0.0)).is_ok());
}

TEST(durations_with_a_sign_add_up) {
    CHECK_EQ((Duration(5) + Duration(-1)).nanos(), 4LL);
    CHECK_EQ((Duration(5) - Duration(-3)).nanos(), 8LL);
    CHECK_EQ((Duration(std::numeric_limits<std::int64_t>::max()) + Duration(1)).nanos(), std::numeric_limits<std::int64_t>::max());
    CHECK_EQ((Duration(std::numeric_limits<std::int64_t>::min()) - Duration(1)).nanos(), std::numeric_limits<std::int64_t>::min());
}

TEST(the_most_recent_samples_are_the_latest_captured) {
    ObservationWindow w(WindowConfig{WindowMode::ROLLING_COUNT, Duration(1), 2, 100});
    for (const std::int64_t at : {30, 10, 20}) { TailSample s; s.latency = Duration(at); s.captured_ns = at; w.insert(s); }
    const auto& kept = w.sorted(100);   // the late sample of 10 does not push the one of 30 out
    REQUIRE(kept.size() == 2);
    CHECK_EQ(kept[0].nanos(), 20LL);
    CHECK_EQ(kept[1].nanos(), 30LL);
}

TEST(a_full_window_lets_the_first_captured_go) {
    ObservationWindow w(WindowConfig{WindowMode::ROLLING_TIME, Duration(1000), 1000, 3});
    for (const std::int64_t at : {50, 20, 40, 30, 10}) { TailSample s; s.latency = Duration(at); s.captured_ns = at; w.insert(s); }
    const auto& kept = w.sorted(100);
    REQUIRE(kept.size() == 3);
    CHECK_EQ(kept[0].nanos(), 30LL);
    CHECK_EQ(kept[1].nanos(), 40LL);
    CHECK_EQ(kept[2].nanos(), 50LL);
}

TEST(the_dominant_phase_does_not_depend_on_the_order) {
    TailSample a, b;
    a.phases = {{Phase::TRANSFER, Duration(5)}, {Phase::QUEUE_WAIT, Duration(5)}};
    b.phases = {{Phase::QUEUE_WAIT, Duration(5)}, {Phase::TRANSFER, Duration(5)}};
    CHECK(a.dominant_phase() == Phase::QUEUE_WAIT);
    CHECK(b.dominant_phase() == Phase::QUEUE_WAIT);
}

// ---- policy --------------------------------------------------------------------
TEST(a_malformed_policy_changes_nothing) {
    CHECK(!refused([](TailObjective&) {}));
    CHECK(refused([](TailObjective& o) { o.percentile = Percentile(kNaN); }));
    CHECK(refused([](TailObjective& o) { o.percentile = Percentile(101.0); }));
    CHECK(refused([](TailObjective& o) { o.recovery_fraction = kNaN; }));
    CHECK(refused([](TailObjective& o) { o.target = Duration(-1); }));
    CHECK(refused([](TailObjective& o) { o.window.window_duration = Duration(0); }));
    CHECK(refused([](TailObjective& o) { o.window.mode = WindowMode::ROLLING_COUNT; o.window.fixed_count = 0; }));
    Rig r;
    r.g->set_policy(mk_policy({mk_p99_objective(kMs), mk_p95_objective(kMs, TailObjectiveId(1))}, TailPolicyId(1), TailPolicyGeneration(2)));
    CHECK(r.g->policy().generation == TailPolicyGeneration(1));   // one id for two objectives
}

TEST(an_old_policy_generation_does_not_come_back) {
    Rig r;
    auto a = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok());
    const TailPolicy first = r.g->policy();
    r.g->set_policy(mk_policy({mk_p99_objective(10 * kMs)}, TailPolicyId(1), TailPolicyGeneration(2)));
    r.g->set_policy(first);
    CHECK(r.g->policy().generation == TailPolicyGeneration(2));
    CHECK(!r.g->dispatch(a->id).is_ok());
}

TEST(an_old_runtime_generation_does_not_come_back) {
    Rig r;
    r.g->set_queue_generation(QueueGeneration(1));
    auto a = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok());
    r.g->set_queue_generation(QueueGeneration(2));
    r.g->set_queue_generation(QueueGeneration(1));
    CHECK(!r.g->dispatch(a->id).is_ok());
}

TEST(a_new_policy_brings_its_own_windows) {
    Rig r;
    CHECK_EQ(r.feed(200, 2 * kMs), 200u);
    TailObjective o = mk_p99_objective(10 * kMs);
    o.window.mode = WindowMode::ROLLING_COUNT;
    o.window.fixed_count = 120;
    r.g->set_policy(mk_policy({o}, TailPolicyId(1), TailPolicyGeneration(2)));
    CHECK_EQ(r.eval().sample_count, 120u);
    r.g->set_policy(mk_policy({mk_p99_objective(10 * kMs, TailObjectiveId(9))}, TailPolicyId(1), TailPolicyGeneration(3)));
    CHECK_EQ(r.g->window_count(), 0u);   // of an objective that is gone
}

TEST(a_policy_reference_stays_valid) {
    Rig r;
    const TailPolicy& first = r.g->policy();
    r.g->set_policy(mk_policy({}, TailPolicyId(1), TailPolicyGeneration(2)));
    CHECK_EQ(first.objectives.size(), 1u);
}

// ---- evidence --------------------------------------------------------------------
TEST(a_stated_total_must_match_the_timestamps) {
    Rig r;
    RequestLatency q = r.request(500 * kMs);
    q.total_latency = Duration(kMs);
    CHECK(!r.g->ingest(q).ok());
    q.total_latency = Duration(-1);
    CHECK(!r.g->ingest(q).ok());
    q.total_latency = Duration(0);   // not stated: taken from the timestamps
    CHECK(r.g->ingest(q).ok());
}

TEST(lifecycle_timestamps_follow_one_another) {
    Rig r;
    RequestLatency q = r.request(10 * kMs);
    q.dispatch_ns = q.arrival_ns + 5 * kMs;
    q.execution_start_ns = q.arrival_ns + 2 * kMs;
    CHECK(!r.g->ingest(q).ok());
    q.execution_start_ns = q.arrival_ns + 6 * kMs;
    CHECK(r.g->ingest(q).ok());
}

TEST(evidence_from_the_far_future_is_refused) {
    Rig r;
    RequestLatency q = r.request(kMs);
    q.captured_ns = kBase + 3600 * kSecond;   // would look fresh for an hour
    CHECK(!r.g->ingest(q).ok());
}

TEST(evidence_about_another_service_is_refused) {
    Rig r;
    RequestLatency q = r.request(kMs);
    q.service = ServiceId(2);
    CHECK(!r.g->ingest(q).ok());
    q.service = ServiceId(1);
    CHECK(r.g->ingest(q).ok());
}

TEST(phase_sums_do_not_overflow) {
    Rig r;
    const std::int64_t huge = std::numeric_limits<std::int64_t>::max();
    CHECK(!r.g->ingest(r.request(10 * kMs, {{Phase::QUEUE_WAIT, Duration(5 * kMs)}, {Phase::EXECUTION, Duration(huge)}})).ok());
    CHECK(!r.g->ingest(r.request(10 * kMs, {{static_cast<Phase>(99), Duration(kMs)}})).ok());
}

TEST(a_replaced_worker_boot_does_not_register_again) {
    Rig r;
    CHECK(r.g->register_worker(WorkerId(1), WorkerBootId(2)).ok());
    CHECK(!r.g->register_worker(WorkerId(1), WorkerBootId(1)).ok());
    CHECK_EQ(r.feed(1, kMs), 0u);   // boot 1 stays fenced
    CHECK(r.g->register_worker(WorkerId(1), WorkerBootId(2)).ok());
}

TEST(request_classes_are_bounded) {
    Rig r({mk_p99_objective(10 * kMs)}, [](GovernorConfig& c) { c.max_classes_per_objective = 3; });
    for (std::uint64_t cls = 1; cls <= 50; ++cls) CHECK_EQ(r.feed(1, kMs, Phase::QUEUE_WAIT, RequestClassId(cls)), 1u);
    CHECK_EQ(r.g->window_count(), 4u);
    CHECK_EQ(r.eval().sample_count, 50u);   // every request still counts
}

TEST(evaluations_and_interventions_are_bounded) {
    Rig r({mk_p99_objective(10 * kMs)}, [](GovernorConfig& c) { c.max_history = 10; c.max_pending_interventions = 2; });
    for (int i = 0; i < 40; ++i) (void)r.eval();
    CHECK(r.g->evaluations().size() <= 10);
    CHECK(r.g->evaluations().back().id == EvaluationId(40));
    auto a = r.g->authorize(r.proposal()), b = r.g->authorize(r.proposal());
    CHECK(a.is_ok() && b.is_ok());
    CHECK(!r.g->authorize(r.proposal()).is_ok());
    for (int i = 0; i < 30; ++i) {
        CHECK(r.g->cancel(b->id).ok());
        b = r.g->authorize(r.proposal());
        REQUIRE(b.is_ok());
    }
    CHECK(r.g->intervention_history().size() <= 12);
    CHECK(r.status(a->id) == InterventionStatus::AUTHORIZED);   // the open one is kept
}

// ---- evaluation --------------------------------------------------------------------
TEST(looking_twice_is_not_a_recovery) {
    Rig r;
    r.feed(200, 12 * kMs);
    CHECK(r.eval().state == TailState::VIOLATING);
    r.clock->advance(6 * kSecond);
    r.feed(200, 2 * kMs);
    CHECK(r.eval().state == TailState::RECOVERING);
    CHECK(r.eval().state == TailState::RECOVERING);   // the same evidence
    CHECK(r.eval().state == TailState::RECOVERING);
    r.feed(1, 2 * kMs);
    CHECK(r.eval().state == TailState::HEALTHY);
}

TEST(a_gap_in_the_evidence_is_not_a_recovery) {
    Rig r;
    r.feed(200, 12 * kMs);
    CHECK(r.eval().state == TailState::VIOLATING);
    r.clock->advance(6 * kSecond);
    CHECK(r.eval().state == TailState::INSUFFICIENT_EVIDENCE);
    r.feed(200, 2 * kMs);
    CHECK(r.eval().state == TailState::RECOVERING);
}

TEST(a_tail_at_the_target_meets_it) {
    Rig r;
    r.feed(200, 10 * kMs);
    CHECK(r.eval().state == TailState::AT_RISK);
    Rig above;
    above.feed(200, 10 * kMs + 1);
    CHECK(above.eval().state == TailState::VIOLATING);
}

TEST(a_window_too_small_for_its_percentile_says_so) {
    TailObjective o = mk_p999_objective(10 * kMs, TailObjectiveId(1));
    o.window.mode = WindowMode::ROLLING_COUNT;
    o.window.fixed_count = 200;
    Rig r({o});
    r.feed(500, 50 * kMs);
    CHECK(r.eval().sufficiency == Sufficiency::INSUFFICIENT_WINDOW);
}

TEST(other_classes_do_not_revalidate_an_objective) {
    TailObjective scoped = mk_p99_objective(10 * kMs);
    scoped.class_scope = RequestClassId(5);
    Rig r({scoped});
    r.g->advance_epoch();
    r.feed(10, kMs, Phase::QUEUE_WAIT, RequestClassId(1));
    CHECK(r.eval().state == TailState::REVALIDATION_REQUIRED);
    r.feed(1, kMs, Phase::QUEUE_WAIT, RequestClassId(5));
    CHECK(r.eval().state == TailState::INSUFFICIENT_EVIDENCE);
}

TEST(unexplained_latency_has_no_known_cause) {
    Rig r;
    for (int i = 0; i < 200; ++i) r.g->ingest(r.request(100 * kMs, {{Phase::QUEUE_WAIT, Duration(kMs)}}));   // 99 ms unexplained
    const TailEvaluation e = r.eval();
    REQUIRE(!e.causes.empty());
    CHECK(e.state == TailState::SEVERE);
    CHECK(e.causes[0].category == TailCauseCategory::UNKNOWN);
    CHECK(e.causes[0].attribution == Attribution::UNKNOWN_CAUSE);
    CHECK(e.selected_intervention == InterventionType::NO_ACTION);
}

TEST(the_excess_is_what_lies_above_the_target) {
    Rig r;
    r.feed(200, 12 * kMs);
    const TailEvaluation e = r.eval();
    REQUIRE(!e.causes.empty());
    CHECK_EQ(e.causes[0].excess.nanos(), 2 * kMs);
}

TEST(no_action_expects_no_effect) {
    Rig r;
    r.feed(200, 9'500'000);
    r.clock->advance(3 * kSecond);
    const TailEvaluation e = r.eval();   // stale by now
    CHECK(e.state == TailState::STALE);
    CHECK(e.selected_intervention == InterventionType::NO_ACTION);
    CHECK_EQ(e.expected_tail_reduction.nanos(), 0LL);
    CHECK_EQ(e.expected_collateral.nanos(), 0LL);
}

TEST(a_p95_objective_shows_its_p99) {
    Rig r({mk_p95_objective(10 * kMs, TailObjectiveId(1))});
    r.feed(200, 2 * kMs);
    CHECK(r.eval().p99_for_p95.has_value());
}

TEST(an_inspected_window_counts_what_it_still_holds) {
    Rig r;
    r.feed(200, 2 * kMs);
    r.clock->advance(6 * kSecond);
    const auto seen = r.g->inspect_window(TailObjectiveId(1), RequestClassId(0));
    REQUIRE(seen.size() == 1);
    CHECK_EQ(seen[0].sample_count, 0u);
}

TEST(a_governor_without_a_clock_uses_the_system_clock) {
    GovernorConfig c = mk_config(kBase);
    c.clock = nullptr;
    TailGovernor g(c);
    g.set_policy(mk_policy({mk_p99_objective(10 * kMs)}));
    auto e = g.evaluate(TailObjectiveId(1));
    REQUIRE(e.is_ok());
    CHECK(e->window_end_ns > 0);
}

// ---- feasibility and decision ----------------------------------------------------------
TEST(resource_facts_limit_what_is_feasible) {
    Rig r;
    ResourceFacts f;
    f.warm_engine_ready = true;
    f.engine_available = false;
    r.g->set_resource_facts(f);
    CHECK(!r.g->authorize(r.proposal(InterventionType::WARM_RESIDENCY)).is_ok());
    f.engine_available = true;
    f.memory_headroom = false;
    r.g->set_resource_facts(f);
    CHECK(!r.g->authorize(r.proposal(InterventionType::WARM_RESIDENCY)).is_ok());
    f.memory_headroom = true;
    f.budget_failovers = kNaN;
    r.g->set_resource_facts(f);
    CHECK(!r.g->authorize(r.proposal(InterventionType::FAILOVER)).is_ok());
    CHECK(r.g->authorize(r.proposal(InterventionType::WARM_RESIDENCY)).is_ok());
}

TEST(a_soft_objective_only_advises) {
    TailObjective soft = mk_p99_objective(10 * kMs);
    soft.hard = false;
    Rig r({soft});
    r.feed(200, 12 * kMs);
    auto d = r.g->decide();
    REQUIRE(d.is_ok());
    CHECK(d->evaluation.selected_intervention == InterventionType::BOUND_QUEUE_WAIT);
    CHECK(!d->would_act);
    CHECK(r.g->intervention_history().empty());
}

TEST(a_hard_violation_binds_before_a_soft_one) {
    TailObjective soft = mk_p99_objective(kMs, TailObjectiveId(1)), hard = mk_p99_objective(10 * kMs, TailObjectiveId(2));
    soft.hard = false;
    Rig r({soft, hard});
    r.feed(200, 12 * kMs);
    auto d = r.g->decide();
    REQUIRE(d.is_ok());
    CHECK(d->evaluation.objective == TailObjectiveId(2));
    CHECK(d->would_act);
}

TEST(severity_and_priority_choose_the_binding_objective) {
    // Of two violations of the same severity the one of higher priority binds.
    TailObjective low = mk_p99_objective(9 * kMs, TailObjectiveId(1)), high = mk_p99_objective(10 * kMs, TailObjectiveId(2));
    high.priority = 5;
    Rig r({low, high});
    r.feed(200, 12 * kMs);
    auto d = r.g->decide();
    REQUIRE(d.is_ok());
    CHECK(d->evaluation.objective == TailObjectiveId(2));
    // A severe one binds before it.
    TailObjective severe = mk_p99_objective(5 * kMs, TailObjectiveId(1));
    Rig s({severe, high});
    s.feed(200, 12 * kMs);
    d = s.g->decide();
    REQUIRE(d.is_ok());
    CHECK(d->evaluation.objective == TailObjectiveId(1));
}

TEST(a_decision_names_its_evaluation_and_intervention) {
    Rig r;
    r.feed(200, 12 * kMs);
    auto d = r.g->decide();
    REQUIRE(d.is_ok() && d->would_act);
    CHECK(d->intervention.source_evaluation == d->evaluation.id);
    CHECK(d->evaluation.selected_intervention_id == d->intervention.id);
    Intervention late = d->intervention;   // the same answer after a later evaluation
    late.id = InterventionId(0);
    late.status = InterventionStatus::PROPOSED;
    (void)r.eval();
    CHECK(!r.g->authorize(late).is_ok());
}

// ---- lifecycle --------------------------------------------------------------------------
TEST(an_expired_proposal_is_not_authorized) {
    Rig r;
    Intervention p = r.proposal();
    p.expiry_at_ns = kBase;
    CHECK(!r.g->authorize(p).is_ok());
}

TEST(undefined_interventions_and_outcomes_are_refused) {
    Rig r;
    CHECK(!r.g->authorize(r.proposal(static_cast<InterventionType>(77))).is_ok());
    auto a = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok());
    REQUIRE(r.g->dispatch(a->id).is_ok());
    CHECK(r.g->record_outcome(a->id, static_cast<PostOutcome>(77)) == PostOutcome::OUTCOME_UNKNOWN);
    CHECK(r.status(a->id) == InterventionStatus::DISPATCHED);
}

TEST(a_number_is_given_once) {
    Rig r;
    Intervention p = r.proposal();
    p.id = InterventionId(2);
    REQUIRE(r.g->authorize(p).is_ok());
    CHECK(r.g->cancel(InterventionId(2)).ok());
    for (int i = 0; i < 3; ++i) REQUIRE(r.g->authorize(r.proposal()).is_ok());
    CHECK(r.status(InterventionId(2)) == InterventionStatus::CANCELLED);   // not overwritten
    CHECK_EQ(r.g->intervention_history().size(), 4u);
}

TEST(a_finished_intervention_is_not_cancelled) {
    Rig r;
    auto a = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok());
    REQUIRE(r.g->dispatch(a->id).is_ok());
    CHECK(r.g->record_outcome(a->id, PostOutcome::EFFECTIVE) == PostOutcome::EFFECTIVE);
    CHECK(!r.g->cancel(a->id).ok());
    CHECK(!r.g->supersede(a->id).ok());
}

TEST(an_epoch_change_closes_what_is_open) {
    Rig r;
    auto a = r.g->authorize(r.proposal()), b = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok() && b.is_ok());
    REQUIRE(r.g->dispatch(b->id).is_ok());
    r.g->advance_epoch();
    CHECK(r.g->record_outcome(b->id, PostOutcome::EFFECTIVE) == PostOutcome::OUTCOME_UNKNOWN);
    CHECK(r.status(b->id) == InterventionStatus::OUTCOME_UNKNOWN);
    CHECK(r.status(a->id) == InterventionStatus::SUPERSEDED);
}

TEST(a_clock_that_goes_back_does_not_block_for_ever) {
    TailObjective o = mk_p99_objective(10 * kMs);
    o.cool_down = Duration(kSecond);
    Rig r({o});
    r.clock->set(1000 * kSecond);
    REQUIRE(r.g->authorize(r.proposal()).is_ok());
    r.clock->set(kBase);
    CHECK(!r.g->authorize(r.proposal()).is_ok());   // cools down again
    r.clock->advance(kSecond);
    CHECK(r.g->authorize(r.proposal()).is_ok());
}

TEST(the_history_of_one_governor_is_not_that_of_another) {
    Rig a, b;
    REQUIRE(a.g->authorize(a.proposal()).is_ok());
    const auto& first = a.g->intervention_history();
    const auto& second = b.g->intervention_history();
    CHECK_EQ(first.size(), 1u);
    CHECK_EQ(second.size(), 0u);
}

// ---- durable state ------------------------------------------------------------------------
TEST(a_restart_leaves_no_intervention_open) {
    StateFile file("open");
    Rig r;
    auto a = r.g->authorize(r.proposal()), b = r.g->authorize(r.proposal());
    REQUIRE(a.is_ok() && b.is_ok());
    REQUIRE(r.g->dispatch(b->id).is_ok());
    REQUIRE(r.g->save(file.path).ok());
    REQUIRE(r.g->load(file.path).ok());
    CHECK(!r.g->dispatch(a->id).is_ok());
    CHECK(!r.g->acknowledge(b->id).ok());
    CHECK(r.status(b->id) == InterventionStatus::OUTCOME_UNKNOWN);
}

TEST(loaded_state_does_not_keep_old_samples) {
    StateFile file("samples");
    Rig r;
    r.feed(200, 2 * kMs);
    REQUIRE(r.g->save(file.path).ok());
    REQUIRE(r.g->load(file.path).ok());
    r.feed(1, 2 * kMs);
    CHECK_EQ(r.eval().sample_count, 1u);
}

TEST(a_cooldown_survives_a_restart) {
    StateFile file("cooldown");
    TailObjective o = mk_p99_objective(10 * kMs);
    o.cool_down = Duration(60 * kSecond);
    Rig r({o});
    REQUIRE(r.g->authorize(r.proposal()).is_ok());
    REQUIRE(r.g->save(file.path).ok());
    Rig next({o});
    REQUIRE(next.g->load(file.path).ok());
    next.clock->advance(kSecond);
    CHECK(!next.g->authorize(next.proposal()).is_ok());
    next.clock->advance(60 * kSecond);
    CHECK(next.g->authorize(next.proposal()).is_ok());
}

TEST(a_violation_survives_a_restart) {
    StateFile file("violation");
    Rig r;
    r.feed(200, 12 * kMs);
    CHECK(r.eval().state == TailState::VIOLATING);
    REQUIRE(r.g->save(file.path).ok());
    Rig next;
    REQUIRE(next.g->load(file.path).ok());
    next.feed(200, 2 * kMs);
    CHECK(next.eval().state == TailState::RECOVERING);
}

TEST(the_saved_history_is_complete) {
    StateFile file("history");
    Rig r;
    Intervention p = r.proposal();
    p.reason = "queue is long";
    p.economics.capacity_cost = 0.25;
    REQUIRE(r.g->authorize(p).is_ok());
    REQUIRE(r.g->save(file.path).ok());
    Rig next;
    REQUIRE(next.g->load(file.path).ok());
    const auto all = next.g->intervention_history();
    REQUIRE(all.size() == 1);
    CHECK_EQ(all[0].reason, std::string("queue is long"));
    CHECK_EQ(all[0].economics.capacity_cost, 0.25);
    CHECK(all[0].authority.epoch == CoordinatorEpoch(1));
    CHECK_EQ(next.g->policy().name, std::string("test policy"));
}

TEST(a_damaged_state_changes_nothing) {
    StateFile file("damaged");
    std::string body = version_one();
    body.resize(body.size() - 16);   // whole objectives, no end
    file.write(framed(1, body));
    Rig r;
    r.feed(200, 2 * kMs);
    CHECK(!r.g->load(file.path).ok());
    CHECK(r.g->policy().generation == TailPolicyGeneration(1));
    CHECK(r.g->intervention_history().empty());
    CHECK(r.eval().state == TailState::HEALTHY);   // and no revalidation either
}

TEST(undefined_values_in_a_state_are_refused) {
    StateFile file("undefined");
    Rig r;
    file.write(framed(1, version_one(77)));
    CHECK(!r.g->load(file.path).ok());
    file.write(framed(1, version_one(2, kNaN)));
    CHECK(!r.g->load(file.path).ok());
    file.write(framed(1, version_one() + "x"));   // something after the end
    CHECK(!r.g->load(file.path).ok());
}

TEST(a_state_of_version_one_still_loads) {
    StateFile file("version1");
    file.write(framed(1, version_one()));
    Rig r;
    REQUIRE(r.g->load(file.path).ok());
    CHECK(r.g->epoch() == CoordinatorEpoch(4));
    CHECK(r.g->policy().generation == TailPolicyGeneration(3));
    CHECK_EQ(r.g->intervention_history().size(), 1u);
    CHECK(r.g->save(file.path).ok());
    Rig next;
    CHECK(next.g->load(file.path).ok());
}

TEST(a_failed_save_says_so_and_leaves_nothing_behind) {
    StateFile dir("folder");
    fs::create_directories(dir.path + "/state/inside");   // a folder where the file should go
    Rig r;
    CHECK(!r.g->save(dir.path + "/state").ok());
    std::size_t left = 0;
    for (const auto& e : fs::directory_iterator(dir.path)) { (void)e; ++left; }
    CHECK_EQ(left, 1u);
}

TEST(a_save_that_fails_keeps_the_old_state) {
    StateFile file("keep");
    Rig r;
    REQUIRE(r.g->save(file.path).ok());
    const std::string before = file.read();
    fs::create_directories(file.path + ".tmp/inside");    // where the temporary file used to go
    CHECK(r.g->save(file.path).ok());
    CHECK(file.read() == before);
    fs::remove_all(file.path + ".tmp");
}

TEST(readers_and_writers_may_run_together) {
    Rig r;
    std::vector<std::thread> all;
    all.emplace_back([&] { for (int i = 0; i < 300; ++i) (void)r.g->evaluate(TailObjectiveId(1)); });
    all.emplace_back([&] { for (int i = 0; i < 300; ++i) { ResourceFacts f; f.budget_failovers = i; r.g->set_resource_facts(f); } });
    std::size_t seen = 0;
    for (int i = 0; i < 300; ++i) { for (const auto& e : r.g->evaluations()) seen += e.id ? 1u : 0u; seen += r.g->resource_facts().budget_failovers >= 0.0 ? 1u : 0u; }
    for (auto& t : all) t.join();
    CHECK(seen >= 300u);
    CHECK_EQ(r.g->evaluations().size(), 300u);
}

int main(int argc, char** argv) {
    if (argc > 1) {
        auto& all = tgtest::registry();
        const std::string only = argv[1];
        std::vector<tgtest::TestCase> chosen;
        for (auto& t : all) if (t.name == only) chosen.push_back(t);
        if (chosen.empty()) { std::fprintf(stderr, "FAIL no such case: %s\n", argv[1]); return 1; }
        all = chosen;
    }
    return tgtest::run_all();
}
