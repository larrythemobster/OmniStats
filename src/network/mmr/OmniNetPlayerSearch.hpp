#pragma once

#include "core/accounts/PlayerSearch.hpp"

#include <memory>

class AccountClient;

class OmniNetPlayerSearch : public IPlayerSearch {
  public:
    explicit OmniNetPlayerSearch(std::shared_ptr<AccountClient> accountClient);

    Result Search(TrackedAccounts::Platform platform, const std::string& name,
                  const std::function<bool()>& shouldAbort) override;

  private:
    std::shared_ptr<AccountClient> m_accountClient;
};
