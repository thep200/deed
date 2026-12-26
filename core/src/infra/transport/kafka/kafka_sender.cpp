// <rdkafkacpp.h> stays confined to src/infra/transport/kafka (layering_gate).
#include "infra/transport/kafka/kafka_sender.hpp"

#include <string>

#include "infra/transport/kafka/kafka_conf.hpp"

namespace core::infra {
namespace d = core::domain;
using namespace kafka_detail;

d::Status KafkaSender::executeTyped(const d::RequestModel &resolved, const d::KafkaRequest &k,
                                    d::IResponseSink &sink, const d::ICancellationToken &cancel) {
  const std::string bootstrap = k.brokers().toBootstrapServers();
  const auto requestTimeout = resolved.config().timeout.value();
  const KafkaCall call{bootstrap, k.security(), sink, cancel, requestTimeout, registry_};
  k.match(overloaded{
      [&](const d::KafkaProduceSpec &p) { produce(call, p); },
      [&](const d::KafkaConsumeSpec &c) { consume(call, c); },
  });
  return d::ok();
}

} // namespace core::infra
