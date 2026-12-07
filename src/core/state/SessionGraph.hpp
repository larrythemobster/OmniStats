#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

enum class GraphOpeningSource { Profile,
                                PreviousSession,
                                Provisional,
                                Covered };

struct GraphOpening {
    int mmr;
    GraphOpeningSource source;

    bool InRawSamples() const {
        return source == GraphOpeningSource::Profile || source == GraphOpeningSource::PreviousSession;
    }
};

struct GraphRating {
    int mmr;
    bool estimated;
};

struct GraphSample {
    std::string matchGuid;
    int mmr = 0;
    int trackerMatchesPlayed = -1;
    bool trackerCovered = false;
    bool valueEstimated = false;
    std::optional<int> matchDelta;
    bool deltaEstimated = false;
    std::optional<std::string> segment;
    std::optional<int64_t> ordinal;
    bool outcomePending = false;
};

struct GraphSeries {
    struct VisibleSample {
        size_t rawIndex;
        bool breakBefore;
    };

    std::optional<GraphOpening> opening;
    std::vector<GraphSample> raw;
    std::vector<VisibleSample> visible;

    bool OpeningInRawSamples() const {
        return opening && opening->InRawSamples();
    }
    int OpeningMmr(int absent = -1) const {
        return opening ? opening->mmr : absent;
    }
    bool HasVisibleMatchSamples() const {
        return visible.size() > static_cast<size_t>(OpeningInRawSamples());
    }
    const GraphSample& VisibleAt(size_t index) const {
        return raw[visible[index].rawIndex];
    }
};

struct AccountGraph {
    std::map<std::string, std::shared_ptr<const GraphSeries>, std::less<>> playlists;

    const GraphSeries* FindPlaylist(std::string_view playlist) const {
        const auto it = playlists.find(playlist);
        return it == playlists.end() ? nullptr : it->second.get();
    }
};

struct SessionGraph {
    std::string mmrOwnerPrimaryId;
    uint64_t sessionGeneration = 0;
    std::map<std::string, AccountGraph, std::less<>> accounts;

    const AccountGraph* FindAccount(std::string_view account) const {
        const auto it = accounts.find(account);
        return it == accounts.end() ? nullptr : &it->second;
    }
    const AccountGraph* Owner() const {
        return FindAccount(mmrOwnerPrimaryId);
    }
    const AccountGraph* SelectAccount(std::string_view account) const {
        if (account.empty()) return Owner();
        return mmrOwnerPrimaryId.empty() ? nullptr : FindAccount(account);
    }
    const GraphSeries* FindPlaylist(std::string_view playlist) const {
        const auto* owner = Owner();
        return owner ? owner->FindPlaylist(playlist) : nullptr;
    }
};

inline std::shared_ptr<const SessionGraph> EmptySessionGraph() {
    static const auto empty = std::make_shared<const SessionGraph>();
    return empty;
}
