#pragma once

#include <memory>
#include <string>

class UiState;
class RemoteConfig;

std::string RenderReleaseBanners(const std::shared_ptr<UiState>& state, const RemoteConfig* remoteConfig);
