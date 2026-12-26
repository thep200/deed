#pragma once

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

#include <ldap.h>

#include <nlohmann/json.hpp>

#include "core/domain/response/response_event.hpp"
#include "infra/transport/shared/cancel_token.hpp"
#include "infra/transport/typed_sender.hpp"

namespace core::infra::ldap_detail {
namespace d = core::domain;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

// Live sockets of ONE execute() call; cancel shutdown()s them. shutdown, never close: libldap still owns
// the fd (ldap_unbind closes it), so no fd-reuse race — same rule socket_abort.hpp documents for curl.
struct FdAbort {
  std::mutex mu;
  std::vector<int> fds;
  bool aborted = false;
  void add(int fd) {
    std::lock_guard<std::mutex> lk(mu);
    if (aborted) ::shutdown(fd, SHUT_RDWR); // cancel already landed -> kill the op it feeds
    fds.push_back(fd);
  }
  void del(int fd) {
    std::lock_guard<std::mutex> lk(mu);
    fds.erase(std::remove(fds.begin(), fds.end(), fd), fds.end());
  }
  void abort() {
    std::lock_guard<std::mutex> lk(mu);
    aborted = true;
    for (int fd : fds) ::shutdown(fd, SHUT_RDWR);
  }
};

// libldap connection over our fd. dtor: unregister from the abort list FIRST, then unbind (closes fd).
struct Conn {
  LDAP *ld = nullptr;
  int fd = -1;
  FdAbort *ab = nullptr;
  ~Conn() {
    if (ab && fd >= 0) ab->del(fd);
    if (ld) ldap_unbind_ext_s(ld, nullptr, nullptr); // owns + closes fd
    else if (fd >= 0) ::close(fd);
  }
};

struct Target {
  std::string host, port = "389", uri, err;
  bool tls = false, ok = false;
};

Target parseTarget(const std::string &raw);

// Cancel plumbing of ONE execute(): blocking steps poll tok/deadline, new sockets register in ab.
struct Ctx {
  CancelToken &tok;
  FdAbort &ab;
  Clock::time_point deadline;
};

// Failure slot: the step that returns false has filled it.
struct Failure {
  d::ErrorKind kind = d::ErrorKind::Internal;
  std::string msg;
};

// Protocol answer of a bind or a search; rc can be an LDAP error even when the step returned true.
struct Reply {
  int rc = 0;
  std::string diag;
};

bool openConn(const Target &t, bool verifyTls, bool startTls, const Ctx &ctx, Conn &out, Failure &fail);

enum class Wait { Msg, Cancelled, Deadline, Error };

Wait waitMsg(LDAP *ld, int msgid, int all, const Ctx &ctx, LDAPMessage **out, std::string &err);

std::string errText(int rc, const std::string &diag);

bool pumpFail(Wait w, const std::string &err, Failure &fail);

bool simpleBind(Conn &c, const std::string &dn, const std::string &pw, const Ctx &ctx, Reply &reply,
                Failure &fail);

// What every page of one search asks for; fixed across pages.
struct PageQuery {
  Conn &c;
  const d::LdapRequest &l;
  const std::string &filter;
  int sizeLimit;
  bool wantEntries;
  int pageSize;
  const Ctx &ctx;
};

// Where the pages report; entries and pages may be null.
struct PageOut {
  json *entries;
  int &count;
  int *pages;
  Reply &reply;
  Failure &fail;
};

bool runSearch(PageQuery q, const PageOut &out);

} // namespace core::infra::ldap_detail
