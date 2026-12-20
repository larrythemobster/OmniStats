#include "updater/UpdaterDownload.hpp"
#include "updater/UpdaterPaths.hpp"
#include <curl/curl.h>
#include <chrono>
#include <ctime>
#include <memory>
#include <fstream>
#include <iostream>
#include <windows.h>

namespace UpdaterCommon {

    static size_t WriteStringCallback(void* contents, size_t size, size_t nmemb, void* userp) {
        size_t total = size * nmemb;
        std::string* s = static_cast<std::string*>(userp);
        if (total > 64 * 1024 - s->size()) return 0;
        s->append(static_cast<char*>(contents), total);
        return total;
    }

    static size_t WriteFileCallback(void* contents, size_t size, size_t nmemb, void* userp) {
        size_t total = size * nmemb;
        std::ofstream* out = static_cast<std::ofstream*>(userp);
        out->write(static_cast<char*>(contents), total);
        return *out ? total : 0;
    }

    bool DownloadFile(const std::string& url, const std::string& outputPath, long timeoutSecs, long* outHttpCode, CURLcode* outCurlCode) {
        if (outHttpCode) *outHttpCode = 0;
        if (outCurlCode) *outCurlCode = CURLE_OK;
        size_t lastSlash = outputPath.find_last_of("\\/");
        if (lastSlash != std::string::npos) {
            EnsureDirExists(outputPath.substr(0, lastSlash));
        }

        std::ofstream outFile(outputPath, std::ios::binary);
        if (!outFile.is_open()) {
            if (outCurlCode) *outCurlCode = CURLE_WRITE_ERROR;
            std::cout << "[UpdaterCommon] Failed to open local file for writing: " << outputPath << "\n";
            return false;
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            outFile.close();
            return false;
        }

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteFileCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outFile);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSecs);
        curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

        CURLcode res = curl_easy_perform(curl);
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (outHttpCode) *outHttpCode = http_code;
        outFile.close();
        if (!outFile && res == CURLE_OK) res = CURLE_WRITE_ERROR;
        if (outCurlCode) *outCurlCode = res;
        curl_easy_cleanup(curl);

        if (res != CURLE_OK || http_code != 200) {
            std::cout << "[UpdaterCommon] Download failed (CURL: " << res << ", HTTP: " << http_code << ") for URL: " << url << "\n";
            DeleteFileA(outputPath.c_str());
            return false;
        }
        return true;
    }

    ManifestVerifyResult DownloadReleaseMetadata(const std::string& serverUrl, std::string& manifest, std::string& signature) {
        using Result = ManifestVerifyResult;
        using Clock = std::chrono::steady_clock;
        // Both requests must finish within the launcher's 20-second watchdog.
        const auto deadline = Clock::now() + std::chrono::seconds(15);
        const auto query = "?t=" + std::to_string(std::time(nullptr));
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
        auto* curl = handle.get();
        if (!curl) return Result::NetworkError;
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteStringCallback);
        curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

        const auto fetch = [&](const char* path, std::string& data, Result missing) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) return Result::TimedOut;
            const auto url = serverUrl + path + query;
            data.clear();
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &data);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(left));
            switch (curl_easy_perform(curl)) {
            case CURLE_OK:
                break;
            case CURLE_OPERATION_TIMEDOUT:
                return Result::TimedOut;
            case CURLE_COULDNT_RESOLVE_HOST:
            case CURLE_COULDNT_RESOLVE_PROXY:
                return Result::DnsFailure;
            case CURLE_COULDNT_CONNECT:
                return Result::ConnectionFailure;
            case CURLE_SSL_CONNECT_ERROR:
            case CURLE_PEER_FAILED_VERIFICATION:
                return Result::TlsFailure;
            case CURLE_WRITE_ERROR:
                return Result::MetadataTooLarge;
            default:
                return Result::NetworkError;
            }
            long status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            if (status == 404 || status == 410) return missing;
            if (status != 200) return Result::HttpError;
            return data.empty() ? missing : Result::Ok;
        };
        const auto result = fetch("/release-manifest.json", manifest, Result::ManifestMissing);
        if (result != Result::Ok) return result;
        return fetch("/release-manifest.json.sig", signature, Result::SignatureMissing);
    }

} // namespace UpdaterCommon
