#pragma once

#include "core/domain/ports/driven/i_variable_resolver.hpp"

namespace core::infra {

class DomainVariableResolver final : public domain::IVariableResolver {
public:
  // For a value its factory rejects once the variables are in: KeepOriginal leaves it unresolved, Fail fails resolve().
  enum class OnInvalid { KeepOriginal, Fail };

  explicit DomainVariableResolver(OnInvalid onInvalid = OnInvalid::KeepOriginal) : onInvalid_(onInvalid) {}

  domain::Result<domain::RequestModel> resolve(const domain::RequestModel &model,
                                               const domain::VariableScope &scope) const override;

private:
  OnInvalid onInvalid_;
};

} // namespace core::infra
