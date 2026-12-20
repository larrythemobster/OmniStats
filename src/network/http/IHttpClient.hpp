#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Http {

    inline constexpr size_t kMaxResponseBodyBytes = 16 * 1024 * 1024;
    inline constexpr long kMaxRedirects = 5;

    enum class Method {
        Get,
        Post,
        Put,
        Delete,
        Head
    };

    struct HttpRequest {
        std::string url;
        Method method = Method::Get;
        std::vector<std::string> headers;
        std::string body;
        std::chrono::milliseconds timeout{10000};
        bool followLocation = true;
        std::string impersonateTarget;
        std::function<bool()> shouldAbort;
        // The caller owns the file bytes until Request returns.
        std::span<const unsigned char> multipartFile;
        std::string multipartFileName;
        size_t maxResponseBytes = kMaxResponseBodyBytes;
        long lowSpeedLimit = 0;
        long lowSpeedTime = 0;
        bool nativeCa = false;
        bool httpsOnly = false;
    };

    struct HttpResponse {
        int statusCode = 0;
        std::string body;
        std::map<std::string, std::string> headers;
        long retryAfterSeconds = 0;
        std::string location;
        int transportError = 0;
        std::string errorMessage;
        bool cancelled = false;
    };

    class IHttpClient {
      public:
        virtual ~IHttpClient() = default;
        virtual bool IsAvailable() const = 0;
        virtual HttpResponse Request(const HttpRequest& request) = 0;
    };

} // namespace Http
