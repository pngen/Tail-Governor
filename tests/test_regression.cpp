// Regression tests: restart epoch monotonicity, intervention expiry, outcome
// lifecycle, and intervention identity.
#include "tg_test.hpp"
#include "tg_fixtures.hpp"

#include <cstdio>
#include <memory>
#include <string>

namespace {
struct Rig {
    std::shared_ptr<TestClock> clock = std::make_shared<TestClock>(1'000'000'000);
    std::unique_ptr<TailGovernor> gov;
    Rig() {
        GovernorConfig c = mk_config(1'000'000'000);
        c.clock = clock;
        gov = std::make_unique<TailGovernor>(c);
        gov->set_policy(mk_policy({mk_p99_objective(10'000'000, TailObjectiveId(1))}));
        gov->register_worker(WorkerId(1), WorkerBootId(1));
    }
    Intervention proposal() {
        auto ev = gov->evaluate(TailObjectiveId(1));
        Intervention prop;
        prop.type = InterventionType::QUEUE_SHAPE;
        prop.objective = TailObjectiveId(1);
        prop.objective_generation = TailObjectiveGeneration(1);
        if (ev.is_ok()) prop.authority = ev->authority;
        prop.status = InterventionStatus::PROPOSED;
        return prop;
    }
    InterventionStatus status_of(InterventionId id) {
        for (const auto& i : gov->intervention_history()) if (i.id == id) return i.status;
        return InterventionStatus::OUTCOME_UNKNOWN;
    }
};
}  // namespace

// A restart continues from the persisted epoch: after load + advance, the epoch
// is past every epoch issued before the restart, so pre-restart traffic is stale.
TEST(regression_restart_epoch_moves_past_persisted_epoch) {
    TailPolicy pol = mk_policy({mk_p99_objective(10'000'000, TailObjectiveId(1))});
    const std::string path = "tg_regression_epoch.bin";
    {
        TailGovernor g(mk_config(1'000'000'000));
        g.set_policy(pol);
        g.advance_epoch();  // an earlier restart: epoch 2
        REQUIRE(g.epoch() == CoordinatorEpoch(2));
        REQUIRE(g.save(path).ok());
    }
    TailGovernor g2(mk_config(1'000'000'000));  // next incarnation constructed at epoch 1
    g2.set_policy(pol);
    g2.register_worker(WorkerId(1), WorkerBootId(1));
    REQUIRE(g2.load(path).ok());
    g2.advance_epoch();
    CHECK(g2.epoch().value() > 2);
    RequestLatency old = mk_req(RequestId(1), 1'000'000'000, 1'000'002'000, RequestClassId(0),
                                WorkerId(1), WorkerBootId(1), CoordinatorEpoch(2));
    CHECK(g2.ingest(old).code == StatusCode::STALE_AUTHORITY);
    std::remove(path.c_str());
}

// An intervention past its expiry is not dispatched.
TEST(regression_expired_intervention_not_dispatched) {
    Rig r;
    Intervention prop = r.proposal();
    prop.expiry_at_ns = r.clock->now_ns() + 5'000'000'000LL;
    auto a = r.gov->authorize(prop);
    REQUIRE(a.is_ok());
    r.clock->advance(6'000'000'000LL);
    CHECK(!r.gov->dispatch(a->id).is_ok());
    CHECK(r.status_of(a->id) == InterventionStatus::EXPIRED);
}

// Post-action outcomes are recorded only for dispatched interventions.
TEST(regression_outcome_requires_dispatch) {
    Rig r;
    auto a = r.gov->authorize(r.proposal());
    REQUIRE(a.is_ok());
    CHECK(r.gov->record_outcome(a->id, PostOutcome::EFFECTIVE) == PostOutcome::OUTCOME_UNKNOWN);
    CHECK(r.status_of(a->id) == InterventionStatus::AUTHORIZED);
    REQUIRE(r.gov->dispatch(a->id).is_ok());
    CHECK(r.gov->record_outcome(a->id, PostOutcome::EFFECTIVE) == PostOutcome::EFFECTIVE);
    CHECK(r.status_of(a->id) == InterventionStatus::EFFECTIVE);
}

// A proposal carrying an existing intervention id does not replace that record.
TEST(regression_intervention_id_not_reused) {
    Rig r;
    Intervention prop = r.proposal();
    auto a = r.gov->authorize(prop);
    REQUIRE(a.is_ok());
    CHECK(r.gov->cancel(a->id).ok());
    Intervention again = prop;
    again.id = a->id;
    CHECK(!r.gov->authorize(again).is_ok());
    CHECK(r.status_of(a->id) == InterventionStatus::CANCELLED);
    CHECK(!r.gov->dispatch(a->id).is_ok());
}

int main() { return tgtest::run_all(); }
