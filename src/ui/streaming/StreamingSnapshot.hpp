#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <nlohmann/json.hpp>
#include "core/state/LiveMatchSnapshot.hpp"

struct ConfigData;

namespace Streaming {
    class SnapshotBuilder {
      public:
        void Observe(std::shared_ptr<const LiveMatchSnapshot> live, const ConfigData& config);
        nlohmann::json Build(const ConfigData& config, std::span<const SessionMatchSummary> recent,
                             std::string_view widget, std::string_view playlist, bool hideNames) const;

      private:
        std::shared_ptr<const LiveMatchSnapshot> m_live;
        std::shared_ptr<const LiveMatchSnapshot> m_lastMatch;
        std::string m_account;
        std::optional<PlayerData> m_self;
    };

    // Free widgets carry the omnistats.org mark and the default style; Pro removes the mark and unlocks styles.
    void ApplyProPerks(nlohmann::json& payload, const ConfigData& config, bool pro);
}
