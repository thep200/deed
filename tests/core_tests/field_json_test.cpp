#include <cstdio>
#include <string>

#include "core/infra/serialization/field_json.hpp"

using namespace core;

namespace {
int g_pass = 0, g_fail = 0;
void check(bool ok, const char *msg) {
  if (ok) ++g_pass;
  else { ++g_fail; std::printf("  FAIL[field_json]: %s\n", msg); }
}
} // namespace

int run_field_json_tests() {
  using namespace core::domain;

  // Headers: flat object, "//" key prefix = disabled, legacy [{key,value,enabled}] still reads.
  {
    std::vector<Header> hs;
    hs.push_back(Header::create("X-A", "1", true).take());
    hs.push_back(Header::create("X-B", "2", false).take());
    HeaderList list(std::move(hs));
    std::string txt = serial::headersToJson(list);
    check(txt.find("\"//X-B\": \"2\"") != std::string::npos && txt.find("enabled") == std::string::npos,
          "headers dump is a flat object with // prefix");
    auto rt = serial::jsonToHeaders(txt); // keys come back sorted -> compare the canonical dump
    check(rt.isOk() && rt.value().size() == 2 && serial::headersToJson(rt.value()) == txt, "headers round-trip");
    auto legacy = serial::jsonToHeaders(R"([{"key":"X","value":"1","enabled":0}])");
    check(legacy.isOk() && legacy.value().size() == 1 && !legacy.value().items()[0].enabled(),
          "legacy headers array still reads");
    auto num = serial::jsonToHeaders(R"({"X-N": 5, "X-T": true, "X-Z": null})");
    check(num.isOk() && num.value().find("X-N")->value() == "5" && num.value().find("X-T")->value() == "true" &&
              num.value().find("X-Z")->value() == "",
          "non-string header values stringified");
    auto bad = serial::jsonToHeaders(R"({"bad header": "v"})");
    check(!bad.isOk(), "invalid header name rejected");
    auto empty = serial::jsonToHeaders("");
    check(empty.isOk() && empty.value().empty(), "empty headers -> empty list");
    check(serial::jsonToHeaders("{}").isOk() && serial::jsonToHeaders("[]").isOk(), "{} and legacy [] parse");
    check(!serial::jsonToHeaders("\"x\"").isOk() && !serial::jsonToHeaders("5").isOk(), "non-object headers rejected");
  }

  {
    std::vector<QueryParam> ps;
    ps.push_back(QueryParam::create("a", "1", true).take());
    ps.push_back(QueryParam::create("b", "", true).take());
    ps.push_back(QueryParam::create("c", "9", false).take());
    QueryParamList list(std::move(ps));
    std::string ptxt = serial::paramsToJson(list);
    auto rt = serial::jsonToParams(ptxt);
    check(rt.isOk() && rt.value().size() == 3 && serial::paramsToJson(rt.value()) == ptxt, "params round-trip");

    // URL bar query -> params text: decode, same key overwritten (+enabled), rest kept, fragment dropped.
    auto sp = serial::splitUrlQueryIntoParams("https://h/p?a=7&b=x+y&%20z=1&=skip#frag", R"({"a":"0","//c":"9"})");
    check(sp.isOk() && sp.value().changed && sp.value().url == "https://h/p", "split: url keeps part before ?");
    if (sp.isOk()) {
      auto merged = serial::jsonToParams(sp.value().paramsText).value();
      auto key = [&](const std::string &k) -> const QueryParam * {
        for (const auto &p : merged.items())
          if (p.key() == k) return &p;
        return nullptr;
      };
      check(key("a") && key("a")->value() == "7" && key("a")->enabled(), "split: same key overwritten");
      check(key("b") && key("b")->value() == "x y", "split: '+' decoded");
      check(key(" z") && key(" z")->value() == "1", "split: %20 decoded");
      check(key("c") && !key("c")->enabled() && key("c")->value() == "9", "split: disabled line kept");
      check(merged.size() == 4, "split: empty key skipped");
    }
    auto noq = serial::splitUrlQueryIntoParams("https://h/p", "{}");
    check(noq.isOk() && !noq.value().changed && noq.value().url == "https://h/p", "split: no ? -> unchanged");
    auto dis = serial::splitUrlQueryIntoParams("https://h/p?a=1", R"({"//a":"0"})");
    check(dis.isOk() && serial::jsonToParams(dis.value().paramsText).value().items()[0].enabled(),
          "split: disabled same key re-enabled");
  }

  {
    auto md = GrpcMetadata::create({{"x-trace", "1", true}, {"authorization", "Bearer t", false}}).take();
    std::string txt = serial::metadataToJson(md);
    check(txt.find("\"//authorization\"") != std::string::npos, "metadata disabled -> // prefix");
    auto rt = serial::jsonToMetadata(txt);
    check(rt.isOk() && rt.value().entries().size() == 2 && serial::metadataToJson(rt.value()) == txt, "metadata round-trip");
    check(serial::jsonToMetadata(R"({"//Bad Key": "v"})").isOk(), "disabled metadata skips key validation");
    check(!serial::jsonToMetadata(R"({"Bad Key": "v"})").isOk(), "enabled metadata key validated");
    auto legacy = serial::jsonToMetadata(R"([{"key":"x-a","value":"1","enabled":1}])");
    check(legacy.isOk() && legacy.value().entries().size() == 1, "legacy metadata array reads");
  }

  {
    KafkaMessage m;
    m.key = MessageKey{"k1"};
    m.value.value = "{\"a\":1}";
    m.headers = {{"h1", "v1", true}, {"h2", "v2", false}};
    std::string txt = serial::kafkaMessageToJson(m);
    check(txt.find("\"//h2\": \"v2\"") != std::string::npos, "kafka headers dump as flat object");
    auto rt = serial::jsonToKafkaMessage(txt);
    check(rt.isOk() && rt.value().headers.size() == 2 && serial::kafkaMessageToJson(rt.value()) == txt,
          "kafka message headers round-trip");
    auto legacy = serial::jsonToKafkaMessage(R"({"key":"","value":{},"headers":[{"key":"h","value":"v","enabled":1}]})");
    check(legacy.isOk() && legacy.value().headers.size() == 1, "kafka legacy headers array reads");
    KafkaProduceConfig c{KafkaTopic::create("t").take()};
    c.extra = {{"e1", "1", true}, {"e2", "2", false}};
    std::string ctxt = serial::kafkaProduceConfigToJson(c);
    auto rc = serial::jsonToKafkaProduceConfig(ctxt);
    check(rc.isOk() && rc.value().extra.size() == 2 && serial::kafkaProduceConfigToJson(rc.value()) == ctxt,
          "kafka produce extra round-trip");
  }

  {
    auto none = serial::jsonToAuth(serial::authToJson(Auth::none()));
    check(none.isOk() && none.value() == Auth::none(), "auth none round-trip");
    Auth basic = Auth::basic("u", "p").take();
    auto rb = serial::jsonToAuth(serial::authToJson(basic));
    check(rb.isOk() && rb.value() == basic, "auth basic round-trip");
    Auth bearer = Auth::bearer("tok").take();
    auto rbe = serial::jsonToAuth(serial::authToJson(bearer));
    check(rbe.isOk() && rbe.value() == bearer, "auth bearer round-trip");
    check(serial::authToJson(basic).find("\"basic\": {") == std::string::npos &&
              serial::authToJson(basic).find("\"username\"") != std::string::npos,
          "auth json is flat (no nested sub-object)");
    check(!serial::jsonToAuth(R"({"type":"basic","basic":{"username":"u","password":"p"}})").isOk(),
          "nested auth shape rejected");
    check(!serial::jsonToAuth(R"({"type":"apikey","key":"k"})").isOk(), "unknown auth type rejected");

    AuthOAuth2 occ;
    occ.tokenUrl = "https://idp/token"; occ.clientId = "cid"; occ.clientSecret = "s"; occ.scope = "r";
    Auth oauthCc = Auth::oauth2(occ).take();
    auto rcc = serial::jsonToAuth(serial::authToJson(oauthCc));
    check(rcc.isOk() && rcc.value() == oauthCc, "auth oauth2 (client_credentials) round-trip");
    AuthOAuth2 opw = occ;
    opw.grant = OAuth2Grant::Password; opw.username = "u"; opw.password = "p";
    opw.clientAuth = OAuth2ClientAuth::Body;
    Auth oauthPw = Auth::oauth2(opw).take();
    auto rpw = serial::jsonToAuth(serial::authToJson(oauthPw));
    check(rpw.isOk() && rpw.value() == oauthPw, "auth oauth2 (password/body) round-trip");
    auto defs = serial::jsonToAuth(R"({"type":"oauth2","tokenUrl":"https://t","clientId":"c"})");
    check(defs.isOk(), "oauth2 minimal parses (defaults)");
    check(!serial::jsonToAuth(R"({"type":"oauth2","tokenUrl":"t","clientId":"c","grant":"implicit"})").isOk(),
          "oauth2 unknown grant rejected");
    check(!serial::jsonToAuth(R"({"type":"oauth2","tokenUrl":"t","clientId":"c","clientAuth":"query"})").isOk(),
          "oauth2 unknown clientAuth rejected");
  }

  // Kafka record display: non-UTF8 must never throw — it renders inside a noexcept observer (regression: Avro-binary value crash).
  {
    KafkaRecord r;
    r.topic = "t";
    r.value = "{\"a\":1}";
    std::string plain = serial::kafkaRecordToDisplayJson(r);
    check(plain.find("valueEncoding") == std::string::npos, "record display: no encoding key when plain");
    r.valueEncoding = "avro (id 7)";
    check(serial::kafkaRecordToDisplayJson(r).find("avro (id 7)") != std::string::npos,
          "record display: valueEncoding shown");
    KafkaRecord bin;
    bin.topic = "t";
    bin.value = std::string("\x00\x01\xff\xfe", 4); // invalid UTF-8 + NULs
    std::string out = serial::kafkaRecordToDisplayJson(bin);
    check(!out.empty(), "record display: non-UTF8 bytes render (no throw)");
  }

  {
    Body raw = Body::raw(RawSubtype::Json, "{\"k\":1}");
    auto rr = serial::jsonToBody(serial::bodyToJson(raw));
    check(rr.isOk() && rr.value() == raw, "body raw(json) round-trip");
    Body form = Body::formUrlEncoded({{"a", "1", true}, {"b", "2", false}});
    std::string ftxt = serial::bodyToJson(form);
    check(ftxt.find("\"//b\": \"2\"") != std::string::npos, "form fields dump as flat object");
    auto rf = serial::jsonToBody(ftxt);
    check(rf.isOk() && serial::bodyToJson(rf.value()) == ftxt, "body form-urlencoded round-trip");
    auto legacyForm = serial::jsonToBody(
        R"({"mode":"form-urlencoded","formUrlEncoded":[{"key":"a","value":"1","enabled":1},{"key":"b","value":"2","enabled":0}]})");
    check(legacyForm.isOk() && serial::bodyToJson(legacyForm.value()) == ftxt, "legacy form array reads");
    auto eb = serial::bodyToEditor(form);
    auto fe = serial::bodyFromEditor(eb.mode, eb.content);
    check(eb.mode == "form-urlencoded" && fe.isOk() && serial::bodyToJson(fe.value()) == ftxt, "form editor round-trip");
    auto feLegacy = serial::bodyFromEditor(
        "form-urlencoded", R"([{"key":"a","value":"1","enabled":1},{"key":"b","value":"2","enabled":0}])");
    check(feLegacy.isOk() && serial::bodyToJson(feLegacy.value()) == ftxt, "form editor legacy array reads");
    Body mp = Body::multipart({{"f", PartKind::File, "", "/tmp/x", true}}).take();
    auto rm = serial::jsonToBody(serial::bodyToJson(mp));
    check(rm.isOk() && rm.value() == mp, "body multipart round-trip");
    Body bin = Body::binary("/tmp/blob").take();
    auto rbin = serial::jsonToBody(serial::bodyToJson(bin));
    check(rbin.isOk() && rbin.value() == bin, "body binary round-trip");
    auto rn = serial::jsonToBody(serial::bodyToJson(Body::none()));
    check(rn.isOk() && rn.value() == Body::none(), "body none round-trip");
  }

  {
    RequestConfig c{Timeout::fromMillis(12345).take(), false};
    auto rt = serial::jsonToConfig(serial::configToJson(c));
    check(rt.isOk() && rt.value() == c, "config round-trip");
  }

  std::printf("[field_json] %d passed, %d failed\n", g_pass, g_fail);
  return g_fail;
}
