#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

#include "infra/platform/thread_pool.hpp"
#include "test_sync.hpp"

using core::ThreadPool;
using testsync::Latch;

static int tp_pass = 0, tp_fail = 0;
#define TP_CHECK(cond, msg)                                                                        \
    do {                                                                                           \
        if (cond) { ++tp_pass; }                                                                   \
        else { ++tp_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }         \
    } while (0)

namespace {

bool eachRanOnce(const std::vector<std::atomic<int>>& runs) {
    for (const auto& r : runs) if (r.load() != 1) return false;
    return true;
}

void testRunsEveryTask() {
    std::printf("[thread_pool runs every task]\n");
    const int n = 2000;   // past the default 1024 backlog: maxQueue 0 really is unbounded
    std::vector<std::atomic<int>> runs(n);
    Latch started, gate, done(n);
    {
        ThreadPool pool(1, 0);
        TP_CHECK(pool.submit([&] { started.countDown(); gate.wait(); }), "idle pool accepts a task");
        TP_CHECK(started.wait(), "a worker picks the task up");
        bool accepted = true;
        for (int i = 0; i < n; ++i)
            accepted = pool.submit([&runs, &done, i] { ++runs[i]; done.countDown(); }) && accepted;
        TP_CHECK(accepted, "unbounded queue accepts every task behind a busy worker");
        gate.countDown();
        TP_CHECK(done.wait(), "every task runs while the pool is alive");
    }
    TP_CHECK(eachRanOnce(runs), "each task runs exactly once");
}

void testDefaultWorkerCount() {
    std::printf("[thread_pool default workers]\n");
    Latch blocked, gate, second;
    ThreadPool pool;
    pool.submit([&] { blocked.countDown(); gate.wait(); });
    TP_CHECK(blocked.wait(), "first task starts");
    pool.submit([&] { second.countDown(); });
    TP_CHECK(second.wait(), "default pool has a second worker while one is blocked");
    gate.countDown();
}

void testBoundedQueue() {
    std::printf("[thread_pool bounded queue]\n");
    const int cap = 3;
    Latch started, gate, queuedDone(cap), again;
    std::atomic<int> ran{0};
    std::atomic<bool> refusedRan{false};
    {
        ThreadPool pool(1, cap);
        pool.submit([&] { started.countDown(); gate.wait(); });
        TP_CHECK(started.wait(), "worker is busy, queue is empty");
        bool accepted = true;
        for (int i = 0; i < cap; ++i)
            accepted = pool.submit([&] { ++ran; queuedDone.countDown(); }) && accepted;
        TP_CHECK(accepted, "queue accepts up to maxQueue");
        TP_CHECK(!pool.submit([&] { refusedRan = true; }), "submit refuses when the queue is full");
        gate.countDown();
        TP_CHECK(queuedDone.wait(), "queued tasks run once the worker is free");
        TP_CHECK(pool.submit([&] { again.countDown(); }), "a drained queue accepts again");
        TP_CHECK(again.wait(), "the task accepted after the refusal runs");
    }
    TP_CHECK(ran == cap && !refusedRan, "a refused task never runs");
}

void testShutdownDrainsAndRefuses() {
    std::printf("[thread_pool shutdown]\n");
    const int queued = 64;
    Latch started, closing;
    std::atomic<int> accepted{0}, ran{0};
    std::atomic<bool> refused{false};
    auto count = [&ran] { ++ran; };
    auto pool = std::make_unique<ThreadPool>(1, 0);
    ThreadPool* raw = pool.get();
    pool->submit([&, raw] {
        started.countDown();
        closing.wait();
        // Unbounded queue: only a destructor that already set stop can refuse.
        for (auto d = testsync::deadline(); testsync::before(d); std::this_thread::yield()) {
            if (!raw->submit(count)) { refused = true; break; }
            ++accepted;
        }
    });
    TP_CHECK(started.wait(), "the only worker is held by the probing task");
    for (int i = 0; i < queued; ++i)
        if (pool->submit(count)) ++accepted;
    closing.countDown();
    pool.reset();
    TP_CHECK(refused, "submit refuses once shutdown has begun");
    TP_CHECK(accepted >= queued && ran == accepted, "destructor drains every task accepted before stop");
}

void testManyProducers() {
    std::printf("[thread_pool many producers]\n");
    const int producers = 8, each = 400, total = producers * each;
    for (std::size_t maxQueue : {std::size_t(0), std::size_t(8)}) {
        std::vector<std::atomic<int>> runs(total);
        std::vector<char> accepted(total, 0);
        Latch go;
        {
            ThreadPool pool(4, maxQueue);
            std::vector<std::thread> threads;
            for (int p = 0; p < producers; ++p)
                threads.emplace_back([&, p] {
                    go.wait();
                    for (int i = 0; i < each; ++i) {
                        const int idx = p * each + i;
                        accepted[idx] = pool.submit([&runs, idx] { ++runs[idx]; }) ? 1 : 0;
                    }
                });
            go.countDown();
            for (auto& t : threads) t.join();
        }
        int taken = 0;
        bool exact = true;
        for (int i = 0; i < total; ++i) {
            taken += accepted[i];
            exact = exact && runs[i].load() == accepted[i];
        }
        TP_CHECK(exact, "under contention every accepted task runs once and no refused task runs");
        if (maxQueue == 0) TP_CHECK(taken == total, "unbounded queue refuses nothing under contention");
    }
}

// No destructor runs for a pool whose constructor throws, so it has to stop the workers it already started.
void testFailedWorkerStart() {
    std::printf("[thread_pool failed worker start]\n");
    std::atomic<int> started{0}, exited{0};
    bool threw = false;
    try {
        ThreadPool pool(4, 0, [&](std::function<void()> loop) {
            if (started == 2) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            ++started;
            return std::thread([&exited, loop = std::move(loop)] { loop(); ++exited; });
        });
    } catch (const std::system_error&) {
        threw = true;
    }
    TP_CHECK(threw, "a worker that cannot start fails the construction");
    TP_CHECK(started == 2 && exited == 2, "workers started before the failure are stopped and joined");
}

} // namespace

int run_thread_pool_tests() {
    testRunsEveryTask();
    testDefaultWorkerCount();
    testBoundedQueue();
    testShutdownDrainsAndRefuses();
    testManyProducers();
    testFailedWorkerStart();
    std::printf("thread_pool: %d passed, %d failed\n", tp_pass, tp_fail);
    return tp_fail;
}
