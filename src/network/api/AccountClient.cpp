#include "network/api/AccountClient.hpp"
#include "network/api/AuthJson.hpp"
#include "core/config/Config.hpp"
#include "core/config/AppVersion.hpp"
#include "network/omninet/OmniNet.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include "utils/ShutdownJoin.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <ctime>
#include <iostream>

struct AccountClient::WorkerState {
    StartAuthResult StartAuthorization();
    PollResult PollToken();
    void OpenVerificationBrowser();
    bool SendLogoutRequest(const std::string& refreshToken);
    bool ExchangeAPIKey(uint64_t generation);
    void WorkerLoop();

    DeviceIdentity m_identity;
    DeviceAuthFlow m_authFlow;
    TokenStore m_tokenStore;
    std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::deque<WorkerJob> m_workerQueue;
    std::atomic<bool> m_stopWorker{false};
    std::atomic<std::shared_ptr<TelemetryManager>> m_telemetry;
};

AccountClient::AccountClient() : m_state(std::make_shared<WorkerState>()) {
    EnsureSodiumInitialized();
    SyncFromConfig();
}

AccountClient::~AccountClient() {
    Shutdown();
}

AccountClient::StartAuthResult AccountClient::StartAuthorization() {
    return m_state->StartAuthorization();
}

AccountClient::PollResult AccountClient::PollToken() {
    return m_state->PollToken();
}

void AccountClient::OpenVerificationBrowser() {
    m_state->OpenVerificationBrowser();
}

void AccountClient::SetTelemetryManager(std::shared_ptr<TelemetryManager> tm) {
    m_state->m_telemetry.store(std::move(tm));
}

DeviceIdentity& AccountClient::Identity() {
    return m_state->m_identity;
}
DeviceAuthFlow& AccountClient::AuthFlow() {
    return m_state->m_authFlow;
}
TokenStore& AccountClient::Tokens() {
    return m_state->m_tokenStore;
}

bool AccountClient::EnsureDeviceKey(DeviceKeyPair* outKey) {
    return m_state->m_identity.EnsureDeviceKey(outKey);
}

AccountClient::StartAuthResult AccountClient::WorkerState::StartAuthorization() {
    return m_authFlow.StartAuthorization(m_identity, [this]() {
        return m_stopWorker.load(std::memory_order_relaxed);
    });
}

AccountClient::PollResult AccountClient::PollTokenOnce() {
    auto result = m_state->m_authFlow.PollTokenOnce(m_state->m_identity, m_state->m_tokenStore, [this]() {
        return m_state->m_stopWorker.load(std::memory_order_relaxed);
    });
    if (const auto telemetry = m_state->m_telemetry.load(); result.outcome == PollOutcome::Approved && telemetry) {
        telemetry->RecordMilestone(TelemetryManager::Milestone::AccountLinked);
    }
    return result;
}

AccountClient::PollResult AccountClient::WorkerState::PollToken() {
    auto result = m_authFlow.PollToken(m_identity, m_tokenStore, [this]() {
        return m_stopWorker.load(std::memory_order_relaxed);
    });
    if (const auto telemetry = m_telemetry.load(); result.outcome == PollOutcome::Approved && telemetry) {
        telemetry->RecordMilestone(TelemetryManager::Milestone::AccountLinked);
    }
    return result;
}

bool AccountClient::Refresh() {
    return RefreshUnlessCancelled({});
}

bool AccountClient::RefreshUnlessCancelled(const std::function<bool()>& cancelled) {
    return m_state->m_tokenStore.Refresh(
        m_state->m_identity,
        [this, &cancelled]() {
            return m_state->m_stopWorker.load(std::memory_order_relaxed) || (cancelled && cancelled());
        },
        [this](const std::string& previousToken, std::string rotatedToken) {
            QueueLogoutForRotatedToken(previousToken, std::move(rotatedToken));
        },
        [this]() {
            MarkSignedOut("Your OmniStats session expired or this device was revoked. Sign in again in Settings > Accounts.");
        },
        [this]() {
            m_state->m_authFlow.SetState(AccountAuthState::SignedIn);
        },
        [this](bool skewed) {
            m_state->m_authFlow.SetClockSkew(skewed);
        });
}

std::string AccountClient::AccessToken() {
    const int64_t now = m_state->m_authFlow.NowUnix();
    std::string token = m_state->m_tokenStore.AccessToken(now);
    if (!token.empty()) {
        return token;
    }
    if (m_state->m_tokenStore.IsSignedIn()) {
        if (Refresh()) {
            return m_state->m_tokenStore.AccessToken(now);
        }
    }
    return {};
}

std::string AccountClient::DevicePublicId() {
    std::string id = Config::Read().account_device_public_id;
    if (id.empty()) {
        DeviceKeyPair pair;
        if (EnsureDeviceKey(&pair)) {
            id = pair.publicId;
        }
    }
    return id;
}

AccountClient::AuthenticatedResponse AccountClient::SendAuthenticated(
    OmniNet::Request request, AuthenticatedRequestPolicy policy) {
    AuthenticatedResponse result;
    const auto cancelled = [&] {
        return policy != AuthenticatedRequestPolicy::Ranks && request.shouldAbort && request.shouldAbort();
    };
    const bool cachedOnly = policy == AuthenticatedRequestPolicy::ShutdownHeartbeat;
    const auto refresh = [&] {
        return policy == AuthenticatedRequestPolicy::Heartbeat ? RefreshUnlessCancelled(request.shouldAbort) : Refresh();
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (cancelled()) return result;
        if (cachedOnly || policy == AuthenticatedRequestPolicy::Heartbeat) {
            request.accessToken = m_state->m_tokenStore.AccessToken(m_state->m_authFlow.NowUnix());
            if (!cachedOnly && request.accessToken.empty() && IsSignedIn() && !cancelled() && refresh()) {
                request.accessToken = m_state->m_tokenStore.AccessToken(m_state->m_authFlow.NowUnix());
            }
        } else {
            request.accessToken = AccessToken();
        }
        if (cancelled()) return result;
        request.devicePublicId = DevicePublicId();
        if (request.accessToken.empty() || request.devicePublicId.empty()) {
            result.missingCredentials = true;
            if (attempt != 0 && policy == AuthenticatedRequestPolicy::Ranks) {
                MarkSignedOut("Your OmniStats session expired or this device was revoked. Sign in again in Settings > Accounts.");
                result.signedOut = true;
            }
            return result;
        }
        if (cancelled()) return result;
        result.response = OmniNet::Send(request);
        if (result.response.updateRequired || result.response.transportError != 0 || result.response.status != 401) return result;
        if (cachedOnly || cancelled()) return result;
        if (attempt == 0) {
            if (!refresh()) {
                result.refreshFailed = true;
                return result;
            }
            continue;
        }
        MarkSignedOut(policy == AuthenticatedRequestPolicy::Ranks
                          ? "Your OmniStats session expired or this device was revoked. Sign in again in Settings > Accounts."
                          : "Your OmniStats session expired. Sign in again in Settings > Accounts.");
        result.signedOut = true;
    }
    return result;
}

bool AccountClient::Logout() {
    const ConfigData conf = Config::Read();
    const std::string refreshToken = conf.account_refresh_token;
    m_state->m_authFlow.CancelAuthorization();
    m_state->m_tokenStore.Clear();
    m_state->m_authFlow.SetState(AccountAuthState::SignedOut);
    if (!refreshToken.empty()) {
        return m_state->SendLogoutRequest(refreshToken);
    }
    return true;
}

void AccountClient::BeginSignInAsync(bool openBrowser) {
    m_state->m_authFlow.CancelAuthorization();
    m_state->m_tokenStore.BumpAuthGeneration();
    std::lock_guard<std::mutex> lock(m_state->m_workerMutex);
    if (!EnsureWorkerRunningLocked()) return;
    m_state->m_workerQueue.clear();
    WorkerJob job;
    job.command = WorkerCommand::StartSignIn;
    job.openBrowser = openBrowser;
    job.authGeneration = m_state->m_tokenStore.AuthGeneration();
    m_state->m_workerQueue.push_back(std::move(job));
    m_state->m_workerCv.notify_all();
}

void AccountClient::CancelAuthorization() {
    m_state->m_authFlow.CancelAuthorization();
}

void AccountClient::LogoutAsync() {
    const ConfigData conf = Config::Read();
    const std::string refreshToken = conf.account_refresh_token;
    m_state->m_authFlow.CancelAuthorization();
    m_state->m_tokenStore.Clear();
    m_state->m_authFlow.SetState(AccountAuthState::SignedOut);

    if (refreshToken.empty()) return;
    std::lock_guard<std::mutex> lock(m_state->m_workerMutex);
    if (!EnsureWorkerRunningLocked()) return;
    WorkerJob job;
    job.command = WorkerCommand::Logout;
    job.refreshToken = refreshToken;
    job.authGeneration = m_state->m_tokenStore.AuthGeneration();
    m_state->m_workerQueue.push_back(std::move(job));
    m_state->m_workerCv.notify_all();
}

void AccountClient::WorkerState::OpenVerificationBrowser() {
    m_authFlow.OpenVerificationBrowser();
}

void AccountClient::OpenManageDevicesBrowser() {
    m_state->m_authFlow.OpenManageDevicesBrowser();
}

void AccountClient::MarkSignedOut(std::string reason) {
    m_state->m_tokenStore.Clear();
    m_state->m_authFlow.MarkSignedOut(std::move(reason));
}

bool AccountClient::ConsumeSignedOutNotification(std::string& outReason) {
    return m_state->m_authFlow.ConsumeSignedOutNotification(outReason);
}

bool AccountClient::IsSignedIn() const {
    return m_state->m_tokenStore.IsSignedIn() && !m_state->m_authFlow.IsAwaitingApproval();
}

bool AccountClient::IsSignedIn(const ConfigData& conf) const {
    return m_state->m_tokenStore.IsSignedIn(conf) && !m_state->m_authFlow.IsAwaitingApproval();
}

AccountStatusSnapshot AccountClient::GetStatus() const {
    return m_state->m_authFlow.GetStatus(m_state->m_tokenStore);
}

void AccountClient::SyncFromConfig() {
    const ConfigData conf = Config::Read();
    if (!conf.account_refresh_token.empty() && !conf.custom_api_key.empty()) {
        Config::Update([](ConfigData& c) { c.custom_api_key.clear(); });
        Config::Save();
    }
    m_state->m_tokenStore.SyncFromConfig();
    bool migrateAPIKey = false;
    uint64_t generation = 0;
    {
        if (conf.account_refresh_token.empty() && !conf.custom_api_key.empty() &&
            !m_keyExchangeAttempted && m_state->m_authFlow.GetStatus(m_state->m_tokenStore).state != AccountAuthState::AwaitingApproval) {
            m_keyExchangeAttempted = true;
            migrateAPIKey = true;
            generation = m_state->m_tokenStore.AuthGeneration();
            m_state->m_authFlow.SetState(AccountAuthState::Migrating);
        } else if (!conf.account_refresh_token.empty()) {
            if (m_state->m_authFlow.GetStatus(m_state->m_tokenStore).state != AccountAuthState::AwaitingApproval) {
                m_state->m_authFlow.SetState(AccountAuthState::SignedIn);
            }
        } else if (conf.credentials_decryption_failed && !conf.account_device_public_id.empty()) {
            m_state->m_authFlow.SetState(AccountAuthState::Error, "Saved credentials could not be decrypted on this device. Sign in again in Settings > Accounts.");
            m_state->m_tokenStore.Clear();
        } else if (m_state->m_authFlow.GetStatus(m_state->m_tokenStore).state == AccountAuthState::SignedIn) {
            m_state->m_authFlow.SetState(AccountAuthState::SignedOut);
            m_state->m_tokenStore.Clear();
        }
    }
    if (migrateAPIKey) {
        std::lock_guard<std::mutex> lock(m_state->m_workerMutex);
        if (!EnsureWorkerRunningLocked()) return;
        WorkerJob job;
        job.command = WorkerCommand::ExchangeAPIKey;
        job.authGeneration = generation;
        m_state->m_workerQueue.push_back(std::move(job));
        m_state->m_workerCv.notify_all();
    }
}

void AccountClient::RetryKeyMigrationAsync() {
    if (m_state->m_authFlow.GetStatus(m_state->m_tokenStore).state != AccountAuthState::Error) return;
    m_keyExchangeAttempted = false;
    SyncFromConfig();
}

void AccountClient::Shutdown() {
    const auto deadline = ShutdownJoin::Deadline();
    {
        std::lock_guard lock(m_state->m_workerMutex);
        m_state->m_stopWorker.store(true, std::memory_order_relaxed);
        m_state->m_workerQueue.clear();
    }
    m_state->m_workerCv.notify_all();
    if (!ShutdownJoin::JoinUntil(m_workerThread, deadline, "AccountClient")) {
        m_workerStoppedWithTimeout = true;
    }
}

void AccountClient::SetClockForTests(ClockFn clockFn) {
    m_state->m_authFlow.SetClockForTests(clockFn);
    m_state->m_tokenStore.SetClockForTests(std::move(clockFn));
}

void AccountClient::SetSleepForTests(SleepFn sleepFn) {
    m_state->m_authFlow.SetSleepForTests(std::move(sleepFn));
}

void AccountClient::SetOpenUrlForTests(OpenUrlFn openUrlFn) {
    m_state->m_authFlow.SetOpenUrlForTests(std::move(openUrlFn));
}

void AccountClient::SetCachedAccessTokenForTests(std::string token, int64_t expiresAtUnix) {
    m_state->m_tokenStore.SetCachedAccessTokenForTests(std::move(token), expiresAtUnix);
}

void AccountClient::ResetForTests() {
    Shutdown();
    if (m_workerStoppedWithTimeout) return;
    m_state->m_stopWorker.store(false, std::memory_order_relaxed);
    m_keyExchangeAttempted = false;
    m_state->m_tokenStore.ResetForTests();
    m_state->m_authFlow.ResetForTests();
}

bool AccountClient::WorkerState::SendLogoutRequest(const std::string& refreshToken) {
    if (refreshToken.empty()) return true;
    DeviceKeyPair keyPair;
    if (!m_identity.EnsureDeviceKey(&keyPair)) return false;

    const int64_t now = m_authFlow.NowUnix();
    const DeviceProof proof = CreateProof(keyPair.secretKeyBase64Url, "logout", keyPair.publicId, refreshToken, now);
    const nlohmann::json reqJson = {
        {"refresh_token", refreshToken},
        {"device_public_id", keyPair.publicId},
        {"proof", AuthJson::Proof(proof)}};

    OmniNet::Request omniReq;
    omniReq.op = OmniNet::Op::AuthLogout;
    omniReq.payload = reqJson.dump();
    omniReq.shouldAbort = [this]() { return m_stopWorker.load(std::memory_order_relaxed); };
    const OmniNet::Response resp = OmniNet::Send(omniReq);
    return resp.transportError == 0 && resp.status == 200;
}

bool AccountClient::WorkerState::ExchangeAPIKey(uint64_t generation) {
    if (generation != m_tokenStore.AuthGeneration()) return false;

    const ConfigData conf = Config::Read();
    if (conf.custom_api_key.empty() || !conf.account_refresh_token.empty()) return false;

    const auto fail = [this, generation](std::string message) {
        if (generation == m_tokenStore.AuthGeneration()) {
            m_authFlow.SetState(AccountAuthState::Error, std::move(message));
        }
        return false;
    };

    DeviceKeyPair keyPair;
    if (!m_identity.EnsureDeviceKey(&keyPair)) {
        return fail("Unable to read this device's key. Sign in again in Settings > Accounts.");
    }

    const int64_t now = m_authFlow.NowUnix();
    const DeviceProof proof = CreateProof(keyPair.secretKeyBase64Url, "exchange", keyPair.publicId, conf.custom_api_key, now);
    const nlohmann::json reqJson = {
        {"api_key", conf.custom_api_key},
        {"device_public_id", keyPair.publicId},
        {"device_name", LocalDeviceName()},
        {"platform", "windows"},
        {"app_version", AppVersion::Current},
        {"public_key", keyPair.publicKeyBase64Url},
        {"proof", AuthJson::Proof(proof)}};

    OmniNet::Request omniReq;
    omniReq.op = OmniNet::Op::AuthExchangeKey;
    omniReq.payload = reqJson.dump();
    omniReq.shouldAbort = [this]() { return m_stopWorker.load(std::memory_order_relaxed); };

    const OmniNet::Response resp = OmniNet::Send(omniReq);
    if (m_stopWorker.load(std::memory_order_relaxed)) return false;
    if (resp.updateRequired) {
        return fail("This version of OmniStats is out of date. Update from omnistats.org to sign in.");
    }
    if (resp.transportError != 0 || resp.status >= 500 || resp.status == 429) {
        return fail("Unable to link your saved API key right now. It is still saved. Restart OmniStats to retry, or sign in in Settings > Accounts.");
    }
    if (resp.status != 200) {
        const std::string code = AuthJson::ErrorCode(resp.body);
        if (code == "device_limit_reached") {
            return fail("Your account's device limit was reached. Remove an unused device with Manage devices, then restart OmniStats or sign in again.");
        }
        if (code == "email_verification_required") {
            return fail("Verify your OmniStats email, then sign in in Settings > Accounts to link this device.");
        }
        if (code == "device_revoked") {
            return fail("This device was revoked. Sign in again and approve it in your browser to reconnect.");
        }
        if (code == "clock_skew") {
            m_authFlow.SetClockSkew(true);
            return fail(std::string(kAccountClockSkewMessage));
        }
        return fail("Your saved API key could not link this device. Sign in in Settings > Accounts.");
    }

    try {
        const auto j = nlohmann::json::parse(resp.body);
        const auto tokens = AuthJson::ParseTokens(j, 0);
        const auto& accessToken = tokens.access;
        const auto& refreshToken = tokens.refresh;
        const int expiresIn = tokens.expiresIn;
        const std::string displayName = AuthJson::DisplayName(j, "", false);
        if (accessToken.empty() || refreshToken.empty() || expiresIn <= 0) {
            return fail("OmniStats returned an incomplete device session. Restart to retry, or sign in in Settings > Accounts.");
        }
        if (generation != m_tokenStore.AuthGeneration() || m_stopWorker.load(std::memory_order_relaxed)) {
            (void)SendLogoutRequest(refreshToken);
            return false;
        }
        m_tokenStore.SetTokens(accessToken, now + expiresIn, refreshToken, displayName, keyPair.publicId,
                               AuthJson::AccountHolder(j, keyPair.publicId));
        m_authFlow.SetClockSkew(false);
        m_authFlow.SetState(AccountAuthState::SignedIn);
        if (const auto telemetry = m_telemetry.load()) {
            telemetry->RecordMilestone(TelemetryManager::Milestone::AccountLinked);
        }
        return true;
    } catch (...) {
        return fail("OmniStats returned an invalid device session. Restart to retry, or sign in in Settings > Accounts.");
    }
}

void AccountClient::QueueLogoutForRotatedToken(const std::string& previousToken, std::string rotatedToken) {
    std::lock_guard<std::mutex> lock(m_state->m_workerMutex);
    for (auto& job : m_state->m_workerQueue) {
        if (job.command == WorkerCommand::Logout && job.refreshToken == previousToken) {
            job.refreshToken = std::move(rotatedToken);
            m_state->m_workerCv.notify_all();
            return;
        }
    }
    if (m_state->m_stopWorker.load(std::memory_order_relaxed) || !EnsureWorkerRunningLocked()) return;
    m_state->m_workerQueue.push_back(WorkerJob{
        .command = WorkerCommand::Logout,
        .openBrowser = false,
        .refreshToken = std::move(rotatedToken),
        .authGeneration = m_state->m_tokenStore.AuthGeneration()});
    m_state->m_workerCv.notify_all();
}

bool AccountClient::EnsureWorkerRunningLocked() {
    if (m_workerStoppedWithTimeout) return false;
    if (m_workerThread.joinable()) return true;
    m_state->m_stopWorker.store(false, std::memory_order_relaxed);
    m_workerThread = std::jthread([state = m_state] { state->WorkerLoop(); });
    return true;
}

void AccountClient::WorkerState::WorkerLoop() {
    while (!m_stopWorker.load(std::memory_order_relaxed)) {
        WorkerJob job;
        {
            std::unique_lock<std::mutex> lock(m_workerMutex);
            m_workerCv.wait(lock, [this]() {
                return !m_workerQueue.empty() || m_stopWorker.load(std::memory_order_relaxed);
            });
            if (m_stopWorker.load(std::memory_order_relaxed)) break;
            if (m_workerQueue.empty()) continue;
            job = std::move(m_workerQueue.front());
            m_workerQueue.pop_front();
        }

        switch (job.command) {
        case WorkerCommand::StartSignIn: {
            auto startRes = StartAuthorization();
            if (m_stopWorker.load(std::memory_order_relaxed)) return;
            if (startRes.ok && job.openBrowser) {
                OpenVerificationBrowser();
            }
            if (startRes.ok && !m_stopWorker.load(std::memory_order_relaxed)) {
                PollToken();
            }
            break;
        }
        case WorkerCommand::ExchangeAPIKey: {
            ExchangeAPIKey(job.authGeneration);
            break;
        }
        case WorkerCommand::Logout: {
            if (!job.refreshToken.empty()) {
                SendLogoutRequest(job.refreshToken);
            }
            break;
        }
        }
    }
}
