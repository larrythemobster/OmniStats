#include "core/pro/EntitlementService.hpp"

#include "core/config/Config.hpp"
#include "network/api/AccountClient.hpp"
#include "network/api/RemoteConfig.hpp"
#include "utils/ShutdownJoin.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <initializer_list>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>

namespace {
    using State = EntitlementSnapshot::State;
    using Json = nlohmann::json;

    bool ReadChoice(const Json& value, std::string& out, std::initializer_list<std::string_view> choices) {
        if (!value.is_string()) return false;
        out = value.get<std::string>();
        return std::find(choices.begin(), choices.end(), out) != choices.end();
    }

    bool ReadTime(const Json& value, int64_t& out) {
        return value.is_string() && RemoteConfig::ParseRfc3339Unix(value.get_ref<const std::string&>(), out);
    }
}

EntitlementSnapshot ParseEntitlementResponse(const OmniNet::Response& response) {
    const EntitlementSnapshot error{.state = State::Error};
    if (response.transportError || response.updateRequired) return error;
    if (response.status == 401) return {.state = State::SignedOut};
    if (response.status != 200 || response.body.size() > RemoteConfig::kMaxConfigPayloadBytes) return error;
    const auto root = Json::parse(response.body, nullptr, false);
    if (!root.contains("pro") || !root.contains("checked_at") ||
        !root.contains("offer_enabled") || !root["offer_enabled"].is_boolean()) return error;
    const auto& pro = root["pro"];
    if (!pro.contains("active") || !pro["active"].is_boolean() ||
        !pro.contains("cancel_at_period_end") || !pro["cancel_at_period_end"].is_boolean() ||
        !pro.contains("status") || !pro.contains("source") || !pro.contains("plan") || !pro.contains("expires_at")) return error;

    EntitlementSnapshot value;
    if (!ReadTime(root["checked_at"], value.checkedAtUnix) ||
        !ReadChoice(pro["status"], value.status, {"none", "active", "trialing", "past_due", "canceled", "expired", "refunded", "disputed", "revoked"})) return error;
    // An account with no entitlement row has a null source.
    if (!(value.status == "none" && pro["source"].is_null()) &&
        !ReadChoice(pro["source"], value.source, {"stripe", "founder", "gift", "referral", "kofi", "admin", "beta"})) return error;
    if (!pro["plan"].is_null() && !ReadChoice(pro["plan"], value.plan, {"monthly", "yearly", "lifetime", "gift", "referral", "beta", "admin"})) return error;
    if (!pro["expires_at"].is_null() && !ReadTime(pro["expires_at"], value.expiresAtUnix.emplace())) return error;
    value.offerEnabled = root["offer_enabled"].get<bool>();
    value.cancelAtPeriodEnd = pro["cancel_at_period_end"].get<bool>();
    value.state = pro["active"].get<bool>() ? State::Active : State::Inactive;
    if (value.IsPro() && value.status != "active" && value.status != "trialing") return error;
    return value;
}

struct EntitlementService::WorkerState : std::enable_shared_from_this<WorkerState> {
    std::shared_ptr<AccountClient> account;
    std::shared_ptr<RemoteConfig> config;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stop{false};
    bool refresh = false;
    int checkoutRetries = 0;
    EntitlementSnapshot snapshot;
    std::optional<EntitlementSnapshot> pinned;
    uint64_t generation = 0;

    EntitlementSnapshot Fetch(uint64_t expected) {
        if (!OmniNet::Available()) return {.state = State::Error};
        OmniNet::Request request;
        request.op = OmniNet::Op::Entitlements;
        request.shouldAbort = [this, expected] { return stop || account->Tokens().AuthGeneration() != expected; };
        const auto result = account->SendAuthenticated(std::move(request), AccountClient::AuthenticatedRequestPolicy::Entitlements);
        return ParseEntitlementResponse(result.response);
    }

    void Run() {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;
        const auto subscription = Config::SubscribeToRevision([weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                std::lock_guard lock(self->mutex);
                self->cv.notify_one();
            }
        });
        auto next = Clock::time_point::min();
        bool wasSignedIn = false;
        auto retryDelay = 15s;
        while (!stop) {
            const auto revision = Config::Revision();
            const auto current = account->Tokens().AuthGeneration();
            const bool signedIn = account->IsSignedIn();
            const bool approving = !signedIn && Config::HasAccountRefreshToken();
            std::unique_lock lock(mutex);
            if (signedIn != wasSignedIn || current != generation || refresh || Clock::now() >= next) {
                if (!signedIn || current != generation) {
                    checkoutRetries = 0;
                    retryDelay = 15s;
                }
                refresh = false;
                lock.unlock();
                auto value = signedIn ? Fetch(current) : EntitlementSnapshot{.state = State::SignedOut};
                if (account->Tokens().AuthGeneration() != current || account->IsSignedIn() != signedIn) continue;
                lock.lock();
                snapshot = std::move(value);
                generation = current;
                wasSignedIn = signedIn;
                if (snapshot.state == State::Error) {
                    next = Clock::now() + retryDelay;
                    retryDelay = (std::min)(retryDelay * 2, 900s);
                } else {
                    retryDelay = 15s;
                    next = signedIn ? Clock::now() + 6h : Clock::time_point::max();
                }
                // Stripe can redirect before the activation webhook reaches the server.
                if (snapshot.IsPro() || snapshot.state == State::SignedOut) checkoutRetries = 0;
                if (checkoutRetries > 0 && !refresh) {
                    next = Clock::now() + std::chrono::seconds(2 << (4 - checkoutRetries));
                    --checkoutRetries;
                }
            }
            // Device approval can complete just after the credential revision.
            const auto wake = [&] { return stop || refresh || Config::Revision() != revision; };
            if (approving)
                cv.wait_for(lock, 1s, wake);
            else if (signedIn)
                cv.wait_until(lock, next, wake);
            else
                cv.wait(lock, wake);
        }
    }
};

EntitlementService::EntitlementService(std::shared_ptr<AccountClient> account, std::shared_ptr<RemoteConfig> config)
    : m_state(std::make_shared<WorkerState>()) {
    m_state->account = std::move(account);
    m_state->config = std::move(config);
}

EntitlementService::~EntitlementService() {
    Stop();
}

void EntitlementService::Start() {
    if (m_thread.joinable() || m_detached) return;
    m_state->stop = false;
    m_thread = std::jthread([state = m_state] { state->Run(); });
}

void EntitlementService::Stop() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->stop = true;
    }
    m_state->cv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_thread, ShutdownJoin::Deadline(), "Entitlements")) m_detached = true;
}

void EntitlementService::RequestRefresh() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->refresh = true;
    }
    m_state->cv.notify_one();
}

void EntitlementService::RefreshAfterCheckout() {
    {
        std::lock_guard lock(m_state->mutex);
        m_state->refresh = true;
        m_state->checkoutRetries = 4;
    }
    m_state->cv.notify_one();
}

void EntitlementService::SetSnapshotForTesting(std::optional<EntitlementSnapshot> snapshot) {
    std::lock_guard lock(m_state->mutex);
    m_state->pinned = std::move(snapshot);
}

EntitlementSnapshot EntitlementService::Snapshot() const {
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->pinned) return *m_state->pinned;
    }
    const auto current = m_state->account->Tokens().AuthGeneration();
    const bool signedIn = m_state->account->IsSignedIn();
    const bool enabled = m_state->config->ProOfferEnabled();
    std::lock_guard lock(m_state->mutex);
    EntitlementSnapshot result;
    if (!signedIn)
        result.state = State::SignedOut;
    else if (current == m_state->generation && !m_state->stop)
        result = m_state->snapshot;
    result.offerEnabled = enabled && result.state != State::Unknown && result.state != State::Error &&
                          (result.checkedAtUnix == 0 || result.offerEnabled);
    return result;
}
