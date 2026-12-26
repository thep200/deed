// Senders are shared: push/close/cancel for one execution must reach only its own session (fakes, no sockets).
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/app/request_orchestrator.hpp"
#include "core/app/send_request_saga.hpp"
#include "infra/transport/shared/i_stream_channel.hpp"
#include "infra/transport/ws/ws_session_control.hpp"
#include "saga_fakes.hpp"
#include "test_observer.hpp"

using namespace core::domain;
using namespace sagatest;
using core::app::RequestOrchestrator;
using core::app::SendRequestSaga;

namespace {

int sg_pass = 0, sg_fail = 0;
#define SG_CHECK(cond, msg)                                                                        \
  do {                                                                                             \
    if (cond) { ++sg_pass; }                                                                       \
    else { ++sg_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }             \
  } while (0)

using Frames = std::vector<std::string>;

// Thread-safe twin of ws_session_test's FakeChannel: records what THIS session was sent; close() ends it.
class FakeChannel final : public core::IStreamChannel {
public:
  std::size_t maxFrames = 1024;

  bool sendText(const std::string &s) override { return enqueue("T:" + s); }
  bool sendBinary(const std::vector<std::uint8_t> &b) override {
    return enqueue("B:" + std::string(b.begin(), b.end()));
  }
  void close(int code, const std::string &reason) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (!open_) return;
    open_ = false;
    code_ = code;
    reason_ = reason;
    cv_.notify_all();
  }
  bool isOpen() const override {
    std::lock_guard<std::mutex> lk(mu_);
    return open_;
  }

  void waitClosed() {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [this] { return !open_; });
  }
  Frames sent() const {
    std::lock_guard<std::mutex> lk(mu_);
    return sent_;
  }
  EvClosed closedWith() const {
    std::lock_guard<std::mutex> lk(mu_);
    return EvClosed{code_, reason_};
  }

private:
  bool enqueue(std::string frame) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!open_ || sent_.size() >= maxFrames) return false;
    sent_.push_back(std::move(frame));
    return true;
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  Frames sent_;
  bool open_ = true;
  int code_ = 0;
  std::string reason_;
};

// Same shape as WsSenderAdapter: ONE instance for every execution, each call owning its own session.
struct SessionSender final : IRequestSender {
  std::mutex mu;
  std::condition_variable cv;
  std::map<std::string, std::shared_ptr<FakeChannel>> probes; // test-side view only, keyed by request id

  bool supports(RequestType t) const override { return t == RequestType::WebSocket; }
  Status execute(const RequestModel &m, IResponseSink &sink, const ICancellationToken &cancel) override {
    auto ch = std::make_shared<FakeChannel>();
    sink.bindSession(std::make_shared<core::infra::WsSessionControl>(ch));
    cancel.onCancel([ch] { ch->close(1000, "cancelled"); });
    {
      std::lock_guard<std::mutex> lk(mu);
      probes[m.id().get()] = ch;
    }
    cv.notify_all();
    ch->waitClosed(); // parks like the real pump until close/cancel
    sink.emit(ResponseEvent(ch->closedWith()));
    return core::domain::ok();
  }

  // Returns once that execution has bound its control (nullptr if it never starts).
  std::shared_ptr<FakeChannel> waitSession(const std::string &id) {
    std::unique_lock<std::mutex> lk(mu);
    if (!cv.wait_for(lk, std::chrono::seconds(5), [&] { return probes.count(id) != 0; })) return nullptr;
    return probes[id];
  }
};

struct Live {
  RequestExecutionId exec;
  std::shared_ptr<testobs::Collector> obs;
  std::shared_ptr<FakeChannel> ch;
};

// One shared sender behind a real orchestrator, one thread per execution.
struct Rig {
  SessionSender sender;
  FakeClock clock;
  std::vector<std::thread> threads;
  RequestOrchestrator orch;

  Rig()
      : orch({{&sender}, &clock, nullptr, nullptr},
             [this](std::function<void()> job) { threads.emplace_back(std::move(job)); },
             [this](std::function<void()> job) { threads.emplace_back(std::move(job)); }) {}
  ~Rig() {
    orch.cancelAll();
    for (auto &t : threads) t.join();
  }

  Live open(const std::string &id) {
    auto obs = std::make_shared<testobs::Collector>();
    auto exec = orch.send(makeWs(id), obs);
    return {exec.value(), obs, sender.waitSession(id)};
  }
};

WsMessage text(const std::string &s) { return WsMessage{WsSendKind::Text, s}; }

void test_push_reaches_only_its_session() {
  Rig r;
  Live a = r.open("ws_a"), b = r.open("ws_b");
  SG_CHECK(a.ch && b.ch, "push: both sessions live on one sender");
  if (!a.ch || !b.ch) return;

  // A started first: a "last session wins" slot in the sender would hand this to B.
  SG_CHECK(r.orch.sendStreamMessage(a.exec, text("to-a")).isOk(), "push: A accepted");
  SG_CHECK(a.ch->sent() == Frames{"T:to-a"}, "push: A's frame delivered to A");
  SG_CHECK(b.ch->sent().empty(), "push: A's frame not delivered to B");

  SG_CHECK(r.orch.sendStreamMessage(b.exec, WsMessage{WsSendKind::Binary, std::string("\x01\x02", 2)}).isOk(),
           "push: B accepted");
  SG_CHECK(b.ch->sent() == Frames{std::string("B:\x01\x02", 4)}, "push: B's frame delivered to B");
  SG_CHECK(a.ch->sent().size() == 1, "push: B's frame not delivered to A");
}

void test_close_stays_in_its_session() {
  Rig r;
  Live a = r.open("ws_a"), b = r.open("ws_b");
  SG_CHECK(a.ch && b.ch, "close: both sessions live on one sender");
  if (!a.ch || !b.ch) return;

  SG_CHECK(r.orch.closeStream(a.exec, 4001, "bye-a").isOk(), "close: A accepted");
  SG_CHECK(a.obs->waitTerminal(), "close: A settles");
  const auto *ca = a.obs->last<EvClosed>();
  SG_CHECK(ca && ca->code == 4001 && ca->reason == "bye-a", "close: A closes with its own code/reason");
  SG_CHECK(b.ch->isOpen() && !b.obs->terminal(), "close: A's close leaves B open");

  SG_CHECK(r.orch.sendStreamMessage(b.exec, text("after-a")).isOk(), "close: B still accepts a push after A ended");
  SG_CHECK(b.ch->sent() == Frames{"T:after-a"}, "close: that push is delivered to B");
  SG_CHECK(!r.orch.sendStreamMessage(a.exec, text("late")).isOk(), "close: a push to ended A is refused");
  SG_CHECK(a.ch->sent().empty() && b.ch->sent().size() == 1, "close: the refused push reaches no session");

  SG_CHECK(r.orch.closeStream(b.exec, 1000, "bye-b").isOk() && b.obs->waitTerminal(),
           "close: B is still closable after A ended");
  const auto *cb = b.obs->last<EvClosed>();
  SG_CHECK(cb && cb->code == 1000 && cb->reason == "bye-b", "close: B closes with its own code/reason");
}

void test_cancel_stays_in_its_session() {
  Rig r;
  Live a = r.open("ws_a"), b = r.open("ws_b");
  SG_CHECK(a.ch && b.ch, "cancel: both sessions live on one sender");
  if (!a.ch || !b.ch) return;

  SG_CHECK(r.orch.cancel(a.exec).isOk(), "cancel: A accepted");
  SG_CHECK(a.obs->waitTerminal(), "cancel: A settles");
  const auto *ca = a.obs->last<EvClosed>();
  SG_CHECK(ca && ca->code == 1000 && ca->reason == "cancelled", "cancel: A closes as cancelled");
  SG_CHECK(b.ch->isOpen() && !b.obs->terminal(), "cancel: A's cancel leaves B open");
  SG_CHECK(r.orch.sendStreamMessage(b.exec, text("still-b")).isOk() && b.ch->sent() == Frames{"T:still-b"},
           "cancel: B still accepts and receives a push");
}

// No session published (unary types) -> each hook answers Unsupported by name; outside execute() nothing is routed.
void test_routing_without_a_session() {
  struct ProbeSender final : IRequestSender {
    std::function<void()> during;
    bool supports(RequestType t) const override { return t == RequestType::Http; }
    Status execute(const RequestModel &, IResponseSink &sink, const ICancellationToken &) override {
      if (during) during();
      sink.emit(completed());
      return core::domain::ok();
    }
  } sender;

  FakeClock clock;
  SendRequestSaga saga(RequestExecutionId("r1"), makeHttp(), {{&sender}, &clock, nullptr, nullptr});
  auto unsupported = [](const Status &s, const char *msg) {
    return !s.isOk() && s.error().code == ErrorCode::Unsupported && s.error().message == msg;
  };
  SG_CHECK(unsupported(saga.push(text("x")), "no sender"), "no session: push before run is refused");

  Status push = core::domain::ok(), half = core::domain::ok(), close = core::domain::ok();
  sender.during = [&] {
    push = saga.push(text("x"));
    half = saga.halfClose();
    close = saga.close(1000, "");
  };
  FakeObserver obs;
  saga.run(obs);
  SG_CHECK(unsupported(push, "push"), "no session: push mid-execute is Unsupported");
  SG_CHECK(unsupported(half, "halfClose"), "no session: halfClose mid-execute is Unsupported");
  SG_CHECK(unsupported(close, "close"), "no session: close mid-execute is Unsupported");
  SG_CHECK(isAt<EvCompleted>(obs.events, 1), "no session: the send itself still completes");
  SG_CHECK(unsupported(saga.close(1000, ""), "no sender"), "no session: close after run is refused");
}

void test_ws_control_maps_onto_its_channel() {
  auto ch = std::make_shared<FakeChannel>();
  ch->maxFrames = 2;
  core::infra::WsSessionControl control(ch);

  SG_CHECK(control.push(text("t")).isOk(), "control: text push accepted");
  SG_CHECK(control.push(WsMessage{WsSendKind::Binary, "b"}).isOk(), "control: binary push accepted");
  SG_CHECK((ch->sent() == Frames{"T:t", "B:b"}), "control: kind picks sendText/sendBinary");
  Status full = control.push(text("x"));
  SG_CHECK(!full.isOk() && full.error().code == ErrorCode::Internal, "control: full queue surfaces as a failure");
  Status half = control.halfClose();
  SG_CHECK(!half.isOk() && half.error().code == ErrorCode::Unsupported, "control: halfClose stays Unsupported");

  SG_CHECK(control.close(1001, "away").isOk() && !ch->isOpen(), "control: close closes its channel");
  auto end = ch->closedWith();
  SG_CHECK(end.code == 1001 && end.reason == "away", "control: close forwards code/reason");
  SG_CHECK(!control.push(text("y")).isOk(), "control: push after close is refused");
}

} // namespace

int run_session_routing_tests() {
  std::printf("[session_routing]\n");
  test_push_reaches_only_its_session();
  test_close_stays_in_its_session();
  test_cancel_stays_in_its_session();
  test_routing_without_a_session();
  test_ws_control_maps_onto_its_channel();
  std::printf("  session_routing: %d passed, %d failed\n", sg_pass, sg_fail);
  return sg_fail;
}
