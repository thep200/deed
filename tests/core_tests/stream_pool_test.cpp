#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <system_error>
#include <thread>

#include "infra/platform/stream_pool.hpp"
#include "test_sync.hpp"

using core::StreamPool;
using testsync::Latch;

static int sp_pass = 0, sp_fail = 0;
#define SP_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++sp_pass; }                                                                   \
        else { ++sp_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

struct Sentinel {
    explicit Sentinel(std::atomic<int>& gone) : gone_(gone) {}
    ~Sentinel() { ++gone_; }
    std::atomic<int>& gone_;
};

void testCapAndRecovery() {
    std::printf("[stream_pool cap]\n");
    const int cap = 3;
    Latch started(cap), gate, startedAgain(cap), gateAgain;
    std::atomic<int> ran{0}, offCaller{0};
    std::atomic<bool> refusedRan{false};
    const auto caller = std::this_thread::get_id();
    {
        StreamPool pool(cap);
        bool accepted = true;
        for (int i = 0; i < cap; ++i)
            accepted = pool.submit([&] {
                if (std::this_thread::get_id() != caller) ++offCaller;
                started.countDown();
                gate.wait();
                ++ran;
            }) && accepted;
        SP_CHECK(accepted, "accepts up to maxConcurrent");
        SP_CHECK(started.wait(), "every accepted task runs at once on its own thread");
        SP_CHECK(offCaller == cap, "no task runs on the submitting thread");
        SP_CHECK(!pool.submit([&] { refusedRan = true; }), "refuses at maxConcurrent");
        gate.countDown();

        // A slot frees only after its task returns, so retry until every slot is held again.
        int again = 0;
        for (auto d = testsync::deadline(); again < cap && testsync::before(d);) {
            if (pool.submit([&] { startedAgain.countDown(); gateAgain.wait(); ++ran; })) ++again;
            else std::this_thread::yield();
        }
        SP_CHECK(again == cap, "every slot is free again once its task ends");
        SP_CHECK(startedAgain.wait(), "tasks accepted after recovery run");
        SP_CHECK(!pool.submit([&] { refusedRan = true; }), "the cap still holds after recovery");
        gateAgain.countDown();
    }
    SP_CHECK(ran == 2 * cap && !refusedRan, "accepted tasks finish, refused ones never run");
}

void testUnboundedWhenZero() {
    std::printf("[stream_pool unbounded]\n");
    const int n = 32;
    Latch started(n), gate;
    StreamPool pool(0);
    bool accepted = true;
    for (int i = 0; i < n; ++i)
        accepted = pool.submit([&] { started.countDown(); gate.wait(); }) && accepted;
    SP_CHECK(accepted && started.wait(), "maxConcurrent 0 puts no cap on live streams");
    gate.countDown();
}

void testDestructorWaits() {
    std::printf("[stream_pool destructor]\n");
    const int n = 4;
    Latch started(n), gate, closed;
    std::atomic<int> finished{0}, finishedAtReturn{-1};
    auto pool = std::make_unique<StreamPool>(8);
    for (int i = 0; i < n; ++i)
        pool->submit([&] { started.countDown(); gate.wait(); ++finished; });
    SP_CHECK(started.wait(), "streams are in flight");
    std::thread closer([&] {
        pool.reset();
        finishedAtReturn = finished.load();
        closed.countDown();
    });
    SP_CHECK(!closed.wait(std::chrono::milliseconds(150)), "destructor does not return while streams are in flight");
    gate.countDown();
    SP_CHECK(closed.wait(), "destructor returns once the streams end");
    closer.join();
    SP_CHECK(finishedAtReturn == n, "every stream had finished when the destructor returned");
}

void testTeardownReleasesClosures() {
    std::printf("[stream_pool teardown]\n");
    const int rounds = 400, perRound = 3;
    int leaked = 0;
    for (int r = 0; r < rounds; ++r) {
        std::atomic<int> gone{0};
        {
            StreamPool pool(8);
            for (int i = 0; i < perRound; ++i) {
                auto held = std::make_shared<Sentinel>(gone);
                pool.submit([held] {});
            }
        }
        if (gone != perRound) ++leaked;
    }
    SP_CHECK(leaked == 0, "a task's captures are gone before the destructor returns");
}

// A stream whose thread never started must not keep its slot: the destructor waits for every held slot.
void testFailedStartFreesSlot() {
    std::printf("[stream_pool failed start]\n");
    auto failing = std::make_shared<std::atomic<bool>>(true);
    auto gone = std::make_shared<Latch>();
    std::atomic<bool> refusedRan{false};
    Latch ran;
    auto pool = std::make_unique<StreamPool>(1, [failing](std::function<void()> body) {
        if (failing->load()) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        std::thread(std::move(body)).detach();
    });

    bool threw = false, accepted = true;
    try { accepted = pool->submit([&] { refusedRan = true; }); } catch (const std::system_error&) { threw = true; }
    SP_CHECK(!threw && !accepted, "a thread that cannot start is reported as a refusal");

    *failing = false;
    const bool again = pool->submit([&] { ran.countDown(); });
    SP_CHECK(again, "the only slot is free again after the failed start");
    SP_CHECK(again && ran.wait(), "the stream accepted after the failure runs");

    // The closer owns everything it touches: on a leaked slot it stays parked and is left behind.
    std::thread closer([p = std::move(pool), gone]() mutable {
        p.reset();
        gone->countDown();
    });
    const bool returned = gone->wait();
    SP_CHECK(returned, "destructor does not wait for a stream that never started");
    if (returned) closer.join();
    else closer.detach();
    SP_CHECK(!refusedRan, "the refused stream never runs");
}

} // namespace

int run_stream_pool_tests() {
    testCapAndRecovery();
    testUnboundedWhenZero();
    testDestructorWaits();
    testTeardownReleasesClosures();
    testFailedStartFreesSlot();
    std::printf("stream_pool: %d passed, %d failed\n", sp_pass, sp_fail);
    return sp_fail;
}
