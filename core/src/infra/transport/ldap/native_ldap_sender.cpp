// Cancel model: WE own the socket — connect by hand, ldap_init_fd() hands it to libldap — so the cancel
// hook can shutdown() it, and every wait is a 100ms ldap_result tick re-checking the token. No blocking
// call survives a cancel, including a connect parked on a dead peer.
#include "infra/transport/ldap/native_ldap_sender.hpp"

#include <ldap.h>
#include <openldap.h> // ldap_init_fd + LDAP_PROTO_TCP (not in ldap.h)

#include <chrono>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "core/domain/response/response_event.hpp"
#include "infra/transport/shared/cancel_token.hpp"
#include "infra/transport/ldap/ldap_internal.hpp"

namespace core::infra {
namespace d = core::domain;
using nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace ldap_detail;

namespace {

// What the steps of one execute() share; failure is the slot every step writes.
struct Run {
  const d::LdapRequest &l;
  d::IResponseSink &sink;
  const Target &tgt;
  Ctx ctx;
  bool verify;
  Failure failure{};
};

// What the run has found so far; becomes the response body.
struct Found {
  Reply reply;
  json entries = json::array();
  int matched = 0, pages = 0;
  std::string verdict;
  int testRc = -1;
};

// Emits the terminal EvFailed; false = "already reported" for the bool-returning steps.
bool reportFailure(d::IResponseSink &sink, d::ErrorKind k, std::string m,
                   std::optional<int> code = std::nullopt) {
  sink.emit(d::ResponseEvent(d::EvFailed{{k, std::move(m), code}}));
  return false;
}

// false -> failure already reported.
bool bindAndSearch(Run &r, Conn &conn, Found &f) {
  if (!simpleBind(conn, r.l.bindDn(), r.l.bindPassword(), r.ctx, f.reply, r.failure))
    return reportFailure(r.sink, r.failure.kind, r.failure.msg);
  if (f.reply.rc != LDAP_SUCCESS)
    return reportFailure(r.sink, d::ErrorKind::Protocol, "bind: " + errText(f.reply.rc, f.reply.diag),
                         f.reply.rc);

  const std::string filter = d::composeLdapFilter(r.l.filter(), r.l.group());
  if (!runSearch({conn, r.l, filter, r.l.sizeLimit(), true, r.l.pageSize(), r.ctx},
                 {&f.entries, f.matched, &f.pages, f.reply, r.failure}))
    return reportFailure(r.sink, r.failure.kind, r.failure.msg);
  if (f.reply.rc != LDAP_SUCCESS && f.reply.rc != LDAP_SIZELIMIT_EXCEEDED)
    return reportFailure(r.sink, d::ErrorKind::Protocol, "search: " + errText(f.reply.rc, f.reply.diag),
                         f.reply.rc);

  f.verdict = f.matched > 0 ? "MATCH" : "NO_MATCH";
  return true;
}

// false -> cancelled mid-probe, already reported.
bool probeBaseFilter(Run &r, Conn &conn, Found &f) {
  int n2 = 0;
  Reply probe;
  const std::string filter = d::composeLdapFilter(r.l.filter(), "");
  if (!runSearch({conn, r.l, filter, 1, false, 0, r.ctx}, {nullptr, n2, nullptr, probe, r.failure})) {
    if (r.failure.kind == d::ErrorKind::Cancelled)
      return reportFailure(r.sink, r.failure.kind, r.failure.msg); // probe is best-effort otherwise
  } else if (n2 > 0) {
    f.verdict = "NOT_IN_GROUP";
  }
  return true;
}

// false -> failure already reported here, before c2 unbinds.
bool testBind(Run &r, Found &f) {
  std::string dn = f.entries[0].value("dn", "");
  if (dn.empty()) return reportFailure(r.sink, d::ErrorKind::Internal, "matched entry has no dn");
  Conn c2;
  if (!openConn(r.tgt, r.verify, r.l.startTls(), r.ctx, c2, r.failure))
    return reportFailure(r.sink, r.failure.kind, r.failure.msg);
  Reply test;
  if (!simpleBind(c2, dn, r.l.testPassword(), r.ctx, test, r.failure))
    return reportFailure(r.sink, r.failure.kind, r.failure.msg);
  f.testRc = test.rc;
  if (test.rc == LDAP_SUCCESS) f.verdict = "CREDENTIALS_OK";
  else if (test.rc == LDAP_INVALID_CREDENTIALS) {
    f.verdict = "INVALID_CREDENTIALS";
    if (!test.diag.empty()) f.reply.diag = test.diag;
  } else {
    return reportFailure(r.sink, d::ErrorKind::Protocol, "test bind: " + errText(test.rc, test.diag), test.rc);
  }
  return true;
}

void emitCompleted(d::IResponseSink &sink, Clock::time_point t0, Found &f) {
  const int finalRc = f.testRc >= 0 ? f.testRc : f.reply.rc;
  json body{{"verdict", f.verdict},       {"matched", f.matched}, {"resultCode", finalRc},
            {"diagnostic", f.reply.diag}, {"pages", f.pages},     {"entries", std::move(f.entries)}};
  d::ApiResponse resp;
  resp.statusCode = finalRc;
  resp.body = body.dump(2, ' ', false, json::error_handler_t::replace); // odd server bytes never throw
  resp.elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
  sink.emit(d::ResponseEvent(d::EvCompleted{std::move(resp)}));
}

} // namespace

d::Status NativeLdapSender::executeTyped(const d::RequestModel &resolved, const d::LdapRequest &l,
                                         d::IResponseSink &sink,
                                         const d::ICancellationToken &cancel) {
  const auto t0 = Clock::now();
  auto fail = [&](d::ErrorKind k, std::string m, std::optional<int> code = std::nullopt) {
    reportFailure(sink, k, std::move(m), code);
    return d::ok();
  };
  if (l.url().raw().empty()) return fail(d::ErrorKind::Protocol, "ldap url required");
  Target tgt = parseTarget(l.url().raw());
  if (!tgt.ok) return fail(d::ErrorKind::Protocol, tgt.err);

  // Cancel bridge (cancel_token.hpp): per-call token + fd abort list; the hook fires NOW if already cancelled.
  auto token = core::linkCancel(cancel);
  auto ab = std::make_shared<FdAbort>();
  cancel.onCancel([ab] { ab->abort(); });

  long long tmo = resolved.config().timeout.millis();
  if (tmo <= 0) tmo = 30000;
  const auto deadline = t0 + std::chrono::milliseconds(tmo);
  const bool verify = resolved.config().tlsEnabledDefault;

  Run run{l, sink, tgt, {*token, *ab, deadline}, verify};
  Conn conn;
  if (!openConn(tgt, verify, l.startTls(), run.ctx, conn, run.failure))
    return fail(run.failure.kind, run.failure.msg);

  Found found;
  if (!bindAndSearch(run, conn, found)) return d::ok();
  // Group set + 0 hits -> probe the BASE filter to tell "absent" from "present but not in the group".
  if (found.matched == 0 && !l.group().empty() && !probeBaseFilter(run, conn, found)) return d::ok();

  // Bind-test (search-then-bind): exactly one match -> re-bind as that DN on a FRESH connection.
  if (!l.testPassword().empty() && found.matched > 0) {
    if (found.matched > 1) found.verdict = "AMBIGUOUS"; // refuse to guess which DN owns the password
    else if (!testBind(run, found)) return d::ok();
  }

  emitCompleted(sink, t0, found);
  return d::ok();
}

} // namespace core::infra
