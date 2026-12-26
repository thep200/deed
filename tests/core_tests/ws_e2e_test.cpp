// e2e against the local WS echo server; base ws URL is argv[1] (e.g. ws://127.0.0.1:PORT).
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/app/core_api_client.hpp"
#include "core/domain/request/request_model.hpp"
#include "test_fs.hpp"

namespace fs = std::filesystem;
using namespace core::domain;

namespace {
int g_pass = 0, g_fail = 0;
void check(bool ok, const char *msg) {
  if (ok) ++g_pass;
  else { ++g_fail; std::printf("  FAIL: %s\n", msg); }
}

// Frames arrive as JSON envelopes {"dir":"in|out",...,"data":"..."}; assertions match INBOUND (dir:in) echoes.
struct Collector final : IRequestObserver {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::string> messages;
  bool closed = false;
  void onEvent(RequestExecutionId, const ResponseEvent &ev) noexcept override {
    std::lock_guard<std::mutex> lk(mu);
    if (const auto *m = ev.get<EvMessage>()) messages.push_back(m->payload);
    if (ev.is<EvClosed>() || ev.is<EvFailed>()) closed = true;
    cv.notify_all();
  }
  bool hasInboundLocked(const std::string &needle) const {
    for (const auto &m : messages)
      if (m.find("\"dir\":\"in\"") != std::string::npos && m.find(needle) != std::string::npos)
        return true;
    return false;
  }
  bool waitInbound(const std::string &needle, int ms = 5000) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return hasInboundLocked(needle); });
  }
  bool waitClosed(int ms = 5000) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return closed; });
  }
  // Either direction: an outbound log line on the wrong session is a misroute too.
  bool waitAny(const std::string &needle, int ms) {
    std::unique_lock<std::mutex> lk(mu);
    return cv.wait_for(lk, std::chrono::milliseconds(ms), [&] {
      for (const auto &m : messages)
        if (m.find(needle) != std::string::npos) return true;
      return false;
    });
  }
};

// The echo of `hello` (sent on open) proves the session is live.
RequestModel wsReq(const std::string &url, const std::string &id, const std::string &hello) {
  WebSocketRequest::Parts p{Url::createWithSchemes(url, {"ws", "wss"}).take()};
  p.onOpenSend = {WsMessage{WsSendKind::Text, hello}};
  RequestConfig rc{Timeout::fromMillis(15000).take(), true};
  return RequestModel::create(RequestId(id), id, 0, rc, WebSocketRequest::create(std::move(p)).take()).take();
}

// Pointed at the plain echo endpoint the subscription is never acked, so it stays parked until closed.
RequestModel parkedSubscription(const std::string &url, const std::string &id) {
  GraphQlRequest::Parts gp{Url::create(url).take(), {}, {}, Auth::none(), GqlSubTransport::Ws,
                           "graphql-transport-ws"};
  gp.op.query = "subscription { n }";
  gp.op.operation = GqlOperationType::Subscription;
  RequestConfig rc{Timeout::fromMillis(15000).take(), true};
  return RequestModel::create(RequestId(id), id, 0, rc, GraphQlRequest::create(std::move(gp)).take()).take();
}
} // namespace

int main(int argc, char **argv) {
  std::string url = argc > 1 ? argv[1] : "ws://127.0.0.1:18090";
  std::printf("== ws_e2e (url=%s) ==\n", url.c_str());

  auto root = testfs::makeTempDir("ws_e2e");
  core::app::CoreApiClient::Config cfg;
  cfg.collectionRoot = root.string();
  auto client = core::app::CoreApiClient::create(std::move(cfg));

  WebSocketRequest::Parts p{Url::createWithSchemes(url, {"ws", "wss"}).take()};
  p.onOpenSend = {WsMessage{WsSendKind::Text, "ping"}};
  RequestConfig rc{Timeout::fromMillis(15000).take(), true};
  auto req = RequestModel::create(RequestId("ws1"), "ws", 0, rc,
                                  WebSocketRequest::create(std::move(p)).take())
                 .take();

  auto obs = std::make_shared<Collector>();
  auto exec = client->send(req, obs);
  check(exec.isOk(), "WS send accepted");

  // 1. onOpenSend "ping" echoed back as an inbound frame.
  check(obs->waitInbound("\"data\":\"ping\""), "WS received echoed onOpen frame (ping)");

  // 2. push a frame mid-session -> echoed back inbound.
  if (exec.isOk()) {
    auto s = client->sendStreamMessage(exec.value(), WsMessage{WsSendKind::Text, "hello"});
    check(s.isOk(), "WS push accepted");
    check(obs->waitInbound("\"data\":\"hello\""), "WS received echoed pushed frame (hello)");
  }

  // 3. close the session -> EvClosed terminal.
  if (exec.isOk()) {
    client->closeStream(exec.value(), 1000, "bye");
    check(obs->waitClosed(), "WS closed -> terminal event");
  }

  // 4. Handshake auth: a Bearer token resolved from {{var}} is applied to the handshake; the server echoes Authorization back.
  {
    VariableScope scope;
    scope.values["tok"] = "secret-w";
    client->setVariableScope(scope);
    WebSocketRequest::Parts ap{Url::createWithSchemes(url, {"ws", "wss"}).take()};
    ap.auth = Auth::bearer("{{tok}}").take();
    RequestConfig arc{Timeout::fromMillis(15000).take(), true};
    auto areq = RequestModel::create(RequestId("wsauth"), "wsauth", 0, arc,
                                     WebSocketRequest::create(std::move(ap)).take())
                    .take();
    auto aobs = std::make_shared<Collector>();
    auto aexec = client->send(areq, aobs);
    check(aexec.isOk(), "WS auth send accepted");
    check(aobs->waitInbound("Bearer secret-w"), "WS handshake applied resolved Bearer auth");
    if (aexec.isOk()) client->closeStream(aexec.value(), 1000, "bye");
    client->setVariableScope({});
  }

  // 5. Three live sessions on the ONE shared sender: push / close / cancel stay inside their own session.
  {
    auto oa = std::make_shared<Collector>(), ob = std::make_shared<Collector>(), oc = std::make_shared<Collector>();
    auto ea = client->send(wsReq(url, "wsA", "open-a"), oa);
    auto eb = client->send(wsReq(url, "wsB", "open-b"), ob);
    auto ec = client->send(wsReq(url, "wsC", "open-c"), oc);
    bool live = ea.isOk() && eb.isOk() && ec.isOk() && oa->waitInbound("\"data\":\"open-a\"") &&
                ob->waitInbound("\"data\":\"open-b\"") && oc->waitInbound("\"data\":\"open-c\"");
    check(live, "WS three sessions live at once");
    if (live) {
      client->sendStreamMessage(ea.value(), WsMessage{WsSendKind::Text, "only-a"});
      check(oa->waitInbound("\"data\":\"only-a\""), "WS push to A echoed on A");
      check(!ob->waitAny("only-a", 300) && !oc->waitAny("only-a", 1), "WS push to A reaches no other session");

      client->closeStream(ea.value(), 1000, "bye");
      check(oa->waitClosed(), "WS close A -> A terminal");
      client->cancel(ec.value());
      check(oc->waitClosed(), "WS cancel C -> C terminal");
      check(!ob->waitClosed(300), "WS close A + cancel C leave B open");

      auto s = client->sendStreamMessage(eb.value(), WsMessage{WsSendKind::Text, "after-a"});
      check(s.isOk() && ob->waitInbound("\"data\":\"after-a\""), "WS B still pushes after A and C ended");
      client->closeStream(eb.value(), 1000, "bye");
      check(ob->waitClosed(), "WS B still closable after A and C ended");
    }
  }

  // 6. Two parked GraphQL subscriptions on the ONE shared sender: closing A must end A only, and B stays closable.
  {
    auto oa = std::make_shared<Collector>(), ob = std::make_shared<Collector>();
    auto ea = client->send(parkedSubscription(url, "subA"), oa);
    auto eb = client->send(parkedSubscription(url, "subB"), ob);
    check(ea.isOk() && eb.isOk(), "GraphQL two subscriptions accepted");
    // closeStream is refused until that execution has published its session, so retry until it lands.
    auto closeWhenLive = [&](const RequestExecutionId &e) {
      for (int i = 0; i < 300; ++i) {
        if (client->closeStream(e, 1000, "bye").isOk()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return false;
    };
    if (ea.isOk() && eb.isOk()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(300)); // let both park past the handshake
      check(!oa->waitClosed(1) && !ob->waitClosed(1), "GraphQL both subscriptions parked");
      check(closeWhenLive(ea.value()) && oa->waitClosed(), "GraphQL close A -> A terminal");
      check(!ob->waitClosed(300), "GraphQL close A leaves B open");
      check(closeWhenLive(eb.value()) && ob->waitClosed(), "GraphQL B still closable after A ended");
    }
  }

  // 7. Teardown with sessions still open: destroying the client has to end them itself.
  {
    auto ow = std::make_shared<Collector>(), os = std::make_shared<Collector>();
    auto ew = client->send(wsReq(url, "wsLive", "open-live"), ow);
    auto es = client->send(parkedSubscription(url, "subLive"), os);
    check(ew.isOk() && es.isOk() && ow->waitInbound("\"data\":\"open-live\""), "WS session live before teardown");

    std::mutex mu;
    std::condition_variable cv;
    bool gone = false;
    std::thread closer([&] {
      client.reset();
      std::lock_guard<std::mutex> lk(mu);
      gone = true;
      cv.notify_all();
    });
    bool returned;
    {
      std::unique_lock<std::mutex> lk(mu);
      returned = cv.wait_for(lk, std::chrono::seconds(20), [&] { return gone; });
    }
    check(returned, "destroying the client ends its live sessions");
    if (!returned) { // the closer is parked inside the destructor: it can neither be joined nor abandoned
      std::error_code ec;
      fs::remove_all(root, ec);
      std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
      std::fflush(stdout);
      std::_Exit(1);
    }
    closer.join();
    check(ow->waitClosed(1) && os->waitClosed(1), "sessions open at teardown got their terminal event");
  }

  fs::remove_all(root);
  std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
