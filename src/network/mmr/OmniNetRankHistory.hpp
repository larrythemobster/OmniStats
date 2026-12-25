#pragma once

#include "core/accounts/RankHistorySource.hpp"

#include <memory>

class AccountClient;

class OmniNetRankHistory : public IRankHistorySource {
  public:
    explicit OmniNetRankHistory(std::shared_ptr<AccountClient> accountClient);

    bool Available() const override;
    std::optional<Histories> Fetch(const std::vector<std::string>& primaryIds,
                                   const std::function<bool()>& shouldAbort) override;

    static std::optional<Histories> Parse(const std::vector<std::string>& primaryIds, const std::string& body);

  private:
    std::shared_ptr<AccountClient> m_accountClient;
};
