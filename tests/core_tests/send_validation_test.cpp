// A send that could only go out wrong (a value the variables made invalid, an unreadable environment) ends with the reason.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/app/core_api_client.hpp"
#include "infra/variables/domain_variable_resolver.hpp"
#include "saga_fakes.hpp"
#include "test_fs.hpp"
#include "test_observer.hpp"

namespace fs = std::filesystem;
using namespace core::domain;
using core::app::CoreApiClient;
using core::infra::DomainVariableResolver;

namespace {

int sv_pass = 0, sv_fail = 0;
#define SV_CHECK(cond, msg)                                                                        \
  do {                                                                                             \
    if (cond) { ++sv_pass; }                                                                       \
    else { ++sv_fail; std::printf("  FAIL: %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); } \
  } while (0)

bool has(const std::string &s, const std::string &part) { return s.find(part) != std::string::npos; }

RequestModel modelOf(RequestModel::Payload payload) {
  RequestConfig cfg{Timeout::fromMillis(1000).take(), true};
  return RequestModel::create(RequestId("req_sv"), "R", 0, cfg, std::move(payload)).take();
}
RequestModel wsModel(const std::string &url) {
  WebSocketRequest::Parts p{Url::create(url).take()};
  return modelOf(WebSocketRequest::create(std::move(p)).take());
}
RequestModel ldapModel(const std::string &url, bool startTls = false) {
  LdapRequest::Parts p{Url::create(url).take()};
  p.startTls = startTls;
  return modelOf(LdapRequest::create(std::move(p)).take());
}
RequestModel httpModel(const std::string &url, Auth auth = Auth::none()) {
  HttpRequest::Parts p{HttpMethod::Get, Url::create(url).take()};
  p.auth = std::move(auth);
  return modelOf(HttpRequest::create(std::move(p)).take());
}
RequestModel gqlModel(const std::string &url, const std::string &query, Auth auth = Auth::none()) {
  GraphQlRequest::Parts p{Url::create(url).take(), {}, {}, std::move(auth), GqlSubTransport::Http, ""};
  p.op.query = query;
  return modelOf(GraphQlRequest::create(std::move(p)).take());
}
RequestModel kafkaModel(const std::string &brokers, const std::string &topic) {
  KafkaProduceConfig cfg{KafkaTopic::create(topic).take()};
  KafkaMessage msg;
  msg.value = MessagePayload{"{}"};
  return modelOf(KafkaRequest::create(BrokerList::parse(brokers).take(), KafkaSecurity::plaintext(),
                                      KafkaRequest::Mode{KafkaProduceSpec{cfg, msg}})
                     .take());
}
Auth oauth2(const std::string &tokenUrl, const std::string &clientId) {
  AuthOAuth2 o;
  o.tokenUrl = tokenUrl;
  o.clientId = clientId;
  return Auth::oauth2(std::move(o)).take();
}
VariableScope scopeOf(std::initializer_list<std::pair<const std::string, std::string>> values) {
  VariableScope s;
  s.values = values;
  return s;
}
std::string bearerOf(const RequestModel &m) {
  std::string token;
  std::get<HttpRequest>(m.payload()).auth().match([&](auto &&x) {
    using T = std::decay_t<decltype(x)>;
    if constexpr (std::is_same_v<T, AuthBearer>) token = x.token;
  });
  return token;
}
std::string urlOf(const RequestModel &m) {
  return m.match([](const auto &p) -> std::string {
    using T = std::decay_t<decltype(p)>;
    if constexpr (std::is_same_v<T, GrpcRequest>) return p.target();
    else if constexpr (std::is_same_v<T, KafkaRequest>) return p.brokers().toBootstrapServers();
    else return p.url().raw();
  });
}

// One value per case that its factory rejects once the variable is in.
struct Rejection {
  std::string name;
  RequestModel model;
  VariableScope scope;
  std::string field, voMessage, tpl;
};
std::vector<Rejection> rejections() {
  return {
      {"ws scheme", wsModel("{{base}}/socket"), scopeOf({{"base", "http://host"}}), "ws.url",
       "websocket url must use ws/wss: http", "{{base}}/socket"},
      {"ldap scheme", ldapModel("{{base}}"), scopeOf({{"base", "http://host"}}), "url",
       "url scheme 'http' not allowed (ldap/ldaps)", "{{base}}"},
      {"ldap startTls", ldapModel("{{base}}", true), scopeOf({{"base", "ldaps://host"}}), "startTls",
       "startTls is for ldap:// only", "{{base}}"},
      {"oauth2 client", httpModel("http://h/x", oauth2("https://idp/token", "{{cid}}")), scopeOf({{"cid", ""}}),
       "auth.clientId", "oauth2 clientId required", "{{cid}}"},
      {"graphql query", gqlModel("http://h/gql", "{{q}}"), scopeOf({{"q", ""}}), "graphql.query",
       "graphql query required", "{{q}}"},
      {"kafka brokers", kafkaModel("{{host}}:9092", "t"), scopeOf({{"host", ""}}), "kafka.brokers",
       "invalid broker", "{{host}}:9092"},
      {"kafka topic", kafkaModel("h:9092", "{{topic}}"), scopeOf({{"topic", ""}}), "kafka.topic",
       "topic must not be empty", "{{topic}}"},
  };
}

void test_resolver_policies() {
  const DomainVariableResolver lenient;
  const DomainVariableResolver strict(DomainVariableResolver::OnInvalid::Fail);

  for (const auto &c : rejections()) {
    auto kept = lenient.resolve(c.model, c.scope);
    SV_CHECK(kept.isOk() && kept.value() == c.model, c.name + ": lenient keeps the unresolved value");

    auto bad = strict.resolve(c.model, c.scope);
    const std::string msg = bad.isOk() ? std::string() : bad.error().message;
    SV_CHECK(!bad.isOk() && bad.error().code == ErrorCode::Validation && bad.error().field == c.field,
             c.name + ": strict fails as a validation error on the field");
    SV_CHECK(has(msg, c.field + ": ") && has(msg, c.voMessage) && has(msg, "\"" + c.tpl + "\""),
             c.name + ": the message names the field, carries the value object's message and quotes the variable");

    auto absent = strict.resolve(c.model, VariableScope{});
    SV_CHECK(absent.isOk() && absent.value() == c.model, c.name + ": an absent variable is not a failure");
  }

  // The env grid saves "" for an alias left blank: a bearer/basic credential that resolves empty is unset, not invalid.
  for (const auto &m : {httpModel("http://h/x", Auth::bearer("{{tok}}").take()),
                        httpModel("http://h/x", Auth::basic("{{tok}}", "pw").take())}) {
    auto blank = strict.resolve(m, scopeOf({{"tok", ""}}));
    SV_CHECK(blank.isOk() && blank.value() == m, "strict: a bearer/basic credential left blank is kept as typed");
  }

  // Lenient resolves everything else around the value it keeps; strict resolves a valid request the same way.
  const auto mixed = httpModel("{{base}}/u", Auth::bearer("{{tok}}").take());
  auto partial = lenient.resolve(mixed, scopeOf({{"base", "http://h"}, {"tok", ""}}));
  SV_CHECK(partial.isOk() && urlOf(partial.value()) == "http://h/u" && bearerOf(partial.value()) == "{{tok}}",
           "lenient: the url resolves beside the kept bearer token");
  const auto fullScope = scopeOf({{"base", "http://h"}, {"tok", "abc"}});
  auto a = strict.resolve(mixed, fullScope), b = lenient.resolve(mixed, fullScope);
  SV_CHECK(a.isOk() && b.isOk() && a.value() == b.value() && urlOf(a.value()) == "http://h/u" &&
               bearerOf(a.value()) == "abc",
           "strict: a valid request resolves exactly like lenient");
  auto ws = strict.resolve(wsModel("{{base}}/socket"), scopeOf({{"base", "wss://host"}}));
  SV_CHECK(ws.isOk() && urlOf(ws.value()) == "wss://host/socket", "strict: a ws url that stays ws/wss resolves");

  // A password typed into the request must not be echoed when it is the user name that came out empty.
  AuthOAuth2 pw;
  pw.tokenUrl = "https://idp/token";
  pw.clientId = "cid";
  pw.grant = OAuth2Grant::Password;
  pw.username = "{{user}}";
  pw.password = "hunter2";
  auto leak = strict.resolve(httpModel("http://h/x", Auth::oauth2(pw).take()), scopeOf({{"user", ""}}));
  SV_CHECK(!leak.isOk() && has(leak.error().message, "{{user}}") && !has(leak.error().message, "hunter2"),
           "strict: the message quotes the empty field, not the password beside it");
}

struct Seen {
  std::mutex mu;
  int calls = 0;
  std::optional<RequestModel> last;

  int callCount() {
    std::lock_guard<std::mutex> lk(mu);
    return calls;
  }
  std::string lastUrl() {
    std::lock_guard<std::mutex> lk(mu);
    return last ? urlOf(*last) : std::string();
  }
  std::string lastBearer() {
    std::lock_guard<std::mutex> lk(mu);
    return last ? bearerOf(*last) : std::string();
  }
};

// Completes at once and keeps what it was handed, so a test can tell "sent resolved" from "sent as typed".
struct RecordingSender final : IRequestSender {
  RecordingSender(RequestType t, std::shared_ptr<Seen> s) : type(t), seen(std::move(s)) {}
  bool supports(RequestType t) const override { return t == type; }
  Status execute(const RequestModel &m, IResponseSink &sink, const ICancellationToken &) override {
    {
      std::lock_guard<std::mutex> lk(seen->mu);
      ++seen->calls;
      seen->last = m;
    }
    sink.emit(sagatest::completed());
    return core::domain::ok();
  }
  const RequestType type;
  const std::shared_ptr<Seen> seen;
};

std::unique_ptr<CoreApiClient> makeClient(const std::shared_ptr<Seen> &seen, CoreApiClient::Config cfg = {}) {
  std::vector<std::unique_ptr<IRequestSender>> senders;
  for (RequestType t : {RequestType::Http, RequestType::WebSocket, RequestType::Ldap, RequestType::GraphQl})
    senders.push_back(std::make_unique<RecordingSender>(t, seen));
  return CoreApiClient::create(std::move(cfg), std::move(senders));
}

struct Outcome {
  bool accepted = false, terminal = false, completed = false, failed = false;
  ErrorKind kind = ErrorKind::Internal;
  std::string message;
};
Outcome sendAndWait(CoreApiClient &client, const RequestModel &m) {
  auto obs = std::make_shared<testobs::Collector>();
  Outcome o;
  o.accepted = client.send(m, obs).isOk();
  o.terminal = o.accepted && obs->waitTerminal(20000);
  o.completed = obs->completed() != nullptr;
  if (const auto *f = obs->failed()) {
    o.failed = true;
    o.kind = f->error.kind;
    o.message = f->error.message;
  }
  return o;
}

void test_send_rejects_invalid_resolved_value() {
  auto seen = std::make_shared<Seen>();
  auto client = makeClient(seen);

  client->setVariableScope(scopeOf({{"base", "http://host"}}));
  for (const auto &m : {wsModel("{{base}}/socket"), ldapModel("{{base}}")}) {
    Outcome bad = sendAndWait(*client, m);
    SV_CHECK(bad.accepted && bad.terminal && bad.failed && !bad.completed && bad.kind == ErrorKind::Parse,
             "send: an http base in a ws/ldap url ends the execution as a failure");
    SV_CHECK(has(bad.message, "url: ") && has(bad.message, "\"" + urlOf(m) + "\""),
             "send: the failure names the field and quotes the variable");
  }
  SV_CHECK(seen->callCount() == 0, "send: neither request reached a sender");

  client->setVariableScope(scopeOf({{"base", "ws://host"}}));
  Outcome good = sendAndWait(*client, wsModel("{{base}}/socket"));
  SV_CHECK(good.completed && seen->callCount() == 1 && seen->lastUrl() == "ws://host/socket",
           "send: a valid value is resolved and sent as before");

  client->setVariableScope({});
  Outcome absent = sendAndWait(*client, wsModel("{{base}}/socket"));
  SV_CHECK(absent.completed && seen->callCount() == 2 && seen->lastUrl() == "{{base}}/socket",
           "send: an absent variable still goes out with its placeholder");
}

std::string bytesOf(const fs::path &p) {
  std::ifstream f(p, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
void writeBytes(const fs::path &p, const std::string &bytes) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f << bytes;
}
core::Environment envOf(const std::string &name, std::vector<core::EnvKey> keys) {
  core::Environment e;
  e.name = name;
  e.keys = std::move(keys);
  return e;
}

void test_unreadable_environment_fails_send(const fs::path &root) {
  auto seen = std::make_shared<Seen>();
  auto client = makeClient(seen, CoreApiClient::Config{root.string(), (root / "appconfig.json").string()});
  const fs::path devFile = root / "environments" / "Dev.json", globalFile = root / "environments" / "Global.json";
  const auto req = httpModel("{{base}}/x");

  client->environments().save(envOf("Dev", {{"base", "http://dev", true}}));
  const std::string devBytes = bytesOf(devFile);
  writeBytes(devFile, "{\"keys\":[{\"key\":\"base\",\"value\":\"http://d");
  client->session().setActiveEnv("Dev");

  client->refreshVariableScope();
  Outcome bad = sendAndWait(*client, req);
  SV_CHECK(bad.accepted && bad.terminal && bad.failed && bad.kind == ErrorKind::Parse && seen->callCount() == 0,
           "env: an unreadable active env fails the send before any sender");
  SV_CHECK(has(bad.message, "environment \"Dev\" could not be read") && !has(bad.message, "Global"),
           "env: the failure names the active env only (Global has no file)");
  SV_CHECK(has(bad.message, "not valid JSON (line 1, column ") && !has(bad.message, "http://d"),
           "env: the failure gives the position, never the value text the parser stopped on");

  auto schema = client->introspectGraphQl(gqlModel("{{base}}/gql", "query { x }"));
  SV_CHECK(!schema.isOk() && has(schema.error().message, "environment \"Dev\""),
           "env: schema introspection is refused for the same reason");
  GrpcRequest::Parts gp;
  gp.target = "{{base}}";
  auto methods = client->listGrpcMethods(GrpcRequest::create(std::move(gp)).take());
  SV_CHECK(!methods.isOk() && has(methods.error().message, "environment \"Dev\""),
           "env: gRPC method listing is refused for the same reason");

  client->setVariableScope(scopeOf({{"base", "http://manual"}}));
  Outcome manual = sendAndWait(*client, req);
  SV_CHECK(manual.completed && seen->lastUrl() == "http://manual/x", "env: an explicit scope replaces the failed one");

  writeBytes(devFile, devBytes); // repaired outside the app: no store call, so no epoch bump
  client->refreshVariableScope();
  Outcome repaired = sendAndWait(*client, req);
  SV_CHECK(repaired.completed && seen->lastUrl() == "http://dev/x",
           "env: the repaired file is read on the next refresh; a missing Global is normal");

  writeBytes(globalFile, "not json");
  client->environments().save(envOf("Other", {})); // any store write: the good snapshot above is cached per epoch
  client->refreshVariableScope();
  const int before = seen->callCount();
  Outcome global = sendAndWait(*client, req);
  SV_CHECK(global.failed && seen->callCount() == before && has(global.message, "environment \"Global\"") &&
               !has(global.message, "\"Dev\""),
           "env: an unreadable Global fails the send and is the one named");

  client->environments().remove("Global");
  client->session().setActiveEnv("Ghost");
  client->refreshVariableScope();
  Outcome ghost = sendAndWait(*client, req);
  SV_CHECK(ghost.completed && seen->lastUrl() == "{{base}}/x",
           "env: an active env with no file behaves as before (nothing resolves, the send goes out)");
}

// One value the key cannot decrypt is a warning (hasUnreadableVars), not an unreadable environment.
void test_undecryptable_value_still_sends(const fs::path &root) {
  auto seen = std::make_shared<Seen>();
  auto client = makeClient(seen, CoreApiClient::Config{root.string(), (root / "appconfig.json").string()});
  core::AppConfig cfg;
  cfg.encryptionKey = "k1";
  client->appConfig().save(cfg);
  client->environments().save(envOf("Prod", {{"TOKEN", "s3cret", true, true}, {"base", "http://prod", true}}));
  cfg.encryptionKey = "k2";
  client->appConfig().save(cfg);
  client->session().setActiveEnv("Prod");

  client->refreshVariableScope();
  Outcome o = sendAndWait(*client, httpModel("{{base}}/x", Auth::bearer("{{TOKEN}}").take()));
  SV_CHECK(client->hasUnreadableVars(), "enc: the wrong key leaves the value flagged as unreadable");
  SV_CHECK(o.completed && seen->callCount() == 1 && seen->lastUrl() == "http://prod/x" &&
               core::EnvironmentStore::isEncryptedValue(seen->lastBearer()),
           "enc: the send still goes out, with the rest of the env resolved");
}

// Export is not a send: it keeps the value the variables made invalid and resolves the rest.
void test_export_stays_lenient(const fs::path &root) {
  auto seen = std::make_shared<Seen>();
  auto client = makeClient(seen, CoreApiClient::Config{root.string(), (root / "appconfig.json").string()});
  client->environments().save(
      envOf("Dev", {{"base", "http://127.0.0.1:1", true}, {"tok", "", true}, {"cid", "", true}}));
  client->session().setActiveEnv("Dev");
  const auto blankBearer = httpModel("{{base}}/u", Auth::bearer("{{tok}}").take());
  const auto blankClient = httpModel("{{base}}/u", oauth2("https://idp/token", "{{cid}}"));

  const std::string curl = client->exportCurl(blankBearer);
  SV_CHECK(has(curl, "http://127.0.0.1:1/u") && has(curl, "{{tok}}"),
           "export: url resolved, the empty bearer token kept as typed");
  SV_CHECK(has(client->exportCurl(blankClient), "http://127.0.0.1:1/u"),
           "export: a request whose oauth2 client id came out empty still exports");

  client->refreshVariableScope();
  Outcome sent = sendAndWait(*client, blankBearer);
  SV_CHECK(sent.completed && seen->callCount() == 1 && seen->lastUrl() == "http://127.0.0.1:1/u" &&
               seen->lastBearer() == "{{tok}}",
           "send: a bearer token the env leaves blank goes out as typed, with the rest resolved");

  Outcome noClient = sendAndWait(*client, blankClient);
  SV_CHECK(noClient.failed && seen->callCount() == 1 &&
               has(noClient.message, "auth.clientId: oauth2 clientId required") && has(noClient.message, "\"{{cid}}\""),
           "send: the oauth2 request fails, no token can be fetched without a client id");

  auto schema = client->introspectGraphQl(gqlModel("{{base}}/gql", "query { x }", oauth2("https://idp/token", "{{cid}}")));
  SV_CHECK(!schema.isOk() && has(schema.error().message, "auth.clientId: oauth2 clientId required"),
           "export: schema introspection goes on the wire, so it fails like a send");
}

} // namespace

int run_send_validation_tests() {
  std::printf("[send_validation]\n");
  test_resolver_policies();
  test_send_rejects_invalid_resolved_value();
  for (auto test : {test_unreadable_environment_fails_send, test_undecryptable_value_still_sends,
                    test_export_stays_lenient}) {
    const fs::path root = testfs::makeTempDir("send_validation");
    test(root);
    fs::remove_all(root);
  }
  std::printf("  send_validation: %d passed, %d failed\n", sv_pass, sv_fail);
  return sv_fail;
}
