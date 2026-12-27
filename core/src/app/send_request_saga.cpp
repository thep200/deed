#include "core/app/send_request_saga.hpp"

#include "core/domain/auth/with_auth.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace core::app {
namespace d = core::domain;

namespace {

d::ErrorKind toErrorKind(d::ErrorCode c) {
  switch (c) {
  case d::ErrorCode::Cancelled: return d::ErrorKind::Cancelled;
  case d::ErrorCode::Timeout: return d::ErrorKind::Timeout;
  case d::ErrorCode::Network: return d::ErrorKind::Network;
  case d::ErrorCode::Tls: return d::ErrorKind::Tls;
  case d::ErrorCode::Parse: return d::ErrorKind::Parse;
  case d::ErrorCode::Unsupported: return d::ErrorKind::Unsupported;
  default: return d::ErrorKind::Internal;
  }
}

// One overload per JSON-carrying type; the template fallback is the deliberate "nothing to validate" default.
std::optional<d::JsonText> validatableJson(const d::HttpRequest &p) {
  std::optional<d::JsonText> out;
  p.body().match([&](auto &&b) {
    using B = std::decay_t<decltype(b)>;
    if constexpr (std::is_same_v<B, d::BodyRaw>)
      if (b.subtype == d::RawSubtype::Json) out = d::JsonText::of(b.text);
  });
  return out;
}
std::optional<d::JsonText> validatableJson(const d::GrpcRequest &p) {
  if (!p.message().empty()) return p.message();
  return std::nullopt;
}
std::optional<d::JsonText> validatableJson(const d::KafkaRequest &p) {
  // Producer value is always JSON; an empty (draft) value skips validation.
  std::optional<d::JsonText> out;
  p.match([&](auto &&spec) {
    using S = std::decay_t<decltype(spec)>;
    if constexpr (std::is_same_v<S, d::KafkaProduceSpec>) {
      if (!spec.message.value.value.empty()) out = d::JsonText::of(spec.message.value.value);
    }
  });
  return out;
}
std::optional<d::JsonText> validatableJson(const d::GraphQlRequest &p) {
  // Blank variables mean "none" (the sender puts {} on the wire), so only real text is validated.
  const d::JsonText &vars = p.op().variables;
  if (vars.text().find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
  return vars;
}
template <class T> std::optional<d::JsonText> validatableJson(const T &) { return std::nullopt; }

std::optional<d::JsonText> jsonToValidate(const d::RequestModel &m) {
  return m.match([](const auto &p) { return validatableJson(p); });
}

// Only for text that already parsed as JSON: its first significant byte then tells the kind of the value.
bool isJsonObjectOrNull(const std::string &t) {
  const size_t i = t.find_first_not_of(" \t\r\n", t.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0);
  return i == std::string::npos || t[i] == '{' || t[i] == 'n';
}
bool jsonShapeOk(const d::GraphQlRequest &p) { return isJsonObjectOrNull(p.op().variables.text()); }
template <class T> bool jsonShapeOk(const T &) { return true; }

struct FnSink final : d::IResponseSink {
  std::function<void(const d::ResponseEvent &)> fn;
  std::function<void(std::shared_ptr<d::ISessionControl>)> bind;
  void emit(const d::ResponseEvent &ev) override { fn(ev); }
  void bindSession(std::shared_ptr<d::ISessionControl> c) override { bind(std::move(c)); }
};

} // namespace

SendRequestSaga::SendRequestSaga(d::RequestExecutionId exec, d::RequestModel request, Deps deps,
                                 std::optional<d::ApiError> rejected)
    : exec_(std::move(exec)), request_(std::move(request)), deps_(std::move(deps)),
      rejected_(std::move(rejected)) {}

void SendRequestSaga::run(d::IRequestObserver &observer) {
  // Single emit path so cancel/validate paths and sender-driven events share state + cache side effects.
  auto emit = [&](const d::ResponseEvent &ev) {
    if (const auto *c = ev.get<d::EvCompleted>()) {
      if (deps_.cache) deps_.cache->put(request_.id(), c->summary);
      state_ = SagaState::Completed;
    } else if (const auto *f = ev.get<d::EvFailed>()) {
      state_ = f->error.kind == d::ErrorKind::Cancelled ? SagaState::Cancelled : SagaState::Failed;
    } else if (ev.is<d::EvClosed>()) {
      state_ = token_.cancelled() ? SagaState::Cancelled : SagaState::Completed;
    } else if (ev.is<d::EvMessage>() || ev.is<d::EvKafkaRecord>()) {
      state_ = SagaState::Streaming;
    }
    observer.onEvent(exec_, ev);
  };

  if (token_.cancelled()) {
    emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Cancelled, "cancelled", {}}}));
    return;
  }

  state_ = SagaState::Validating;
  if (rejected_) {
    emit(d::ResponseEvent(d::EvFailed{*rejected_}));
    return;
  }
  if (deps_.jsonValidator) {
    if (auto jt = jsonToValidate(request_)) {
      auto v = deps_.jsonValidator->validate(*jt);
      if (!v) {
        emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Parse, v.error().message, {}}}));
        return;
      }
      if (!request_.match([](const auto &p) { return jsonShapeOk(p); })) {
        emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Parse, "GraphQL variables must be a JSON object", {}}}));
        return;
      }
    }
  }

  // Senders only ever see none/basic/bearer; the token POST blocks this worker bounded by the
  // request's own timeout, and Cancel aborts it via token_.
  state_ = SagaState::Preparing;
  if (const auto *oauth = d::oauth2Of(request_)) {
    if (!deps_.tokenProvider) {
      emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Unsupported, "oauth2 not configured", {}}}));
      return;
    }
    auto tok = deps_.tokenProvider->bearerFor(*oauth, request_.config().timeout, token_);
    auto bearer = tok.isOk() ? d::Auth::bearer(tok.take())
                             : d::Result<d::Auth>::fail(tok.error());
    if (!bearer.isOk()) {
      emit(d::ResponseEvent(
          d::EvFailed{{toErrorKind(bearer.error().code), "oauth2 token: " + bearer.error().message, {}}}));
      return;
    }
    request_ = d::withAuth(request_, bearer.take());
  }

  domain::IRequestSender *picked = nullptr;
  for (auto *s : deps_.senders)
    if (s && s->supports(request_.type())) { picked = s; break; }
  if (!picked) {
    emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Unsupported, "no sender for request type", {}}}));
    return;
  }

  state_ = SagaState::Active;
  long long atMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       (deps_.clock ? deps_.clock->now() : std::chrono::steady_clock::now())
                           .time_since_epoch())
                       .count();
  emit(d::ResponseEvent(d::EvStarted{std::chrono::milliseconds(atMs)}));
  if (token_.cancelled()) {
    emit(d::ResponseEvent(d::EvFailed{{d::ErrorKind::Cancelled, "cancelled", {}}}));
    return;
  }

  // For duplex/stream sessions execute() blocks until close, keeping the saga alive so push/cancel
  // from other threads reach the control its sender bound for THIS execution.
  FnSink sink;
  sink.fn = emit;
  sink.bind = [this](std::shared_ptr<d::ISessionControl> c) { bindControl(std::move(c)); };
  bindControl(std::make_shared<d::NoSessionControl>()); // until (unless) the sender publishes its own
  d::Status s = picked->execute(request_, sink, token_);
  bindControl(nullptr); // session ended -> no more push/close routing
  // Sender failed without emitting a terminal event -> synthesize one so the observer always sees a terminal.
  if (!s && !terminal())
    emit(d::ResponseEvent(d::EvFailed{{toErrorKind(s.error().code), s.error().message, {}}}));
}

void SendRequestSaga::bindControl(std::shared_ptr<d::ISessionControl> control) {
  std::lock_guard<std::mutex> lk(controlMu_);
  control_ = std::move(control);
}

// Copied out under the lock: callers reach into transport state, which must not run under controlMu_.
std::shared_ptr<d::ISessionControl> SendRequestSaga::control() const {
  std::lock_guard<std::mutex> lk(controlMu_);
  return control_;
}

void SendRequestSaga::cancel() {
  token_.cancel();
  // Unblock a live session so the blocked execute() returns (idempotent close).
  if (auto c = control()) c->close(1000, "cancelled");
}

domain::Status SendRequestSaga::push(domain::WsMessage m) {
  auto c = control();
  return c ? c->push(std::move(m)) : d::Status::fail({d::ErrorCode::Unsupported, "no sender"});
}
domain::Status SendRequestSaga::halfClose() {
  auto c = control();
  return c ? c->halfClose() : d::Status::fail({d::ErrorCode::Unsupported, "no sender"});
}
domain::Status SendRequestSaga::close(int code, std::string reason) {
  auto c = control();
  return c ? c->close(code, std::move(reason))
           : d::Status::fail({d::ErrorCode::Unsupported, "no sender"});
}

} // namespace core::app
