// Header-only domain: this TU links NO core lib.
#include <cstdio>
#include <string>
#include <vector>

#include "core/domain/auth/auth.hpp"
#include "core/domain/body/body.hpp"
#include "core/domain/common/enabled_flag.hpp"
#include "core/domain/common/result.hpp"
#include "core/domain/common/strong_string.hpp"
#include "core/domain/graphql/graphql_request.hpp"
#include "core/domain/grpc/grpc_metadata.hpp"
#include "core/domain/grpc/grpc_request.hpp"
#include "core/domain/http/http_request.hpp"
#include "core/domain/kafka/kafka_request.hpp"
#include "core/domain/request/request_defaults.hpp"
#include "core/domain/request/request_model.hpp"
#include "core/domain/request/request_type.hpp"
#include "core/domain/ldap/ldap_request.hpp"
#include "core/domain/soap/soap_request.hpp"
#include "core/domain/values/header.hpp"
#include "core/domain/values/http_method.hpp"
#include "core/domain/values/json_text.hpp"
#include "core/domain/values/path_variable.hpp"
#include "core/domain/values/query_param.hpp"
#include "core/domain/values/timeout.hpp"
#include "core/domain/values/tls_config.hpp"
#include "core/domain/values/url.hpp"
#include "core/domain/ws/websocket_request.hpp"

using namespace core::domain;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                                                           \
  do {                                                                                             \
    if (cond) { ++g_pass; }                                                                        \
    else { ++g_fail; std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); }              \
  } while (0)

static void test_request_type_tokens() {
  std::printf("[request-type tokens]\n");
  const std::pair<core::RequestType, const char *> expect[] = {
      {core::RequestType::Http, "http"},     {core::RequestType::Grpc, "grpc"},
      {core::RequestType::GraphQl, "graphql"}, {core::RequestType::WebSocket, "ws"},
      {core::RequestType::Kafka, "kafka"},   {core::RequestType::Soap, "soap"},
      {core::RequestType::Ldap, "ldap"}};
  for (auto &[t, tok] : expect) {
    CHECK(core::toString(t) == tok, "toString token pinned");
    core::RequestType back;
    CHECK(core::parseRequestType(tok, back) && back == t, "parseRequestType round-trips");
  }
  core::RequestType rt;
  CHECK(!core::parseRequestType("nope", rt), "unknown token rejected");
}

static void test_default_payloads() {
  std::printf("[request defaults]\n");
  for (std::size_t i = 0; i < core::kRequestTypeCount; ++i) {
    auto t = static_cast<core::RequestType>(i);
    auto m = RequestModel::create(RequestId(""), "x", 0,
                                  RequestConfig{Timeout::fromMillis(1000).take(), true},
                                  defaultPayloadFor(t));
    CHECK(m.isOk() && m.value().type() == t, "defaultPayloadFor lands in the matching variant slot");
  }
}

static void test_result_and_common() {
  std::printf("[result/common]\n");
  auto okR = Result<int>::ok(42);
  CHECK(okR.isOk() && okR.value() == 42, "Result ok carries value");
  auto badR = Result<int>::fail({ErrorCode::Validation, "nope", "f"});
  CHECK(!badR.isOk() && badR.error().code == ErrorCode::Validation, "Result fail carries error");
  CHECK(badR.valueOr(7) == 7, "valueOr returns fallback on error");
  CHECK(ok().isOk(), "Status ok()");
  CHECK(!fail({ErrorCode::Internal, "x"}).isOk(), "Status fail()");

  using Rid = StrongString<struct RidTag>;
  Rid a{"req_1"}, b{"req_1"}, c{"req_2"};
  CHECK(a == b && a != c, "StrongString value equality");
  CHECK(std::hash<Rid>{}(a) == std::hash<Rid>{}(b), "StrongString hashable & stable");

  CHECK(EnabledFlag::fromInt(0).value() == false, "EnabledFlag 0 -> false");
  CHECK(EnabledFlag::fromInt(1).toInt() == 1, "EnabledFlag round-trip 1");
}

static void test_values() {
  std::printf("[values]\n");
  CHECK(Url::create("   ").value().empty(), "Url allows blank (draft) -> empty");
  auto u = Url::create("  https://api/x  ");
  CHECK(u.isOk() && u.value().raw() == "https://api/x", "Url trims & keeps");
  CHECK(u.value().scheme() == "https", "Url scheme extracted lowercased");
  CHECK(Url::create("{{base}}/x").value().startsWithPlaceholder(), "Url placeholder detected");
  CHECK(!Url::createWithSchemes("http://x", {"ws", "wss"}).isOk(), "Url scheme set rejects http for ws");
  CHECK(Url::createWithSchemes("{{base}}", {"ws", "wss"}).isOk(), "Url placeholder bypasses scheme check");

  CHECK(parseHttpMethod("post").value() == HttpMethod::Post, "method parse case-insensitive");
  CHECK(toString(HttpMethod::Delete) == "DELETE", "method toString");
  CHECK(!parseHttpMethod("FETCH").isOk(), "unknown method rejected");

  CHECK(!Timeout::fromMillis(0).isOk(), "timeout 0 rejected");
  CHECK(Timeout::fromMillis(1500).value().millis() == 1500, "timeout value");

  CHECK(Header::create("", "v", true).error().field == "header.name", "enabled header needs name");
  CHECK(Header::create("", "v", false).isOk(), "disabled header may be nameless");
  CHECK(!Header::create("bad name", "v").isOk(), "header name token validated");
  auto h = Header::create("Content-Type", "application/json").value();
  CHECK(h.name() == "Content-Type" && h.enabled(), "header fields");
  auto padded = Header::create(" \tX-Pad\r\n", " v ").value();
  CHECK(padded.name() == "X-Pad" && padded.value() == " v ", "header name trimmed, value kept");
  CHECK(Header::create("  ", "v", true).error().field == "header.name", "blank header name is empty after trim");

  HeaderList hl(std::vector<Header>{h, Header::create("X-Off", "1", false).value()});
  CHECK(hl.enabledOnly().size() == 1, "HeaderList enabledOnly");
  CHECK(hl.find("content-type").has_value(), "HeaderList case-insensitive find");

  CHECK(!QueryParam::create("", "v").isOk(), "enabled query param needs key");
  CHECK(!PathVariable::create("a b", "v").isOk(), "path var key validated");
  CHECK(JsonText::emptyObject().text() == "{}", "JsonText empty object");

  auto tls = TlsConfig::create(true, false, "", "cert.pem", "");
  CHECK(tls.hasClientCertWithoutKey(), "tls soft warning surfaced");
}

static void test_auth() {
  std::printf("[auth]\n");
  CHECK(Auth::none().isNone(), "auth none");
  CHECK(!Auth::basic("", "p").isOk(), "basic needs username");
  CHECK(!Auth::bearer("").isOk(), "bearer needs token");
  {
    AuthOAuth2 o;
    CHECK(!Auth::oauth2(o).isOk(), "oauth2 needs tokenUrl");
    o.tokenUrl = "https://t";
    CHECK(!Auth::oauth2(o).isOk(), "oauth2 needs clientId");
    o.clientId = "c";
    CHECK(Auth::oauth2(o).isOk(), "oauth2 cc minimal ok (secret optional)");
    o.grant = OAuth2Grant::Password;
    CHECK(!Auth::oauth2(o).isOk(), "oauth2 password grant needs credentials");
    o.username = "u"; o.password = "p";
    CHECK(Auth::oauth2(o).isOk(), "oauth2 password grant ok");
  }
  {
    // SOAP: lenient draft (empty url/envelope OK), version defaults 1.1, type token round-trips.
    SoapRequest::Parts sp{Url::create("").take()};
    auto s = SoapRequest::create(std::move(sp));
    CHECK(s.isOk(), "soap draft creates");
    CHECK(s.value().version() == SoapVersion::V1_1, "soap version defaults 1.1");
    CHECK(core::toString(core::RequestType::Soap) == "soap", "soap type token");
    core::RequestType rt;
    CHECK(core::parseRequestType("soap", rt) && rt == core::RequestType::Soap, "soap type parses");
  }
  {
    // LDAP: lenient draft (empty url OK), scope defaults Sub, type token round-trips.
    LdapRequest::Parts lp{Url::create("").take()};
    auto l = LdapRequest::create(std::move(lp));
    CHECK(l.isOk(), "ldap draft creates");
    CHECK(l.value().scope() == LdapScope::Sub, "ldap scope defaults sub");
    CHECK(l.value().filter() == "(objectClass=*)", "ldap filter defaults match-all");
    CHECK(core::toString(core::RequestType::Ldap) == "ldap", "ldap type token");
    core::RequestType rt;
    CHECK(core::parseRequestType("ldap", rt) && rt == core::RequestType::Ldap, "ldap type parses");
  }
  auto bearer = Auth::bearer("tok").value();
  CHECK(bearer == Auth::bearer("tok").value(), "auth value equality");
  CHECK(bearer != Auth::none(), "auth inequality across alternatives");

  std::string kind = bearer.match([](auto &&a) -> std::string {
    using T = std::decay_t<decltype(a)>;
    if constexpr (std::is_same_v<T, AuthNone>) return "none";
    else if constexpr (std::is_same_v<T, AuthBasic>) return "basic";
    else return "bearer";
  });
  CHECK(kind == "bearer", "auth match dispatches correct alternative");
}

static void test_body() {
  std::printf("[body]\n");
  CHECK(Body::none().isNone(), "body none");
  CHECK(Body::raw(RawSubtype::Json, "{}") == Body::raw(RawSubtype::Json, "{}"), "body raw equality");
  CHECK(Body::raw(RawSubtype::Json, "{}") != Body::raw(RawSubtype::Text, "{}"), "body subtype matters");
  CHECK(!Body::binary("").isOk(), "binary body needs path");
  CHECK(Body::binary("/tmp/x").isOk(), "binary body ok");
  std::vector<MultipartPart> parts{{"f", PartKind::File, "", "", true}};
  CHECK(!Body::multipart(parts).isOk(), "multipart file part needs filePath");
  auto form = Body::formUrlEncoded({{"k", "v", true}});
  std::string tag = form.match([](auto &&b) -> std::string {
    using T = std::decay_t<decltype(b)>;
    if constexpr (std::is_same_v<T, BodyFormUrlEncoded>) return "form";
    else return "other";
  });
  CHECK(tag == "form", "body match dispatches form");
}

static void test_grpc_graphql_ws_http() {
  std::printf("[requests]\n");
  CHECK(!GrpcMetadata::create({{"Bad Key", "v", true}}).isOk(), "grpc metadata key validated");
  CHECK(GrpcMetadata::create({{"x-trace-bin", "v", true}}).isOk(), "grpc -bin key allowed");
  CHECK(GrpcRequest::create({}).isOk(), "grpc allows empty target (draft; enforced at send)");
  GrpcRequest::Parts gp;
  gp.target = "localhost:50051";
  CHECK(GrpcRequest::create(gp).isOk(), "grpc with target ok");

  CHECK(!ProtoSource::files({}, {}).isOk(), "protoFiles needs a file");
  CHECK(ProtoSource::reflection().match([](auto &&s) {
    return std::is_same_v<std::decay_t<decltype(s)>, ProtoReflection>;
  }), "proto source match reflection");

  GraphQlRequest::Parts gq{Url::create("https://api/graphql").take(), {}, {}, Auth::none(),
                           GqlSubTransport::Http, ""};
  gq.op.query = "{ me { id } }";
  CHECK(GraphQlRequest::create(gq).isOk(), "graphql query ok");
  GraphQlRequest::Parts gqSub = gq;
  gqSub.op.operation = GqlOperationType::Subscription; // still Http -> must fail
  CHECK(!GraphQlRequest::create(gqSub).isOk(), "graphql subscription requires ws");

  CHECK(!WebSocketRequest::create({Url::create("http://x").take()}).isOk(), "ws rejects http scheme");
  CHECK(WebSocketRequest::create({Url::create("wss://x").take()}).isOk(), "wss ok");

  HttpRequest::Parts hp{HttpMethod::Post, Url::create("https://api/users").take()};
  hp.headers = HeaderList(std::vector<Header>{Header::create("Accept", "*/*").value()});
  hp.body = Body::raw(RawSubtype::Json, "{\"a\":1}");
  auto http = HttpRequest::create(std::move(hp));
  CHECK(http.isOk() && http.value().method() == HttpMethod::Post, "http request assembled");
}

static void test_kafka() {
  std::printf("[kafka]\n");
  CHECK(!BrokerList::parse("").isOk(), "brokers empty rejected");
  CHECK(!BrokerList::parse("localhost").isOk(), "brokers missing port rejected");
  auto bl = BrokerList::parse("h1:9092, h2:9093");
  CHECK(bl.isOk() && bl.value().brokers().size() == 2, "brokers parse 2 entries (whitespace trimmed)");
  CHECK(bl.value().toBootstrapServers() == "h1:9092,h2:9093", "brokers toBootstrapServers");

  CHECK(!KafkaTopic::create("").isOk(), "topic empty rejected");
  auto topic = KafkaTopic::create("demo-topic");
  CHECK(topic.isOk(), "topic ok");

  auto brokers = BrokerList::parse("localhost:9092").take();
  auto security = KafkaSecurity::plaintext();

  // Producer: partition -1(auto) OK / -2 rejected.
  {
    KafkaProduceConfig cfg{topic.value()};
    cfg.partition = KafkaPartition{-1};
    KafkaMessage msg;
    msg.value = MessagePayload{"{}"};
    auto r = KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaProduceSpec{cfg, msg}});
    CHECK(r.isOk(), "producer partition -1 (auto) ok");
    CHECK(r.value().kind() == KafkaClientKind::Producer, "kind() == Producer");

    cfg.partition = KafkaPartition{-2};
    auto bad = KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaProduceSpec{cfg, msg}});
    CHECK(!bad.isOk(), "producer partition -2 rejected");
  }

  // ConsumerGroup: empty -> auto "deed-tail-*"; non-empty kept as-is.
  {
    auto g1 = ConsumerGroup::create("");
    CHECK(g1.isOk() && g1.value().value().rfind("deed-tail-", 0) == 0, "empty group -> auto deed-tail-*");
    auto g2 = ConsumerGroup::create("my-group");
    CHECK(g2.isOk() && g2.value().value() == "my-group", "explicit group kept");
  }

  // Consumer invariants: topics non-empty; partition -1/nullopt/>=0 ok, -2 rejected; maxMessages>0; pollTimeout>0.
  {
    KafkaConsumeConfig cfg{{topic.value()}, std::nullopt, ConsumerGroup::create("").take()};
    auto ok = KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{cfg}});
    CHECK(ok.isOk(), "consumer subscribe (partition nullopt) ok");
    CHECK(ok.value().kind() == KafkaClientKind::Consumer, "kind() == Consumer");

    KafkaConsumeConfig noTopics{{}, std::nullopt, ConsumerGroup::create("").take()};
    CHECK(!KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{noTopics}}).isOk(),
          "consumer empty topics rejected");

    KafkaConsumeConfig assign{{topic.value()}, KafkaPartition{0}, ConsumerGroup::create("").take()};
    CHECK(KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{assign}}).isOk(),
          "consumer assign partition >=0 ok");

    KafkaConsumeConfig badPartition{{topic.value()}, KafkaPartition{-2}, ConsumerGroup::create("").take()};
    CHECK(!KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{badPartition}}).isOk(),
          "consumer partition -2 rejected");

    KafkaConsumeConfig badMax = cfg;
    badMax.maxMessages = 0;
    CHECK(!KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{badMax}}).isOk(),
          "consumer maxMessages=0 rejected");

    KafkaConsumeConfig badPoll = cfg;
    badPoll.pollTimeout = std::chrono::milliseconds(0);
    CHECK(!KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{badPoll}}).isOk(),
          "consumer pollTimeout<=0 rejected");
  }

  {
    KafkaConsumeConfig cfg{{topic.value()}, std::nullopt, ConsumerGroup::create("").take()};
    auto req = KafkaRequest::create(brokers, security, KafkaRequest::Mode{KafkaConsumeSpec{cfg}}).take();
    std::string which = req.match([](auto &&spec) -> std::string {
      using T = std::decay_t<decltype(spec)>;
      if constexpr (std::is_same_v<T, KafkaProduceSpec>) return "producer";
      else return "consumer";
    });
    CHECK(which == "consumer", "match() dispatches the held alternative");
  }
}

int main() {
  std::printf("== domain_tests ==\n");
  test_request_type_tokens();
  test_default_payloads();
  test_result_and_common();
  test_values();
  test_auth();
  test_body();
  test_grpc_graphql_ws_http();
  test_kafka();
  std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
