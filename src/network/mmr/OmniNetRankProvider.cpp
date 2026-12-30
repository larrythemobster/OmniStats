#include "network/mmr/OmniNetRankProvider.hpp"
#include "network/api/AccountClient.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/mmr/MmrServiceDetail.hpp"
#include "core/config/Config.hpp"
#include "utils/PrivacyLog.hpp"

#include <nlohmann/json.hpp>
#include <limits>

using namespace MmrServiceDetail;

OmniNetRankProvider::OmniNetRankProvider(std::shared_ptr<AccountClient> accountClient,
                                         std::function<bool()> abortCheck,
                                         MmrTimings timings)
    : m_accountClient(std::move(accountClient)), m_abortCheck(std::move(abortCheck)), m_timings(timings) {}

bool OmniNetRankProvider::IsAvailable() const {
    if (!m_accountClient) return false;
    const auto config = Config::Read();
    if (!config.custom_api_enabled) return false;
    return m_accountClient->IsSignedIn();
}

CustomApiBatchResult OmniNetRankProvider::FetchBatch(const AssembledBatch& batch) {
    CustomApiBatchResult result;
    if (batch.requests.empty()) {
        result.httpResult = CustomApiFetchResult::DisabledOrNotReady;
        return result;
    }

    if (!OmniNet::Available() || !Config::ReadFlag(&ConfigData::custom_api_enabled)) {
        result.httpResult = CustomApiFetchResult::DisabledOrNotReady;
        return result;
    }

    const auto reqBody = BuildCustomApiBatchJson(batch);
    if (reqBody.at("players").empty()) {
        result.httpResult = CustomApiFetchResult::UnusableData;
        return result;
    }
    const std::string reqBodyStr = reqBody.dump();
    if (!m_accountClient) {
        result.httpResult = CustomApiFetchResult::DisabledOrNotReady;
        return result;
    }

    auto& accountClient = *m_accountClient;
    if (!accountClient.IsSignedIn()) {
        result.httpResult = CustomApiFetchResult::DisabledOrNotReady;
        return result;
    }

    OmniNet::Request req;
    req.op = OmniNet::Op::Ranks;
    req.payload = reqBodyStr;
    req.shouldAbort = m_abortCheck;
    const auto auth = accountClient.SendAuthenticated(std::move(req), AccountClient::AuthenticatedRequestPolicy::Ranks);
    const auto& resp = auth.response;
    result.httpCode = resp.status;
    if (resp.updateRequired) {
        result.updateRequired = true;
        result.httpResult = CustomApiFetchResult::DisabledOrNotReady;
        return result;
    }
    if (auth.missingCredentials || auth.refreshFailed || auth.signedOut) {
        result.httpResult = auth.signedOut || !accountClient.IsSignedIn()
                                ? CustomApiFetchResult::AuthFailure
                                : CustomApiFetchResult::TransientError;
        return result;
    }

    if (resp.transportError != 0) {
        result.httpResult = CustomApiFetchResult::TransientError;
        return result;
    }
    if (resp.status == 403) {
        result.httpResult = CustomApiFetchResult::AuthFailure;
        return result;
    }
    const bool serverFailure = resp.status >= 500 && resp.status <= 599;
    if (resp.status != 200 && resp.status != 429 && !serverFailure) {
        result.httpResult = CustomApiFetchResult::UnusableData;
        return result;
    }

    const auto jsonResp = nlohmann::json::parse(resp.body, nullptr, false);
    const auto error = jsonResp.find("error");
    const bool hasError = error != jsonResp.end() && error->is_object();
    if (resp.retryAfterSeconds > 0) {
        result.retryAfter = std::chrono::seconds(resp.retryAfterSeconds);
    } else if (hasError) {
        const auto delay = error->find("retry_after_seconds");
        if (delay != error->end() && delay->is_number_integer()) {
            const auto seconds = delay->get<int64_t>();
            if (seconds > 0 && seconds <= (std::numeric_limits<int>::max)())
                result.retryAfter = std::chrono::seconds(seconds);
        }
    }
    if (resp.status == 429) {
        result.httpResult = CustomApiFetchResult::RateLimited;
        if (result.retryAfter.count() == 0) result.retryAfter = m_timings.rateLimitLockoutMinimum;
        return result;
    }
    if (hasError && error->contains("code") && error->at("code") == "maintenance") {
        result.httpResult = CustomApiFetchResult::Maintenance;
        if (result.retryAfter.count() == 0) result.retryAfter = m_timings.apiMaintenanceDelay;
        if (const auto msg = error->find("message"); msg != error->end() && msg->is_string())
            result.maintenanceMessage = msg->get<std::string>();
        if (result.maintenanceMessage.empty()) result.maintenanceMessage = "Rank checks are paused for maintenance.";
        return result;
    }
    if (serverFailure) {
        result.httpResult = CustomApiFetchResult::TransientError;
        return result;
    }
    if (jsonResp.is_discarded() || hasError) {
        result.httpResult = CustomApiFetchResult::UnusableData;
        if (hasError) result.playerResults = ParseCustomApiBatchResponse(batch.requests, jsonResp);
        return result;
    }

    result.playerResults = ParseCustomApiBatchResponse(batch.requests, jsonResp);
    result.httpResult = CustomApiFetchResult::SuccessFinished;
    return result;
}
