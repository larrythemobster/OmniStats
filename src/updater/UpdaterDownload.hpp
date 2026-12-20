#pragma once
#include <string>
#include <curl/curl.h>
#include "updater/ReleaseManifest.hpp"

namespace UpdaterCommon {

    bool DownloadFile(const std::string& url, const std::string& outputPath, long timeoutSecs = 120, long* outHttpCode = nullptr, CURLcode* outCurlCode = nullptr);
    ManifestVerifyResult DownloadReleaseMetadata(const std::string& serverUrl, std::string& manifest, std::string& signature);

} // namespace UpdaterCommon
