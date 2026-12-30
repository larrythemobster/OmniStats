#include "network/ExternalUpdaterLauncher.hpp"
#include "network/telemetry/TelemetryManager.hpp"
#include <asio.hpp>
#include <atomic>
#include <windows.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <stop_token>
#include <string>
#include <thread>
#include <memory>
#include <vector>
#include "core/config/AppVersion.hpp"
#include "updater/UpdaterCommon.hpp"
#include "updater/UpdaterEventLog.hpp"
#include "updater/UpdateHandoff.hpp"
#include "../database/TempDirectory.hpp"
#include "updater/UpdaterPaths.hpp"
#include "utils/FileHash.hpp"
#include "updater/ReleaseManifest.hpp"
#include "network/http/SigningConfig.hpp"
#include <sodium.h>
TEST(UpdaterTest, VersionStringIsPopulated) {
    EXPECT_NE(AppVersion::Current[0], '\0');
}

TEST(ExternalUpdaterLauncherTest, DeferredStartupKeepsVersionUntilMatchEnds) {
    using Request = ExternalUpdaterLauncher::UpdateRequest;
    std::string available = "2.8.0";
    Request update(available, true);
    available = "2.9.0";
    EXPECT_EQ(update.Next(true, true, true), Request::Step::Wait);
    EXPECT_EQ(update.Next(false, true, true), Request::Step::Prepare);
    EXPECT_EQ(update.Version(), "2.8.0");
}

TEST(ExternalUpdaterLauncherTest, DeferredHandoffKeepsWorkerUntilMatchEnds) {
    using Request = ExternalUpdaterLauncher::UpdateRequest;
    Request update("2.8.0", true);
    EXPECT_EQ(update.Next(false, true, true), Request::Step::Prepare);
    update.Started();
    EXPECT_EQ(update.Next(true, true, true), Request::Step::Poll);
    update.Prepared();

    HANDLE reader = nullptr;
    HANDLE writer = nullptr;
    ASSERT_TRUE(UpdateHandoff::OpenPipe(reader, writer));
    const std::unique_ptr<void, decltype(&CloseHandle)> worker(reader, CloseHandle);
    const std::unique_ptr<void, decltype(&CloseHandle)> app(writer, CloseHandle);
    EXPECT_EQ(update.Next(true, true, true), Request::Step::Wait);
    ASSERT_EQ(update.Next(false, true, true), Request::Step::Handoff);
    ASSERT_TRUE(UpdateHandoff::Approve(app.get()));
    EXPECT_TRUE(UpdateHandoff::WaitForApproval(worker.get()));
}

TEST(ExternalUpdaterLauncherTest, DeferredCancellationCannotInstallOnAppExit) {
    using Request = ExternalUpdaterLauncher::UpdateRequest;
    Request automatic("2.8.0", true);
    automatic.Started();
    EXPECT_EQ(automatic.Next(true, true, false), Request::Step::Cancel);
    Request manual("2.8.0", false);
    EXPECT_EQ(manual.Next(true, true, false), Request::Step::Wait);
    manual.Started();
    manual.Prepared();
    EXPECT_EQ(manual.Next(false, true, false), Request::Step::Handoff);
    EXPECT_EQ(manual.Next(false, false, false), Request::Step::Cancel);

    HANDLE reader = nullptr;
    HANDLE writer = nullptr;
    ASSERT_TRUE(UpdateHandoff::OpenPipe(reader, writer));
    const std::unique_ptr<void, decltype(&CloseHandle)> worker(reader, CloseHandle);
    std::unique_ptr<void, decltype(&CloseHandle)> app(writer, CloseHandle);
    DWORD flags = 0;
    ASSERT_TRUE(GetHandleInformation(worker.get(), &flags));
    EXPECT_NE(flags & HANDLE_FLAG_INHERIT, 0u);
    ASSERT_TRUE(GetHandleInformation(app.get(), &flags));
    EXPECT_EQ(flags & HANDLE_FLAG_INHERIT, 0u);
    app.reset();
    EXPECT_FALSE(UpdateHandoff::WaitForApproval(worker.get()));
}

TEST(ExternalUpdaterLauncherTest, DeferredHandoffDetectsLostWorkerBeforeExiting) {
    HANDLE reader = nullptr;
    HANDLE writer = nullptr;
    ASSERT_TRUE(UpdateHandoff::OpenPipe(reader, writer));
    const std::unique_ptr<void, decltype(&CloseHandle)> app(writer, CloseHandle);
    ASSERT_TRUE(CloseHandle(reader));
    EXPECT_FALSE(UpdateHandoff::Approve(app.get()));
}

TEST(ExternalUpdaterLauncherTest, NonRenderingTicksCheckAgainAfterSuccessAndFailureFloors) {
    using namespace ExternalUpdaterLauncher;
    constexpr uint64_t minute = 60'000;
    constexpr uint64_t startup = minute;
    PeriodicUpdateCheckPoll poll;
    uint64_t lastAttempt = startup, lastSuccess = startup;
    std::vector<uint64_t> attempts;
    const auto backgroundTick = [&](uint64_t now, bool consented) {
        if (poll.Due(now, consented) &&
            IsBackgroundUpdateCheckDue(BackgroundUpdateCheckReason::Periodic, now, lastAttempt, lastSuccess, lastAttempt > lastSuccess ? 1 : 0)) {
            lastAttempt = now;
            attempts.push_back(now);
        }
    };
    backgroundTick(startup - 1, false);
    for (uint64_t now = startup; now < startup + 65 * minute; now += minute) {
        backgroundTick(now, true);
        backgroundTick(now + 50, true);
    }
    EXPECT_EQ(attempts, std::vector<uint64_t>{startup + 60 * minute});
    backgroundTick(startup + 65 * minute, true);
    EXPECT_EQ(attempts, (std::vector<uint64_t>{startup + 60 * minute, startup + 65 * minute}));
}

TEST(ExternalUpdaterLauncherTest, PersistentFailuresBackOffButOpeningSettingsCanRetrySooner) {
    using namespace ExternalUpdaterLauncher;
    constexpr uint64_t minute = 60'000;
    constexpr auto periodic = BackgroundUpdateCheckReason::Periodic;
    EXPECT_FALSE(IsBackgroundUpdateCheckDue(periodic, 10 * minute, minute, 0, 2));
    EXPECT_TRUE(IsBackgroundUpdateCheckDue(periodic, 11 * minute, minute, 0, 2));
    EXPECT_FALSE(IsBackgroundUpdateCheckDue(periodic, 60 * minute, minute, 0, 8));
    EXPECT_TRUE(IsBackgroundUpdateCheckDue(periodic, 61 * minute, minute, 0, 8));
    EXPECT_TRUE(IsBackgroundUpdateCheckDue(BackgroundUpdateCheckReason::SettingsOpened, 6 * minute, minute, 0, 8));
}

TEST(UpdaterCommonTest, ChecksArrivingDuringUploadSurviveBatchCompletion) {
    TempDirectory temp;
    const auto dir = temp.path.string() + "\\";
    UpdaterEventLog::Append(dir, "update_check_failed", "", "request_timeout", "2.6.0");
    const auto first = UpdaterEventLog::ClaimBatch(dir);
    ASSERT_FALSE(first.empty());
    UpdaterEventLog::Append(dir, "update_check_failed", "", "dns_error", "2.6.0");
    auto lines = UpdaterEventLog::ReadLines(UpdaterEventLog::ClaimBatch(dir));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines.front().find("request_timeout"), std::string::npos);
    ASSERT_TRUE(std::filesystem::remove(first));
    lines = UpdaterEventLog::ReadLines(UpdaterEventLog::ClaimBatch(dir));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines.front().find("dns_error"), std::string::npos);
}

TEST(UpdaterCommonTest, FirstUpdateCreatesDirectoryWithTrailingSeparator) {
    TempDirectory temp;
    const auto path = (temp.path / "updates").string() + "\\";
    EXPECT_TRUE(UpdaterCommon::EnsureDirExists(path));
    EXPECT_TRUE(std::filesystem::is_directory(path));
    EXPECT_TRUE(UpdaterCommon::EnsureDirExists(path));
    std::ofstream(temp.path / "file").close();
    EXPECT_FALSE(UpdaterCommon::EnsureDirExists((temp.path / "file").string()));
}

TEST(UpdaterCommonTest, VersionComparison) {
    // Newer major
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.0.0", "2.0.0"));
    // Newer minor
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.0.0", "1.1.0"));
    // Newer patch
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.0.0", "1.0.1"));

    // Equal versions
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.0.0", "1.0.0"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.2.3", "1.2.3"));

    // Older versions
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("2.0.0", "1.0.0"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.1.0", "1.0.0"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.0.1", "1.0.0"));

    // Multi-digit components
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.9.12", "1.10.2"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.10.2", "1.9.12"));
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.2.3.0", "1.2.3.1"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.2.3.1", "1.2.3"));
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("1.2.3", "1.2.3.0"));
    EXPECT_TRUE(UpdaterCommon::IsNewerVersion("1.2.3.99999999999999999999", "1.2.3.100000000000000000000"));
}

TEST(UpdaterCommonTest, TrimWhitespace) {
    EXPECT_EQ(UpdaterCommon::Trim("  test  \r\n"), "test");
    EXPECT_EQ(UpdaterCommon::Trim("test"), "test");
    EXPECT_EQ(UpdaterCommon::Trim(""), "");
    EXPECT_EQ(UpdaterCommon::Trim(" \t \r \n "), "");
}

TEST(UpdaterCommonTest, GetAppDataDir) {
    std::string appData = UpdaterCommon::GetAppDataDir();
    EXPECT_FALSE(appData.empty());
    EXPECT_EQ(appData.substr(appData.length() - 16), "\\omnistats_test\\");
}

TEST(UpdaterCommonTest, GetLocalAppDataDir) {
    std::string localAppData = UpdaterCommon::GetLocalAppDataDir();
    EXPECT_FALSE(localAppData.empty());
    EXPECT_EQ(localAppData.substr(localAppData.length() - 11), "\\OmniStats\\");
}

TEST(ExternalUpdaterLauncherTest, RepairStatsApiLaunchesUpdaterProcess) {
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "OmniStatsLauncherTest";
    std::filesystem::create_directories(tempDir);
    const std::filesystem::path iniPath = tempDir / "DefaultStatsAPI.ini";

    {
        std::ofstream file(iniPath, std::ios::binary);
        file << "[StatsAPI]\r\nPacketSendRate=0\r\nPort=12345\r\n";
    }

    bool ok = ExternalUpdaterLauncher::RepairStatsApiConfig(iniPath.string(), 49123, std::stop_token{});
    EXPECT_TRUE(ok);

    {
        std::ifstream result(iniPath, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(result)), std::istreambuf_iterator<char>());
        EXPECT_NE(content.find("PacketSendRate=30"), std::string::npos);
        EXPECT_NE(content.find("Port=49123"), std::string::npos);
    }

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
}

namespace {
    PROCESS_INFORMATION StartChild(std::wstring commandLine) {
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return {};
        CloseHandle(pi.hThread);
        return pi;
    }
}

TEST(ExternalUpdaterLauncherTest, RepairWaitStopsOnRequestAndTimeoutWithoutBlocking) {
    PROCESS_INFORMATION hung = StartChild(L"cmd.exe /c ping -n 30 127.0.0.1 >nul");
    ASSERT_NE(hung.hProcess, nullptr);
    std::stop_source stopSource;
    unsigned long exitCode = 0;
    const auto start = std::chrono::steady_clock::now();
    std::jthread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stopSource.request_stop();
    });
    EXPECT_FALSE(ExternalUpdaterLauncher::WaitForRepairProcess(hung.hProcess, stopSource.get_token(), 60'000, exitCode));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(3));

    const auto timeoutStart = std::chrono::steady_clock::now();
    EXPECT_FALSE(ExternalUpdaterLauncher::WaitForRepairProcess(hung.hProcess, std::stop_token{}, 500, exitCode));
    EXPECT_LT(std::chrono::steady_clock::now() - timeoutStart, std::chrono::seconds(3));
    TerminateProcess(hung.hProcess, 1);
    CloseHandle(hung.hProcess);

    PROCESS_INFORMATION done = StartChild(L"cmd.exe /c exit 7");
    ASSERT_NE(done.hProcess, nullptr);
    EXPECT_TRUE(ExternalUpdaterLauncher::WaitForRepairProcess(done.hProcess, std::stop_token{}, 10'000, exitCode));
    EXPECT_EQ(exitCode, 7u);
    CloseHandle(done.hProcess);
}

TEST(ExternalUpdaterLauncherTest, TelemetryManagerCanBeReplacedConcurrently) {
    auto first = std::make_shared<TelemetryManager>();
    auto second = std::make_shared<TelemetryManager>();
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i] {
            for (int j = 0; j < 1000; ++j) {
                ExternalUpdaterLauncher::SetTelemetryManager((i + j) % 2 ? first : second);
            }
        });
    }
    for (auto& thread : threads)
        thread.join();
    ExternalUpdaterLauncher::SetTelemetryManager(nullptr);
}

TEST(UpdaterCommonTest, VerifyAuthenticodeSignatureRejectsNonExistentFile) {
    auto result = UpdaterCommon::VerifyAuthenticodeSignature("C:\\NonExistentPath\\FakeFile.msi");
    EXPECT_FALSE(result.digestValid);
}

TEST(UpdaterCommonTest, VerifyAuthenticodeSignatureRejectsUnsignedFile) {
    const std::filesystem::path tempFile = std::filesystem::temp_directory_path() / "omnistats_unsigned_test.tmp";
    {
        std::ofstream out(tempFile, std::ios::binary);
        out << "Not a signed file content\n";
    }
    auto result = UpdaterCommon::VerifyAuthenticodeSignature(tempFile.string());
    EXPECT_FALSE(result.digestValid);
    std::error_code ec;
    std::filesystem::remove(tempFile, ec);
}

TEST(UpdaterCommonTest, VerifyMsiPackageRejectsFileHashMismatch) {
    const std::filesystem::path tempFile = std::filesystem::temp_directory_path() / "omnistats_hash_mismatch.msi";
    {
        std::ofstream out(tempFile, std::ios::binary);
        out << "Fake MSI payload for hash mismatch test\n";
    }
    const std::string wrongHash = "0000000000000000000000000000000000000000000000000000000000000000";
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(tempFile.string(), wrongHash, "fake_cert_hash"),
              UpdaterCommon::MsiVerifyResult::ChecksumMismatch);
    std::error_code ec;
    std::filesystem::remove(tempFile, ec);
}

TEST(UpdaterCommonTest, VerifyMsiPackageRejectsUnsignedFileEvenIfFileHashMatches) {
    const std::filesystem::path tempFile = std::filesystem::temp_directory_path() / "omnistats_unsigned_hash_ok.msi";
    {
        std::ofstream out(tempFile, std::ios::binary);
        out << "Dummy payload for unsigned check\n";
    }
    std::string realHash = CalculateSHA256(tempFile.string());
    ASSERT_FALSE(realHash.empty());

    // Pass matching file hash, but unsigned file must still be rejected
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(tempFile.string(), realHash, SigningConfig::CURRENT_CERT_SHA256),
              UpdaterCommon::MsiVerifyResult::SignatureInvalid);
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(tempFile.string(), realHash, " ", " "),
              UpdaterCommon::MsiVerifyResult::SignatureInvalid);
    std::error_code ec;
    std::filesystem::remove(tempFile, ec);
}

TEST(UpdaterCommonTest, VerifyMsiPackageRejectsWrongCertHash) {
    const std::filesystem::path tempFile = std::filesystem::temp_directory_path() / "omnistats_wrong_cert.msi";
    {
        std::ofstream out(tempFile, std::ios::binary);
        out << "Another dummy payload\n";
    }
    std::string realHash = CalculateSHA256(tempFile.string());

    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(tempFile.string(), realHash,
                                              "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"),
              UpdaterCommon::MsiVerifyResult::SignatureInvalid);
    std::error_code ec;
    std::filesystem::remove(tempFile, ec);
}

TEST(UpdaterCommonTest, VerifyMsiPackageAcceptsSignedArtifactWhenHashesMatch) {
    const std::filesystem::path msiPath =
        std::filesystem::path(OMNISTATS_BINARY_DIR) / "Release" / "OmniStats.msi";
    if (!std::filesystem::exists(msiPath)) {
        GTEST_SKIP() << "OmniStats.msi not present in build directory, skipping signed artifact check.";
    }

    std::string realHash = CalculateSHA256(msiPath.string());
    ASSERT_FALSE(realHash.empty());

    // 1. Accepts with default current pinned cert
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(msiPath.string(), realHash), UpdaterCommon::MsiVerifyResult::Ok);

    // 2. Rotation support: accepts if nextPinnedCertSha matches even if current differs
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(
                  msiPath.string(), realHash,
                  "0000000000000000000000000000000000000000000000000000000000000000",
                  SigningConfig::CURRENT_CERT_SHA256),
              UpdaterCommon::MsiVerifyResult::Ok);

    // 3. Rejects if neither current nor next matches
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(
                  msiPath.string(), realHash,
                  "0000000000000000000000000000000000000000000000000000000000000000",
                  "1111111111111111111111111111111111111111111111111111111111111111"),
              UpdaterCommon::MsiVerifyResult::SignatureInvalid);

    // 4. Rejects if file SHA-256 does not match even if signature is valid
    EXPECT_EQ(UpdaterCommon::VerifyMsiPackage(
                  msiPath.string(),
                  "0000000000000000000000000000000000000000000000000000000000000000"),
              UpdaterCommon::MsiVerifyResult::ChecksumMismatch);
}

namespace {

    struct TestKeypair {
        std::string publicKeyHex;
        std::vector<unsigned char> secretKey;

        static TestKeypair Generate() {
            EXPECT_GE(sodium_init(), 0);
            TestKeypair kp;
            kp.secretKey.resize(crypto_sign_SECRETKEYBYTES);
            std::vector<unsigned char> pk(crypto_sign_PUBLICKEYBYTES);
            crypto_sign_keypair(pk.data(), kp.secretKey.data());

            std::vector<char> hex(crypto_sign_PUBLICKEYBYTES * 2 + 1);
            sodium_bin2hex(hex.data(), hex.size(), pk.data(), pk.size());
            kp.publicKeyHex = hex.data();
            return kp;
        }

        static TestKeypair Deterministic() {
            EXPECT_GE(sodium_init(), 0);
            TestKeypair kp;
            kp.secretKey.resize(crypto_sign_SECRETKEYBYTES);
            unsigned char seed[crypto_sign_SEEDBYTES] = {};
            unsigned char pk[crypto_sign_PUBLICKEYBYTES];
            EXPECT_EQ(crypto_sign_seed_keypair(pk, kp.secretKey.data(), seed), 0);
            char hex[crypto_sign_PUBLICKEYBYTES * 2 + 1];
            sodium_bin2hex(hex, sizeof(hex), pk, sizeof(pk));
            kp.publicKeyHex = hex;
            return kp;
        }

        std::string Sign(const std::string& message) const {
            std::vector<unsigned char> sig(crypto_sign_BYTES);
            unsigned long long sigLen = 0;
            EXPECT_EQ(crypto_sign_detached(sig.data(), &sigLen,
                                           reinterpret_cast<const unsigned char*>(message.data()),
                                           message.size(), secretKey.data()),
                      0);
            return std::string(reinterpret_cast<char*>(sig.data()), sig.size());
        }
    };

    class ManifestServer {
      public:
        ManifestServer(std::string manifest, std::string signature, int signatureStatus = 200)
            : acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
              port_(acceptor_.local_endpoint().port()), manifest_(std::move(manifest)), signature_(std::move(signature)),
              signatureStatus_(signatureStatus) {
            Accept();
            thread_ = std::thread([this] { io_.run(); });
        }

        ~ManifestServer() {
            io_.stop();
            thread_.join();
        }

        std::string Url() const {
            return "http://127.0.0.1:" + std::to_string(port_);
        }

        std::atomic<bool> requestedSignature{false};

      private:
        struct Session {
            explicit Session(asio::io_context& io) : socket(io) {}
            asio::ip::tcp::socket socket;
            asio::streambuf request;
            std::string response;
        };

        void Accept() {
            auto session = std::make_shared<Session>(io_);
            acceptor_.async_accept(session->socket, [this, session](const asio::error_code& error) {
                if (error) return;
                Accept();
                asio::async_read_until(session->socket, session->request, "\r\n\r\n",
                                       [this, session](const asio::error_code& readError, std::size_t) {
                                           if (readError) return;
                                           std::istream request(&session->request);
                                           std::string method, path;
                                           request >> method >> path;
                                           const bool isManifest = method == "GET" && path.find("/release-manifest.json?") == 0;
                                           const bool isSignature = method == "GET" && path.find("/release-manifest.json.sig?") == 0;
                                           if (isSignature) requestedSignature = true;
                                           const std::string& body = isManifest ? manifest_ : signature_;
                                           const int status = isManifest ? 200 : isSignature ? signatureStatus_
                                                                                             : 404;
                                           session->response = "HTTP/1.1 " + std::to_string(status) + " Response\r\nContent-Length: " +
                                                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                                           asio::async_write(session->socket, asio::buffer(session->response),
                                                             [session](const asio::error_code&, std::size_t) {});
                                       });
            });
        }

        asio::io_context io_;
        asio::ip::tcp::acceptor acceptor_;
        unsigned short port_;
        std::string manifest_;
        std::string signature_;
        int signatureStatus_;
        std::thread thread_;
    };

    const std::string kFetchManifest =
        R"({"version":"2.5.0","msi_sha256":"4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea","msi_url":"OmniStats.msi"})";

    void ExpectFetched(const std::string& json, const std::string& signature,
                       const std::string& publicKey, ManifestVerifyResult expected, int signatureStatus = 200) {
        ManifestServer server(json, signature, signatureStatus);
        ReleaseManifest manifest;
        ManifestVerifyResult result = ManifestVerifyResult::ManifestMissing;
        const bool ok = ReleaseManifestVerifier::FetchAndVerify(
            server.Url(), "2.4.0", manifest, result, publicKey);
        EXPECT_EQ(ok, expected == ManifestVerifyResult::Ok);
        EXPECT_EQ(result, expected);
        if (expected == ManifestVerifyResult::Ok) {
            EXPECT_EQ(manifest.version, "2.5.0");
            EXPECT_EQ(manifest.msi_sha256, "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea");
        }
    }

    class ReleaseSignerTest : public ::testing::Test {
      protected:
        void SetUp() override {
            root_ = std::filesystem::temp_directory_path() /
                    ("OmniStatsSigner-" + std::to_string(GetCurrentProcessId()) + "-" +
                     std::to_string(GetTickCount64()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
            ASSERT_TRUE(std::filesystem::create_directory(root_));
            keypair_ = TestKeypair::Deterministic();
            std::ofstream key(root_ / "key", std::ios::binary);
            key.write(reinterpret_cast<const char*>(keypair_.secretKey.data()), keypair_.secretKey.size());
            ASSERT_TRUE(key.good());
        }

        void TearDown() override {
            std::error_code error;
            std::filesystem::remove_all(root_, error);
        }

        DWORD Sign(const std::string& manifest) {
            {
                std::ofstream file(root_ / "manifest.json", std::ios::binary);
                file << manifest;
                EXPECT_TRUE(file.good());
            }
            wchar_t executable[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, executable, MAX_PATH);
            const auto signer = std::filesystem::path(executable).parent_path() / "OmniStatsReleaseSigner.exe";
            auto child = StartChild(L"\"" + signer.wstring() + L"\" sign \"" +
                                    (root_ / "manifest.json").wstring() + L"\" \"" +
                                    (root_ / "key").wstring() + L"\" \"" +
                                    (root_ / "manifest.sig").wstring() + L"\"");
            EXPECT_NE(child.hProcess, nullptr);
            if (!child.hProcess) return 1;
            const DWORD wait = WaitForSingleObject(child.hProcess, 10'000);
            if (wait != WAIT_OBJECT_0) {
                TerminateProcess(child.hProcess, 1);
                WaitForSingleObject(child.hProcess, 1'000);
            }
            DWORD exitCode = 1;
            EXPECT_TRUE(GetExitCodeProcess(child.hProcess, &exitCode));
            CloseHandle(child.hProcess);
            EXPECT_EQ(wait, WAIT_OBJECT_0);
            return exitCode;
        }

        std::string ReadSignature() const {
            std::ifstream file(root_ / "manifest.sig", std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }

        std::filesystem::path root_;
        TestKeypair keypair_;
    };

} // namespace

TEST(ExternalUpdaterLauncherTest, RejectsUntrustedPreparationBeforeWaitingForAppExit) {
    ManifestServer server(kFetchManifest, std::string(crypto_sign_BYTES, 'x'));
    wchar_t executable[MAX_PATH] = {};
    ASSERT_NE(GetModuleFileNameW(nullptr, executable, MAX_PATH), 0u);
    const auto updater = std::filesystem::path(executable).parent_path() / "OmniStatsUpdater.exe";
    const auto url = server.Url();
    auto child = StartChild(L"\"" + updater.wstring() + L"\" --prepare-update " + std::to_wstring(GetCurrentProcessId()) +
                            L" --server " + std::wstring(url.begin(), url.end()));
    ASSERT_NE(child.hProcess, nullptr);
    const auto waited = WaitForSingleObject(child.hProcess, 10'000);
    if (waited != WAIT_OBJECT_0) TerminateProcess(child.hProcess, 1);
    DWORD result = 0;
    EXPECT_TRUE(GetExitCodeProcess(child.hProcess, &result));
    CloseHandle(child.hProcess);
    EXPECT_EQ(waited, WAIT_OBJECT_0);
    EXPECT_TRUE(server.requestedSignature);
    EXPECT_EQ(result, 1u);
}

TEST(ReleaseManifestTest, FetchPreservesSignedManifestWhitespace) {
    const auto kp = TestKeypair::Deterministic();
    const std::string json = " \t\r\n" + kFetchManifest + "\r\n \t";
    ExpectFetched(json, kp.Sign(json), kp.publicKeyHex, ManifestVerifyResult::Ok);
}

TEST(ReleaseManifestTest, FetchPreservesBinarySignatureEdgeWhitespace) {
    const auto kp = TestKeypair::Deterministic();
    std::string json = kFetchManifest;
    json.insert(json.size() - 1, 2, ' ');
    const std::string signature = kp.Sign(json);
    ASSERT_EQ(signature.back(), '\r');
    ExpectFetched(json, signature, kp.publicKeyHex, ManifestVerifyResult::Ok);
}

TEST(ReleaseManifestTest, FetchAcceptsHexSignature) {
    const auto kp = TestKeypair::Deterministic();
    const std::string signature = kp.Sign(kFetchManifest);
    char hex[crypto_sign_BYTES * 2 + 1];
    sodium_bin2hex(hex, sizeof(hex),
                   reinterpret_cast<const unsigned char*>(signature.data()), signature.size());
    ExpectFetched(kFetchManifest, hex, kp.publicKeyHex, ManifestVerifyResult::Ok);
}

TEST(ReleaseManifestTest, MissingResponsesAreNotInvalidSignatures) {
    ExpectFetched("", "", "", ManifestVerifyResult::ManifestMissing);
    ExpectFetched(kFetchManifest, "", "", ManifestVerifyResult::SignatureMissing);
    ExpectFetched(kFetchManifest, "not found", "", ManifestVerifyResult::SignatureMissing, 404);
    ExpectFetched(kFetchManifest, "temporarily unavailable", "", ManifestVerifyResult::HttpError, 503);
    ExpectFetched(std::string(65537, 'x'), "", "", ManifestVerifyResult::MetadataTooLarge);
}

TEST(ReleaseManifestTest, FetchRejectsTamperedMetadata) {
    const auto kp = TestKeypair::Deterministic();
    const std::string signature = kp.Sign(kFetchManifest);
    std::string tampered = kFetchManifest;
    tampered.replace(tampered.find("2.5.0"), 5, "2.9.9");
    ExpectFetched(tampered, signature, kp.publicKeyHex, ManifestVerifyResult::SignatureInvalid);
}

TEST_F(ReleaseSignerTest, PublishedSignatureSurvivesLegacyResponseTrimming) {
    std::string json = kFetchManifest;
    json.insert(json.size() - 1, 2, ' ');
    ASSERT_EQ(Sign(json), 0u);
    ExpectFetched(UpdaterCommon::Trim(json), UpdaterCommon::Trim(ReadSignature()),
                  keypair_.publicKeyHex, ManifestVerifyResult::Ok);
}

TEST_F(ReleaseSignerTest, RejectsManifestThatLegacyClientsWouldAlter) {
    EXPECT_NE(Sign(kFetchManifest + "\n"), 0u);
    EXPECT_FALSE(std::filesystem::exists(root_ / "manifest.sig"));
}

TEST(ReleaseManifestTest, ParseValidManifest) {
    const std::string json = R"({
        "version": "2.5.0",
        "msi_sha256": "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea",
        "msi_url": "OmniStats.msi",
        "min_version": "2.0.0",
        "published_at": "2026-10-25T12:00:00Z"
    })";

    ReleaseManifest manifest;
    EXPECT_TRUE(ReleaseManifestVerifier::ParseManifest(json, manifest));
    EXPECT_EQ(manifest.version, "2.5.0");
    EXPECT_EQ(manifest.msi_sha256, "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea");
    EXPECT_EQ(manifest.msi_url, "OmniStats.msi");
    EXPECT_EQ(manifest.min_version, "2.0.0");
    EXPECT_EQ(manifest.published_at, "2026-10-25T12:00:00Z");
}

TEST(ReleaseManifestTest, ParseInvalidJson) {
    ReleaseManifest manifest;
    EXPECT_FALSE(ReleaseManifestVerifier::ParseManifest("not a json string", manifest));
    EXPECT_FALSE(ReleaseManifestVerifier::ParseManifest("", manifest));
}

TEST(ReleaseManifestTest, ParseMissingRequiredFields) {
    ReleaseManifest manifest;
    // Missing version
    EXPECT_FALSE(ReleaseManifestVerifier::ParseManifest(R"({
        "msi_sha256": "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea",
        "msi_url": "OmniStats.msi"
    })",
                                                        manifest));

    // Missing msi_sha256
    EXPECT_FALSE(ReleaseManifestVerifier::ParseManifest(R"({
        "version": "2.5.0",
        "msi_url": "OmniStats.msi"
    })",
                                                        manifest));

    // Invalid hash length
    EXPECT_FALSE(ReleaseManifestVerifier::ParseManifest(R"({
        "version": "2.5.0",
        "msi_sha256": "short_hash",
        "msi_url": "OmniStats.msi"
    })",
                                                        manifest));
}

TEST(ReleaseManifestTest, ValidSignatureAccepted) {
    const auto kp = TestKeypair::Generate();
    ReleaseManifest manifest;
    manifest.version = "2.5.0";
    manifest.msi_sha256 = "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea";
    manifest.msi_url = "OmniStats.msi";
    manifest.min_version = "2.0.0";
    manifest.published_at = "2026-10-25T12:00:00Z";

    const std::string manifestJson = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sig = kp.Sign(manifestJson);

    EXPECT_TRUE(ReleaseManifestVerifier::VerifySignature(manifestJson, sig, kp.publicKeyHex));

    ReleaseManifest parsed;
    const auto result = ReleaseManifestVerifier::VerifyManifest(manifestJson, sig, "2.4.0", kp.publicKeyHex, "", &parsed);
    EXPECT_EQ(result, ManifestVerifyResult::Ok);
    EXPECT_EQ(parsed.version, "2.5.0");
    EXPECT_EQ(parsed.msi_sha256, manifest.msi_sha256);
}

TEST(ReleaseManifestTest, TamperedManifestRejected) {
    const auto kp = TestKeypair::Generate();
    ReleaseManifest manifest;
    manifest.version = "2.5.0";
    manifest.msi_sha256 = "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea";
    manifest.msi_url = "OmniStats.msi";
    manifest.min_version = "2.0.0";
    manifest.published_at = "2026-10-25T12:00:00Z";

    const std::string manifestJson = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sig = kp.Sign(manifestJson);

    // Tamper with the manifest payload
    std::string tampered = manifestJson;
    tampered.replace(tampered.find("2.5.0"), 5, "2.9.9");

    EXPECT_FALSE(ReleaseManifestVerifier::VerifySignature(tampered, sig, kp.publicKeyHex));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(tampered, sig, "2.4.0", kp.publicKeyHex),
              ManifestVerifyResult::SignatureInvalid);
}

TEST(ReleaseManifestTest, WrongKeyRejected) {
    const auto kp1 = TestKeypair::Generate();
    const auto kp2 = TestKeypair::Generate();

    ReleaseManifest manifest;
    manifest.version = "2.5.0";
    manifest.msi_sha256 = "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea";
    manifest.msi_url = "OmniStats.msi";

    const std::string manifestJson = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sig = kp1.Sign(manifestJson);

    // Verify against kp2 (wrong key)
    EXPECT_FALSE(ReleaseManifestVerifier::VerifySignature(manifestJson, sig, kp2.publicKeyHex));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(manifestJson, sig, "2.4.0", kp2.publicKeyHex),
              ManifestVerifyResult::SignatureInvalid);
}

TEST(ReleaseManifestTest, DowngradeRefused) {
    const auto kp = TestKeypair::Generate();
    ReleaseManifest manifest;
    manifest.version = "2.3.0";
    manifest.msi_sha256 = "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea";
    manifest.msi_url = "OmniStats.msi";

    const std::string manifestJson = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sig = kp.Sign(manifestJson);

    // Installed version is 2.4.0, manifest is 2.3.0 -> Refuse downgrade
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(manifestJson, sig, "2.4.0", kp.publicKeyHex),
              ManifestVerifyResult::DowngradeRefused);

    // Equal version is valid and retains the verified manifest.
    manifest.version = "2.4.0";
    const std::string manifestJsonEqual = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sigEqual = kp.Sign(manifestJsonEqual);
    ReleaseManifest parsedEqual;
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(manifestJsonEqual, sigEqual, "2.4.0", kp.publicKeyHex, "", &parsedEqual),
              ManifestVerifyResult::Ok);
    EXPECT_EQ(parsedEqual.version, "2.4.0");
    EXPECT_FALSE(UpdaterCommon::IsNewerVersion("2.4.0", parsedEqual.version));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(manifestJsonEqual, sigEqual, "2.4.0.1", kp.publicKeyHex),
              ManifestVerifyResult::DowngradeRefused);

    // Newer version 2.4.1 -> Accept
    manifest.version = "2.4.1";
    const std::string manifestJsonNewer = ReleaseManifestVerifier::SerializeManifest(manifest);
    const std::string sigNewer = kp.Sign(manifestJsonNewer);
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(manifestJsonNewer, sigNewer, "2.4.0", kp.publicKeyHex),
              ManifestVerifyResult::Ok);
}

TEST(ReleaseManifestTest, MissingManifestFailsClosed) {
    const auto kp = TestKeypair::Generate();
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest("", "", "2.4.0", kp.publicKeyHex),
              ManifestVerifyResult::ManifestMissing);
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest("{}", "", "2.4.0", kp.publicKeyHex),
              ManifestVerifyResult::SignatureInvalid);
}

TEST(ReleaseManifestTest, NextKeyRotationAccepted) {
    const auto kpCurrent = TestKeypair::Generate();
    const auto kpNext = TestKeypair::Generate();
    const auto kpOther = TestKeypair::Generate();

    ReleaseManifest manifest;
    manifest.version = "2.5.0";
    manifest.msi_sha256 = "4a7b48325a7d7efb991b5c469b8fe1ad15694c9f13e711be8bb698d28cf8efea";
    manifest.msi_url = "OmniStats.msi";

    const std::string manifestJson = ReleaseManifestVerifier::SerializeManifest(manifest);

    // 1. Signed by current key -> accepted with rotation configured
    const std::string sigCurrent = kpCurrent.Sign(manifestJson);
    EXPECT_TRUE(ReleaseManifestVerifier::VerifySignatureWithRotation(
        manifestJson, sigCurrent, kpCurrent.publicKeyHex, kpNext.publicKeyHex));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(
                  manifestJson, sigCurrent, "2.4.0", kpCurrent.publicKeyHex, kpNext.publicKeyHex),
              ManifestVerifyResult::Ok);

    // 2. Signed by next key -> accepted with rotation configured
    const std::string sigNext = kpNext.Sign(manifestJson);
    EXPECT_TRUE(ReleaseManifestVerifier::VerifySignatureWithRotation(
        manifestJson, sigNext, kpCurrent.publicKeyHex, kpNext.publicKeyHex));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(
                  manifestJson, sigNext, "2.4.0", kpCurrent.publicKeyHex, kpNext.publicKeyHex),
              ManifestVerifyResult::Ok);

    // 3. Signed by third untrusted key -> rejected
    const std::string sigOther = kpOther.Sign(manifestJson);
    EXPECT_FALSE(ReleaseManifestVerifier::VerifySignatureWithRotation(
        manifestJson, sigOther, kpCurrent.publicKeyHex, kpNext.publicKeyHex));
    EXPECT_EQ(ReleaseManifestVerifier::VerifyManifest(
                  manifestJson, sigOther, "2.4.0", kpCurrent.publicKeyHex, kpNext.publicKeyHex),
              ManifestVerifyResult::SignatureInvalid);
}

TEST(ReleaseManifestTest, MinVersionForcingUpdate) {
    // Installed version is below min_version -> forced update
    EXPECT_TRUE(ReleaseManifestVerifier::IsUpdateForced("1.9.0", "2.0.0"));
    EXPECT_TRUE(ReleaseManifestVerifier::IsUpdateForced("1.9.9", "2.0.0"));

    // Installed version is equal or above min_version -> not forced
    EXPECT_FALSE(ReleaseManifestVerifier::IsUpdateForced("2.0.0", "2.0.0"));
    EXPECT_FALSE(ReleaseManifestVerifier::IsUpdateForced("2.1.0", "2.0.0"));

    // Empty fields
    EXPECT_FALSE(ReleaseManifestVerifier::IsUpdateForced("", "2.0.0"));
    EXPECT_FALSE(ReleaseManifestVerifier::IsUpdateForced("2.0.0", ""));
}
