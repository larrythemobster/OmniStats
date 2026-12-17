#pragma once

#include "core/pro/Entitlement.hpp"

#include <memory>
#include <optional>
#include <thread>

class AccountClient;
class RemoteConfig;
namespace OmniNet {
    struct Response;
}

EntitlementSnapshot ParseEntitlementResponse(const OmniNet::Response& response);

class EntitlementService {
  public:
    EntitlementService(std::shared_ptr<AccountClient> account, std::shared_ptr<RemoteConfig> config);
    ~EntitlementService();
    void Start();
    void Stop();
    void RequestRefresh();
    void RefreshAfterCheckout();
    EntitlementSnapshot Snapshot() const;
    void SetSnapshotForTesting(std::optional<EntitlementSnapshot> snapshot);

  private:
    struct WorkerState;
    std::shared_ptr<WorkerState> m_state;
    std::jthread m_thread;
    bool m_detached = false;
};
