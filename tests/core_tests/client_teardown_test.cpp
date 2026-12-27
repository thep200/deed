// Destroying a CoreApiClient must end what is still in flight by itself: a parked stream never ends on its own.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/executor_refused.hpp"
#include "core/app/core_api_client.hpp"
#include "core/app/request_orchestrator.hpp"
#include "saga_fakes.hpp"
#include "test_observer.hpp"
#include "test_sync.hpp"

using namespace core::domain;
using namespace sagatest;
using core::app::CoreApiClient;
using core::app::RequestOrchestrator;
using testsync::Latch;

namespace {

int ct_pass = 0, ct_fail = 0;
#define CT_CHECK(cond, msg)                                                                        \
  do {                                                                                             \
    if (cond) { ++ct_pass; }                                                                       \
    else { ++ct_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }             \
  } while (0)

// Outlives the client, which owns the senders that write to it.
struct Probe {
  std::mutex mu;
  std::condition_variable cv;
  int entered = 0, cancelled = 0;
  bool released = false;

  bool waitEntered(int n) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, testsync::kWait, [&] { return entered >= n; });
  }
  // Escape hatch for a failing run: ends every parked execution so a stuck destructor can be joined.
  void release() {
    std::lock_guard<std::mutex> lk(mu);
    released = true;
    cv.notify_all();
  }
  int enteredCount() {
    std::lock_guard<std::mutex> lk(mu);
    return entered;
  }
  int cancelledCount() {
    std::lock_guard<std::mutex> lk(mu);
    return cancelled;
  }
};

// Parks in execute() like a live session or a stuck connect: only its own cancel token ends it.
struct ParkedSender final : IRequestSender {
  ParkedSender(RequestType t, std::shared_ptr<Probe> p) : type(t), probe(std::move(p)) {}

  bool supports(RequestType t) const override { return t == type; }
  Status execute(const RequestModel &, IResponseSink &sink, const ICancellationToken &cancel) override {
    auto p = probe;
    auto stop = std::make_shared<bool>(false); // guarded by p->mu
    cancel.onCancel([p, stop] {
      std::lock_guard<std::mutex> lk(p->mu);
      *stop = true;
      p->cv.notify_all();
    });
    bool byToken = false;
    {
      std::unique_lock<std::mutex> lk(p->mu);
      ++p->entered;
      p->cv.notify_all();
      p->cv.wait(lk, [&] { return *stop || p->released; });
      byToken = *stop;
      if (byToken) ++p->cancelled;
    }
    sink.emit(ResponseEvent(byToken ? EvFailed{{ErrorKind::Cancelled, "Cancelled", {}}}
                                    : EvFailed{{ErrorKind::Internal, "released by the test", {}}}));
    return core::domain::ok();
  }

  const RequestType type;
  const std::shared_ptr<Probe> probe;
};

std::unique_ptr<CoreApiClient> makeClient(const std::shared_ptr<Probe> &probe) {
  std::vector<std::unique_ptr<IRequestSender>> senders;
  senders.push_back(std::make_unique<ParkedSender>(RequestType::WebSocket, probe)); // stream pool
  senders.push_back(std::make_unique<ParkedSender>(RequestType::Http, probe));      // unary pool
  return CoreApiClient::create(CoreApiClient::Config{}, std::move(senders));
}

// Runs the destructor off-thread so a hang fails a check instead of the whole run.
bool destroyBounded(std::unique_ptr<CoreApiClient> &client, Probe &probe) {
  Latch gone;
  std::thread closer([&] {
    client.reset();
    gone.countDown();
  });
  const bool returned = gone.wait();
  if (!returned) probe.release();
  closer.join();
  return returned;
}

void test_destroy_ends_open_stream() {
  auto probe = std::make_shared<Probe>();
  auto client = makeClient(probe);
  auto obs = std::make_shared<testobs::Collector>();
  auto exec = client->send(makeWs("ws_live"), obs);
  CT_CHECK(exec.isOk() && probe->waitEntered(1), "stream: parked in its sender");

  CT_CHECK(destroyBounded(client, *probe), "stream: destroying the client returns while a stream is open");
  CT_CHECK(probe->cancelledCount() == 1, "stream: it was ended through its cancel token");
  const auto *f = obs->failed();
  CT_CHECK(obs->terminal() && f && f->error.kind == ErrorKind::Cancelled, "stream: observer saw Cancelled");
}

// More unary sends than workers: the ones still queued behind them must settle too.
void test_destroy_ends_unary_running_and_queued() {
  auto probe = std::make_shared<Probe>();
  auto client = makeClient(probe);
  const int n = 2 * static_cast<int>(std::max(2u, std::thread::hardware_concurrency())) + 8;
  std::vector<std::shared_ptr<testobs::Collector>> observers;
  bool accepted = true;
  for (int i = 0; i < n; ++i) {
    observers.push_back(std::make_shared<testobs::Collector>());
    accepted = client->send(makeHttp(), observers.back()).isOk() && accepted;
  }
  CT_CHECK(accepted && probe->waitEntered(1), "unary: sends accepted, at least one parked in its sender");

  CT_CHECK(destroyBounded(client, *probe), "unary: destroying the client returns with sends running and queued");
  int settled = 0;
  for (const auto &o : observers) {
    const auto *f = o->failed();
    if (o->terminal() && f && f->error.kind == ErrorKind::Cancelled) ++settled;
  }
  CT_CHECK(settled == n, "unary: every accepted send settled as Cancelled");
  CT_CHECK(probe->cancelledCount() == probe->enteredCount(), "unary: each running send ended through its token");
}

// A send issued from an observer while the client goes away would park on a pool nobody cancels any more.
void test_send_during_teardown_is_refused() {
  struct Resender final : IRequestObserver {
    CoreApiClient *client = nullptr;
    std::shared_ptr<testobs::Collector> lateObs = std::make_shared<testobs::Collector>();
    std::atomic<int> refused{0}, acceptedLate{0};
    void onEvent(RequestExecutionId, const ResponseEvent &ev) noexcept override {
      if (!ev.isTerminal()) return;
      auto r = client->send(makeWs("ws_late"), lateObs);
      if (r.isOk()) ++acceptedLate;
      else if (r.error().code == ErrorCode::Cancelled) ++refused;
    }
  };

  auto probe = std::make_shared<Probe>();
  auto client = makeClient(probe);
  auto obs = std::make_shared<Resender>();
  obs->client = client.get();
  auto exec = client->send(makeWs("ws_live"), obs);
  CT_CHECK(exec.isOk() && probe->waitEntered(1), "late send: first stream parked");

  CT_CHECK(destroyBounded(client, *probe), "late send: teardown is not parked by a send issued during it");
  CT_CHECK(obs->refused == 1 && obs->acceptedLate == 0, "late send: refused as Cancelled");
  CT_CHECK(probe->enteredCount() == 1 && !obs->lateObs->terminal(), "late send: it never ran");
}

// cancelAll() is the UI's Cancel escalation: it must leave the orchestrator usable; only shutdown() closes it.
void test_cancel_all_keeps_accepting_shutdown_refuses() {
  FakeClock clock;
  FakeSender sender;
  sender.script = {completed()};
  RequestOrchestrator orch({{&sender}, &clock, nullptr, nullptr});

  orch.cancelAll();
  auto obs = std::make_shared<FakeObserver>();
  CT_CHECK(orch.send(makeHttp(), obs).isOk() && !obs->events.empty() && obs->events.back().is<EvCompleted>(),
           "cancelAll: a later send still runs");

  orch.shutdown();
  sender.executed = false;
  auto late = std::make_shared<FakeObserver>();
  auto r = orch.send(makeHttp(), late);
  CT_CHECK(!r.isOk() && r.error().code == ErrorCode::Cancelled, "shutdown: a later send is refused");
  CT_CHECK(!sender.executed && late->events.empty(), "shutdown: the refused send reaches no sender or observer");
}

// A send that passed the closed check has not reached its executor yet: the executors must outlive that call.
void test_shutdown_waits_for_executor_handoff() {
  FakeClock clock;
  FakeSender sender;
  sender.script = {completed()};
  Latch inExecutor, proceed, closed;
  std::atomic<bool> handedOff{false}, handedOffAtReturn{false};
  RequestOrchestrator orch({{&sender}, &clock, nullptr, nullptr}, [&](std::function<void()> job) {
    inExecutor.countDown();
    proceed.wait();
    job();
    handedOff = true;
  });
  auto obs = std::make_shared<FakeObserver>();
  std::thread sending([&] { orch.send(makeHttp(), obs); });
  CT_CHECK(inExecutor.wait(), "handoff: the send is inside its executor call");

  std::thread closing([&] {
    orch.shutdown();
    handedOffAtReturn = handedOff.load();
    closed.countDown();
  });
  CT_CHECK(!closed.wait(std::chrono::milliseconds(100)), "handoff: shutdown() does not return during the call");
  proceed.countDown();
  CT_CHECK(closed.wait() && handedOffAtReturn, "handoff: shutdown() returns once the call is over");
  sending.join();
  closing.join();
  const auto *f = obs->events.empty() ? nullptr : obs->events.back().get<EvFailed>();
  CT_CHECK(!sender.executed && f && f->error.kind == ErrorKind::Cancelled, "handoff: that send was cancelled, not run");
}

// An executor that cannot take a job ends that send with its reason; the job never runs on the caller.
void test_refused_executor_fails_the_send() {
  FakeClock clock;
  FakeSender ws;
  ws.type = RequestType::WebSocket;
  ws.script = {completed()};
  bool refuse = true;
  RequestOrchestrator orch({{&ws}, &clock, nullptr, nullptr}, {}, [&](std::function<void()> job) {
    if (refuse) throw core::app::ExecutorRefused("no room");
    job();
  });
  auto obs = std::make_shared<FakeObserver>();
  auto exec = orch.send(makeWs("ws_refused"), obs);
  const auto *f = obs->events.empty() ? nullptr : obs->events.back().get<EvFailed>();
  CT_CHECK(exec.isOk() && !ws.executed, "refused: the send is accepted and reaches no sender");
  CT_CHECK(obs->events.size() == 1 && f && f->error.kind == ErrorKind::Internal && f->error.message == "no room",
           "refused: the executor's reason is the only event");
  CT_CHECK(exec.isOk() && !orch.cancel(exec.value()).isOk(), "refused: the execution is not left registered");

  auto both = std::make_shared<FakeObserver>();
  orch.send(makeWs("ws_rejected"), both, ApiError{ErrorKind::Parse, "ws.url: bad", {}});
  const auto *b = both->events.empty() ? nullptr : both->events.back().get<EvFailed>();
  CT_CHECK(both->events.size() == 1 && b && b->error.message == "ws.url: bad",
           "refused: a send rejected earlier keeps its own reason");

  refuse = false;
  auto later = std::make_shared<FakeObserver>();
  CT_CHECK(orch.send(makeWs("ws_ok"), later).isOk() && ws.executed && !later->events.empty() &&
               later->events.back().is<EvCompleted>(),
           "refused: the next send runs once there is room");
}

// At the stream limit one more stream must fail at once: run on the caller it would hold that thread for good.
void test_stream_limit_fails_the_send() {
  const int limit = 256; // StreamPool's default cap
  auto probe = std::make_shared<Probe>();
  auto client = makeClient(probe);
  std::vector<std::shared_ptr<testobs::Collector>> observers;
  bool accepted = true;
  for (int i = 0; i < limit; ++i) {
    observers.push_back(std::make_shared<testobs::Collector>());
    accepted = client->send(makeWs("ws_" + std::to_string(i)), observers.back()).isOk() && accepted;
  }
  CT_CHECK(accepted && probe->waitEntered(limit), "limit: every stream up to the limit is parked in its sender");

  auto extra = std::make_shared<testobs::Collector>();
  Latch returned;
  std::atomic<bool> extraOk{false};
  std::thread sending([&] {
    extraOk = client->send(makeWs("ws_extra"), extra).isOk();
    returned.countDown();
  });
  const bool back = returned.wait(std::chrono::seconds(3));
  CT_CHECK(back && extraOk, "limit: the send past the limit returns instead of running the stream on the caller");
  const auto *f = extra->failed();
  CT_CHECK(extra->terminal() && f && f->error.kind == ErrorKind::Internal &&
               f->error.message.find("too many streams") != std::string::npos,
           "limit: its observer gets one failure that names the limit");
  CT_CHECK(probe->enteredCount() == limit, "limit: the refused stream reached no sender");
  if (!back) probe->release();
  sending.join();

  CT_CHECK(destroyBounded(client, *probe), "limit: the client still tears down with the limit reached");
}

} // namespace

int run_client_teardown_tests() {
  std::printf("[client_teardown]\n");
  test_destroy_ends_open_stream();
  test_destroy_ends_unary_running_and_queued();
  test_send_during_teardown_is_refused();
  test_cancel_all_keeps_accepting_shutdown_refuses();
  test_shutdown_waits_for_executor_handoff();
  test_refused_executor_fails_the_send();
  test_stream_limit_fails_the_send();
  std::printf("  client_teardown: %d passed, %d failed\n", ct_pass, ct_fail);
  return ct_fail;
}
