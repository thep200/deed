#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>

#include "core/app/core_api_client.hpp"
#include "core/domain/request/request_model.hpp" // build domain models directly for gql/sse/ws
#include "core/infra/import/importer.hpp"
#include "core/infra/serialization/field_json.hpp" // core::serial::kafkaRecordToDisplayJson

using core::app::CoreApiClient;
namespace d = core::domain;

namespace {

// Blocking observer: prints unary responses / errors / stream frames and signals terminal + inbound.
class CliObserver final : public d::IRequestObserver {
public:
  void onEvent(d::RequestExecutionId, const d::ResponseEvent &ev) noexcept override {
    std::lock_guard<std::mutex> lk(m_);
    if (const auto *c = ev.get<d::EvCompleted>()) {
      if (streamOpen_) std::cout << "\n]\n";
      printResponse(c->summary);
      finish(true);
    } else if (const auto *f = ev.get<d::EvFailed>()) {
      if (streamOpen_) std::cout << "\n]\n";
      std::cout << "--- ERROR [" << (int)f->error.kind << "] ---\n" << f->error.message << "\n";
      finish(false);
    } else if (const auto *msg = ev.get<d::EvMessage>()) {
      if (!streamOpen_) { std::cout << "--- STREAM ---\n["; streamOpen_ = true; }
      std::cout << (frames_++ == 0 ? "\n  " : ",\n  ") << msg->payload;
      std::cout.flush();
      ++inbound_;
    } else if (const auto *rec = ev.get<d::EvKafkaRecord>()) {
      if (!streamOpen_) { std::cout << "--- STREAM ---\n["; streamOpen_ = true; }
      std::cout << (frames_++ == 0 ? "\n  " : ",\n  ") << core::serial::kafkaRecordToDisplayJson(rec->record);
      std::cout.flush();
      ++inbound_;
    } else if (const auto *cl = ev.get<d::EvClosed>()) {
      if (streamOpen_) std::cout << "\n]";
      std::cout << "\n--- closed code=" << cl->code.value_or(0)
                << (cl->reason.empty() ? "" : (" reason=" + cl->reason)) << " ---\n";
      finish(true);
    }
    cv_.notify_all();
  }

  bool wait() {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [this] { return finished_; });
    return ok_;
  }
  bool waitFor(std::chrono::milliseconds to) {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, to, [this] { return finished_; });
  }
  void waitInbound(int n, std::chrono::milliseconds to) {
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait_for(lk, to, [&] { return inbound_ >= n || finished_; });
  }
  bool ok() {
    std::lock_guard<std::mutex> lk(m_);
    return ok_;
  }

private:
  void printResponse(const d::ApiResponse &r) {
    std::cout << "--- RESPONSE ---\nStatus: " << r.statusCode << "\nTime: " << r.elapsed.count()
              << "ms  Size: " << r.body.size() << " bytes\n";
    if (!r.headers.empty()) {
      std::cout << "Headers:\n";
      for (const auto &h : r.headers) std::cout << "  " << h.name << ": " << h.value << "\n";
    }
    std::cout << "Body:\n" << r.body << "\n";
  }
  void finish(bool ok) { finished_ = true; ok_ = ok; }
  std::mutex m_;
  std::condition_variable cv_;
  bool finished_ = false, ok_ = false, streamOpen_ = false;
  int frames_ = 0, inbound_ = 0;
};

int usage() {
  std::cerr << "apicli — headless driver for Core (domain stack)\n"
               "  apicli tree <root>\n"
               "  apicli send <root> <relPath> [streamSecs]\n"
               "  apicli resolve <root> <template>\n"
               "  apicli validate <jsonText>\n"
               "  apicli import-curl <curl command...>\n"
               "  apicli import-grpc <grpc spec...>\n"
               "  apicli import-graphql <query | curl...>\n"
               "  apicli import-ldap <ldapsearch command | ldap:// url>\n"
               "  apicli grpc-list <host:port>\n"
               "  apicli ws <url> [message]\n"
               "  apicli sse <url> [seconds]\n"
               "  apicli gql <url> <query...>\n";
  return 2;
}

void printTree(const core::TreeNode &n, int depth) {
  std::string indent(static_cast<size_t>(depth) * 2, ' ');
  if (n.isFolder) {
    std::cout << indent << (depth ? "v " : "") << n.name << "/\n";
    for (const auto &c : n.children) printTree(c, depth + 1);
  } else {
    std::cout << indent << "- " << n.name << " [" << core::toString(n.requestType) << " " << n.methodOrType
              << "]  (" << n.relPath << ")\n";
  }
}

std::string joinArgs(int argc, char **argv, int from) {
  std::string s;
  for (int i = from; i < argc; ++i) { if (i > from) s += " "; s += argv[i]; }
  return s;
}

// Send a domain model and print the result: unary waits; server-stream/SSE bounded-wait then cancel; WebSocket waits inbound then closes.
int sendDomain(CoreApiClient &client, const d::RequestModel &m, int streamSecs) {
  auto obs = std::make_shared<CliObserver>();
  client.refreshVariableScope();
  auto exec = client.send(m, obs);
  if (!exec) { std::cerr << "send error: " << exec.error().message << "\n"; return 1; }
  core::InteractionKind kind = client.interactionOf(m);
  if (kind == core::InteractionKind::Duplex) { // WebSocket
    obs->waitInbound(1, std::chrono::milliseconds(streamSecs * 1000));
    client.closeStream(exec.value(), 1000, "bye");
    obs->waitFor(std::chrono::milliseconds(4000));
    return 0;
  }
  if (kind == core::InteractionKind::ServerStream || kind == core::InteractionKind::BiDi) {
    if (!obs->waitFor(std::chrono::milliseconds(streamSecs * 1000))) {
      client.cancel(exec.value()); // open-ended (SSE) -> Stop after the window
      obs->wait();
    }
    return 0;
  }
  obs->wait();
  return obs->ok() ? 0 : 1;
}

// Client with stores for <root>; an unreadable settings file means defaults, so no key decrypts the env secrets.
std::unique_ptr<CoreApiClient> openCollection(const char *root) {
  CoreApiClient::Config cfg{root};
  cfg.responseCache = false; // the CLI has no .env limits: its disk cap must not evict the GUI's cached responses
  auto client = CoreApiClient::create(std::move(cfg));
  if (*root && client->appConfig().unreadable()) // an empty root builds a send-only client: no stores to ask
    std::cerr << "warning: app settings file is unreadable, using defaults (no encryption key)\n";
  return client;
}

int cmdTree(int, char **argv) {
  auto client = openCollection(argv[2]);
  printTree(client->collection().scanTree(), 0);
  return 0;
}

int cmdSend(int argc, char **argv) {
  auto client = openCollection(argv[2]);
  auto m = client->collection().loadRequest(argv[3]);
  std::cout << "Sending: " << m.name() << " (" << core::toString(m.type()) << ")\n";
  return sendDomain(*client, m, argc >= 5 ? std::atoi(argv[4]) : 8);
}

int cmdResolve(int argc, char **argv) {
  auto client = openCollection(argv[2]);
  std::cout << client->resolvePreview(joinArgs(argc, argv, 3)) << "\n";
  return 0;
}

int cmdGrpcList(int, char **argv) {
  auto client = CoreApiClient::create();
  core::domain::GrpcRequest::Parts p;
  p.target = argv[2]; // protoSource defaults to reflection
  auto res = client->listGrpcMethods(core::domain::GrpcRequest::create(std::move(p)).take());
  if (!res.isOk()) { std::cerr << "reflection error: " << res.error().message << "\n"; return 1; }
  for (const auto &m : res.value())
    std::cout << m.service << "/" << m.method << "  [" << core::domain::toString(m.type) << "]\n";
  return 0;
}

int cmdGql(int argc, char **argv) {
  auto client = CoreApiClient::create();
  d::GraphQlOperation op;
  op.query = joinArgs(argc, argv, 3);
  d::GraphQlRequest::Parts gp{d::Url::create(argv[2]).take(), op, d::HeaderList{}, d::Auth::none(),
                              d::GqlSubTransport::Http, ""};
  auto gql = d::GraphQlRequest::create(std::move(gp));
  if (!gql) { std::cerr << "model error: " << gql.error().message << "\n"; return 1; }
  auto m = d::RequestModel::create(d::RequestId(""), "CLI GraphQL", 0,
                                   d::RequestConfig{d::Timeout::fromMillis(1800000).take(), true},
                                   gql.take())
               .take();
  std::cout << "GraphQL: " << argv[2] << "\n";
  return sendDomain(*client, m, 8);
}

int cmdSse(int argc, char **argv) {
  auto client = CoreApiClient::create();
  std::vector<d::Header> hs;
  hs.push_back(d::Header::create("Accept", "text/event-stream").take()); // SSE trigger
  d::HttpRequest::Parts hp{d::HttpMethod::Get, d::Url::create(argv[2]).take(), d::PathVariableList{},
                           d::QueryParamList{}, d::HeaderList{std::move(hs)}, d::Body::none(),
                           d::Auth::none()};
  auto m = d::RequestModel::create(d::RequestId(""), "CLI SSE", 0,
                                   d::RequestConfig{d::Timeout::fromMillis(1800000).take(), true},
                                   d::HttpRequest::create(std::move(hp)).take())
               .take();
  std::cout << "SSE: " << argv[2] << "\n";
  return sendDomain(*client, m, argc >= 4 ? std::atoi(argv[3]) : 4);
}

int cmdWs(int argc, char **argv) {
  auto client = CoreApiClient::create();
  d::WebSocketRequest::Parts wp{d::Url::create(argv[2]).take()};
  std::string msg = argc >= 4 ? joinArgs(argc, argv, 3) : std::string();
  if (!msg.empty()) wp.onOpenSend.push_back({d::WsSendKind::Text, msg});
  auto ws = d::WebSocketRequest::create(std::move(wp));
  if (!ws) { std::cerr << "model error: " << ws.error().message << "\n"; return 1; }
  auto m = d::RequestModel::create(d::RequestId(""), "CLI WebSocket", 0,
                                   d::RequestConfig{d::Timeout::fromMillis(1800000).take(), true},
                                   ws.take())
               .take();
  std::cout << "Connecting: " << argv[2] << "\n";
  return sendDomain(*client, m, 8);
}

int cmdValidate(int argc, char **argv) {
  auto client = CoreApiClient::create();
  auto st = client->validateJson(d::JsonText::of(joinArgs(argc, argv, 2)));
  if (st.isOk()) { std::cout << "JSON OK\n"; return 0; }
  std::cout << "JSON error: " << st.error().message << "\n";
  return 1;
}

int cmdImportCurl(int argc, char **argv) {
  core::CurlImporter imp;
  auto r = imp.parse(joinArgs(argc, argv, 2));
  if (!r.ok || !r.model) { std::cerr << "Import error: " << r.error << "\n"; return 1; }
  const auto &h = std::get<core::domain::HttpRequest>(r.model->payload());
  std::cout << "Imported HTTP OK: " << core::domain::toString(h.method()) << " " << h.url().raw()
            << "\n  headers=" << h.headers().size() << " params=" << h.params().size()
            << " unknown=" << r.unknown.size() << "\n";
  for (const auto &u : r.unknown) std::cout << "  skipped: " << u << "\n";
  return 0;
}

int cmdImportGrpc(int argc, char **argv) {
  core::GrpcImporter imp;
  auto r = imp.parse(joinArgs(argc, argv, 2));
  if (!r.ok || !r.model) { std::cerr << "Import error: " << r.error << "\n"; return 1; }
  const auto &g = std::get<core::domain::GrpcRequest>(r.model->payload());
  std::cout << "Imported gRPC OK: target=" << g.target() << " (Service/Method picked after import)\n";
  return 0;
}

int cmdImportLdap(int argc, char **argv) {
  core::LdapImporter imp;
  auto r = imp.parse(joinArgs(argc, argv, 2));
  if (!r.ok || !r.model) { std::cerr << "Import error: " << r.error << "\n"; return 1; }
  const auto &l = std::get<core::domain::LdapRequest>(r.model->payload());
  std::cout << "Imported LDAP OK: " << l.url().raw() << (l.startTls() ? " (StartTLS)" : "")
            << "\n  bindDn=" << l.bindDn() << " baseDn=" << l.baseDn()
            << " scope=" << core::domain::toString(l.scope())
            << "\n  filter=" << core::domain::composeLdapFilter(l.filter(), l.group())
            << "\n  attrs=" << l.attributes().size() << " sizeLimit=" << l.sizeLimit()
            << " timeLimit=" << l.timeLimit() << " pageSize=" << l.pageSize() << "\n";
  for (const auto &u : r.unknown) std::cout << "  skipped: " << u << "\n";
  return 0;
}

int cmdImportGraphql(int argc, char **argv) {
  core::GraphQlImporter imp;
  auto r = imp.parse(joinArgs(argc, argv, 2));
  if (!r.ok || !r.model) { std::cerr << "Import error: " << r.error << "\n"; return 1; }
  const auto &g = std::get<core::domain::GraphQlRequest>(r.model->payload());
  std::cout << "Imported GraphQL OK: query: " << g.op().query << "\n";
  return 0;
}

// minArgc counts the program name and the command; fewer arguments fall through to usage().
struct Command {
  const char *name;
  int minArgc;
  int (*run)(int argc, char **argv);
};

const Command kCommands[] = {
    {"tree", 3, cmdTree},
    {"send", 4, cmdSend},
    {"resolve", 4, cmdResolve},
    {"grpc-list", 3, cmdGrpcList},
    {"gql", 4, cmdGql},
    {"sse", 3, cmdSse},
    {"ws", 3, cmdWs},
    {"validate", 3, cmdValidate},
    {"import-curl", 3, cmdImportCurl},
    {"import-grpc", 3, cmdImportGrpc},
    {"import-ldap", 3, cmdImportLdap},
    {"import-graphql", 3, cmdImportGraphql},
};

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) return usage();
  std::string cmd = argv[1];
  try {
    for (const Command &c : kCommands)
      if (cmd == c.name && argc >= c.minArgc) return c.run(argc, argv);
  } catch (const std::exception &e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
  return usage();
}
