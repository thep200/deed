#pragma once

#include "infra/transport/http/native_http_sender.hpp"
#include "infra/transport/typed_sender.hpp"

namespace core::infra {

// Shared by concurrent sends: a subscription's session + token live on the execute() stack, never in members.
class NativeGraphQlSender final : public TypedSender<domain::GraphQlRequest> {
protected:
  domain::Status executeTyped(const domain::RequestModel &resolved,
                              const domain::GraphQlRequest &gql, domain::IResponseSink &sink,
                              const domain::ICancellationToken &cancel) override;

private:
  domain::Status runSubscription(const domain::RequestModel &resolved,
                                 const domain::GraphQlRequest &gql, domain::IResponseSink &sink,
                                 const domain::ICancellationToken &cancel);

  NativeHttpSender http_; // query/mutation over native HTTP (cpr on domain types)
};

} // namespace core::infra
