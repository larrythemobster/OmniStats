#include "network/mmr/MmrReconciler.hpp"
#include "core/game/MmrCategories.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <cmath>
#include <numeric>
#include <utility>
#include <nlohmann/json.hpp>

using namespace database::repository;

namespace {
    RatingEvidence CounterEvidence(const RankCounterScope& scope, int count, int64_t receivedAt, int64_t effectiveAt) {
        return {.source = scope.source, .receivedAtMs = receivedAt, .count = count, .scope = std::to_string(scope.bucket), .effectiveFromMs = effectiveAt, .effectiveToMs = effectiveAt};
    }

    int64_t PreReceipt(const PendingPostMatchRecord& record) {
        const auto& pre = record.attribution.pre;
        return pre.state == RatingSideState::Observed ? pre.evidence->receivedAtMs : record.preReceivedAtMs;
    }

    constexpr int kMinStep = 3;
    constexpr int kMaxStep = 20;
    // Ratings move further while a season's first games are played.
    constexpr int kEarlySeasonGames = 15;
    constexpr int kEarlySeasonMaxStep = 65;
    constexpr int64_t kLevelRatingSettleMs = 5'000;

    constexpr int kMinRankedStep = 9;
    constexpr int kMaxRankedStep = 11;
    // Two typical changes can round to 17. An observed 12 alone isn't evidence of two games.
    constexpr int kCombinedRankedStep = 2 * kMinRankedStep - 1;

    constexpr bool UseRankedSteps(std::string_view playlist, int count) {
        return (count < 0 || count >= kEarlySeasonGames) && PlaylistMetadata::IsRankedMode(playlist);
    }

    constexpr void FitRankedSteps(int opening, int closing, std::span<int> path, const std::vector<bool>& results) {
        const auto wins = std::count(results.begin(), results.end(), true);
        const auto losses = static_cast<int64_t>(results.size()) - wins;
        const auto total = closing - opening;
        const auto fits = [&](int minimum) {
            return total >= wins * minimum - losses * kMaxRankedStep &&
                   total <= wins * kMaxRankedStep - losses * minimum;
        };
        // A small measured change can require smaller steps. Never explain a jump with one oversized estimate.
        if (!fits(1)) {
            for (size_t i = 0; i < path.size(); ++i) {
                opening = (std::max)(1, opening + (results[i] ? kMinRankedStep : -kMinRankedStep));
                path[i] = opening;
            }
            return;
        }
        const int minimum = fits(kMinRankedStep) ? kMinRankedStep : 1;
        auto remainingMin = wins * minimum - losses * kMaxRankedStep;
        auto remainingMax = wins * kMaxRankedStep - losses * minimum;
        int64_t previous = opening;
        for (size_t i = 0; i < path.size(); ++i) {
            const int lower = results[i] ? minimum : -kMaxRankedStep;
            const int upper = results[i] ? kMaxRankedStep : -minimum;
            remainingMin -= lower;
            remainingMax -= upper;
            // Leave enough room for every remaining result to reach the measured endpoint.
            const auto low = (std::max)(previous + lower, closing - remainingMax);
            const auto high = (std::min)(previous + upper, closing - remainingMin);
            previous = std::clamp<int64_t>(path[i], low, high);
            path[i] = static_cast<int>((std::max)(int64_t{1}, previous));
        }
    }

    bool FinishedBeforeExit(const PendingPostMatchRecord& record) {
        return record.finishedBeforeExit && (record.localTeam == 0 || record.localTeam == 1);
    }

    bool Ahead(const PendingPostMatchRecord& record) {
        return record.score[record.localTeam] > record.score[1 - record.localTeam];
    }

    // The game reports a winner when the other team quits, so an unreported result means the local player left:
    // a loss, unless the final whistle had already gone.
    bool ExpectedWin(const PendingPostMatchRecord& record) {
        return record.resultKnown ? record.won : FinishedBeforeExit(record) && Ahead(record);
    }

    // Settles the unknown results between two observed ratings, or leaves them all unknown and returns false.
    // `unrecorded` counts games the provider saw in between that were never captured.
    bool InferResults(int openingMmr, int closingMmr, int maxStep, std::span<PendingPostMatchRecord* const> records,
                      int unrecorded = 0) {
        std::vector<PendingPostMatchRecord*> unknown;
        int wins = 0;
        int losses = 0;
        for (auto* record : records) {
            if (!record->resultKnown)
                unknown.push_back(record);
            else
                ++(record->won ? wins : losses);
        }
        if (unknown.empty()) return true;

        const int count = static_cast<int>(unknown.size());
        const int games = count + unrecorded;
        int fewest = -1;
        int most = -1;
        const auto fit = [&](const auto& fits) {
            for (int won = 0; won <= games; ++won) {
                if (!fits(wins + won, losses + games - won)) continue;
                if (fewest < 0) fewest = won;
                most = won;
            }
        };
        const int total = closingMmr - openingMmr;
        if (openingMmr > 0 && closingMmr > 0) {
            fit([&](int won, int lost) { return total >= won * kMinStep - lost * maxStep && total <= won * maxStep - lost * kMinStep; });
            if (fewest < 0 && unrecorded == 0)
                fit([&](int won, int lost) { return total > 0 ? won > 0 : total < 0 ? lost > 0
                                                                                    : won > 0 && lost > 0; });
        } else if (unrecorded == 0) {
            fit([](int, int) { return true; });
        }
        if (fewest < 0) return false;

        const auto settle = [](PendingPostMatchRecord& record, bool won) {
            record.won = won;
            record.resultKnown = true;
        };
        if (fewest == games || most == 0) {
            for (auto* record : unknown)
                settle(*record, most != 0);
            return true;
        }
        if (unrecorded != 0) return false;

        int finishedWins = 0;
        int open = 0;
        for (const auto* record : unknown) {
            if (FinishedBeforeExit(*record))
                finishedWins += Ahead(*record) ? 1 : 0;
            else if (!record->localPlayerDisappeared)
                ++open;
        }
        const int fewestOpen = fewest - finishedWins;
        const int mostOpen = most - finishedWins;
        if (mostOpen < 0 || fewestOpen > open || (fewestOpen > 0 && fewestOpen != open)) return false;
        for (auto* record : unknown) {
            const bool won = FinishedBeforeExit(*record) ? Ahead(*record) : !record->localPlayerDisappeared && fewestOpen > 0;
            settle(*record, won);
        }
        return true;
    }

    void Append(MmrReconciler::ReconcileResult& into, MmrReconciler::ReconcileResult&& next) {
        // One span may hold a match only once; the later write supersedes its reopened pre side.
        std::erase_if(into.span, [&](const auto& write) {
            return std::ranges::any_of(next.span, [&](const auto& later) { return later.matchGuid == write.matchGuid; });
        });
        std::ranges::move(next.span, std::back_inserter(into.span));
        std::ranges::move(next.updates, std::back_inserter(into.updates));
        std::ranges::move(next.confirmations, std::back_inserter(into.confirmations));
        into.applied |= next.applied;
        into.requestConfirmed |= next.requestConfirmed;
        into.currentSessionSeedMmr = next.currentSessionSeedMmr;
        into.shouldUpdatePreMatchSnapshot = next.shouldUpdatePreMatchSnapshot;
        into.allPendingCovered = next.allPendingCovered;
    }

    RatingSide Observed(int mmr, RatingEvidence evidence) {
        return {.state = RatingSideState::Observed, .mmr = mmr, .evidence = std::move(evidence)};
    }

    RatingSide Estimated(int mmr) {
        if (mmr <= 0) return {};
        return {.state = RatingSideState::Estimated, .mmr = mmr};
    }

    MatchRatingWrite WriteFor(const PendingPostMatchRecord& record, std::optional<bool> win = {}) {
        return {*record.capture, record.matchGuid, record.primaryId, record.attribution, win,
                record.sessionGeneration == (std::numeric_limits<uint64_t>::max)(), record.endedAtUnixMs,
                win ? win : record.resultKnown ? std::optional{record.won}
                                               : std::nullopt};
    }
}

int MmrReconciler::ResolvePostMatchBaseline(int requestedPreviousMmr,
                                            bool previousMmrIsPlaylistSpecific,
                                            std::span<const float> recentHistory) {
    if (previousMmrIsPlaylistSpecific && requestedPreviousMmr > 0) {
        return requestedPreviousMmr;
    }
    if (!recentHistory.empty()) {
        const int latestHistoryMmr = static_cast<int>(std::lround(recentHistory.back()));
        if (latestHistoryMmr > 0) return latestHistoryMmr;
    }
    return requestedPreviousMmr;
}

int MmrReconciler::EstimatePostMatchMmr(int previousMmr, bool won, std::span<const float> recentHistory,
                                        bool establishedRanked) {
    const int baselineMmr = ResolvePostMatchBaseline(previousMmr, true, recentHistory);
    if (baselineMmr <= 0) return 0;
    const int minStep = establishedRanked ? kMinRankedStep : 3;
    const int maxStep = establishedRanked ? kMaxRankedStep : 15;
    constexpr size_t kMaximumTransitions = 12;
    std::array<int, kMaximumTransitions> deltas;
    size_t count = 0;
    const size_t firstIndex = recentHistory.size() > kMaximumTransitions + 1
                                  ? recentHistory.size() - kMaximumTransitions
                                  : 1;
    for (size_t i = firstIndex; i < recentHistory.size(); ++i) {
        const int current = static_cast<int>(std::lround(recentHistory[i]));
        const int previous = static_cast<int>(std::lround(recentHistory[i - 1]));
        const int delta = std::abs(current - previous);
        if (delta >= minStep && delta <= maxStep) deltas[count++] = delta;
    }

    int estimatedDelta = 9;
    if (count > 0) {
        std::sort(deltas.begin(), deltas.begin() + count);
        const size_t middle = count / 2;
        estimatedDelta = count % 2 == 0
                             ? (deltas[middle - 1] + deltas[middle]) / 2
                             : deltas[middle];
    }

    return (std::max)(1, baselineMmr + (won ? estimatedDelta : -estimatedDelta));
}

void MmrReconciler::EnqueuePostMatch(const std::string& primaryId,
                                     const std::string& matchGuid,
                                     const std::string& playlist,
                                     int previousMmr,
                                     int previousMatches,
                                     bool previousMmrIsPlaylistSpecific,
                                     bool won,
                                     uint64_t sessionGeneration,
                                     RankCounterScope scope,
                                     int64_t preReceivedAtMs,
                                     int64_t endedAtUnixMs) {
    if (m_postMatchRecordsByGuid.count(matchGuid) || m_completedPostMatchGuids.count(matchGuid)) return;
    ResetPublicationBaselineForCounterRollback(primaryId, playlist, previousMatches, scope, preReceivedAtMs, endedAtUnixMs);
    auto& pendingGuids = m_pendingPostMatchesByPlaylist[PendingPostMatchKey(primaryId, playlist)];
    const bool followsPreviousSessionMatch = std::any_of(
        pendingGuids.begin(), pendingGuids.end(), [&](const std::string& guid) {
            const auto it = m_postMatchRecordsByGuid.find(guid);
            return it != m_postMatchRecordsByGuid.end() && it->second.sessionGeneration != sessionGeneration;
        });

    m_postMatchRecordsByGuid.emplace(
        matchGuid,
        PendingPostMatchRecord{
            .matchGuid = matchGuid,
            .primaryId = primaryId,
            .playlist = playlist,
            .preMatchMmr = previousMmr,
            .preMatchMatchesPlayed = previousMatches,
            .preMatchMmrIsPlaylistSpecific = previousMmrIsPlaylistSpecific,
            .won = won,
            .resultKnown = true,
            .sessionGeneration = sessionGeneration,
            .followsPreviousSessionMatch = followsPreviousSessionMatch,
            .counterScope = std::move(scope),
            .preReceivedAtMs = preReceivedAtMs,
            .endedAtUnixMs = endedAtUnixMs});

    pendingGuids.push_back(matchGuid);
    SetCapture(matchGuid, {});
}

void MmrReconciler::EnqueuePendingDestroyedMatch(const PendingDestroyedMatchMmrRefresh& pending,
                                                 uint64_t sessionGeneration) {
    if (m_postMatchRecordsByGuid.count(pending.matchGuid) ||
        m_completedPostMatchGuids.count(pending.matchGuid)) return;
    ResetPublicationBaselineForCounterRollback(pending.primaryId, pending.playlist, pending.previousMatches,
                                               pending.counterScope, pending.previousRankAtMs, pending.destroyedAtUnixMs);
    auto& pendingGuids = m_pendingPostMatchesByPlaylist[PendingPostMatchKey(pending.primaryId, pending.playlist)];
    const bool followsPreviousSessionMatch = std::any_of(
        pendingGuids.begin(), pendingGuids.end(), [&](const std::string& guid) {
            const auto it = m_postMatchRecordsByGuid.find(guid);
            return it != m_postMatchRecordsByGuid.end() && it->second.sessionGeneration != sessionGeneration;
        });

    m_postMatchRecordsByGuid.emplace(
        pending.matchGuid,
        PendingPostMatchRecord{
            .matchGuid = pending.matchGuid,
            .primaryId = pending.primaryId,
            .playlist = pending.playlist,
            .preMatchMmr = pending.previousMmr,
            .preMatchMatchesPlayed = pending.previousMatches,
            .preMatchMmrIsPlaylistSpecific = pending.previousMmrIsPlaylistSpecific,
            .won = false,
            .resultKnown = false,
            .destroyedMatch = true,
            .localPlayerDisappeared = pending.localPlayerDisappeared,
            .finishedBeforeExit = pending.finishedBeforeExit,
            .explicitLocalForfeit = pending.explicitLocalForfeit,
            .localTeam = pending.localTeam,
            .score = pending.score,
            .destroyedAtUnixMs = pending.destroyedAtUnixMs,
            .validCompetitiveMatch = pending.validCompetitiveMatch,
            .databaseMatchFinalized = false,
            .sessionGeneration = sessionGeneration,
            .followsPreviousSessionMatch = followsPreviousSessionMatch,
            .counterScope = pending.counterScope,
            .preReceivedAtMs = pending.previousRankAtMs,
            .endedAtUnixMs = pending.destroyedAtUnixMs});

    pendingGuids.push_back(pending.matchGuid);
    SetCapture(pending.matchGuid, {});
}

void MmrReconciler::SetOpening(PendingPostMatchRecord& record, const PublicationBoundary& boundary) {
    record.counterScope = boundary.scope;
    record.preMatchMmr = boundary.mmr;
    record.preMatchMmrIsPlaylistSpecific = true;
    record.preMatchMatchesPlayed = boundary.count;
    record.preReceivedAtMs = *boundary.side.evidence->effectiveToMs;
    record.attribution.pre = boundary.side;
    record.attribution.segment = boundary.segment;
    record.attribution.ordinal = boundary.ordinal + 1;
    record.attribution.counterOriginJson.reset();
}

void MmrReconciler::SetCapture(const std::string& guid, const std::optional<MatchRatingCapture>& capture) {
    auto& record = m_postMatchRecordsByGuid.at(guid);
    record.capture = capture;
    record.attribution.ratingKey = record.playlist;
    record.attribution.segment = capture ? capture->generation + ":" + std::to_string(capture->order) : guid;
    record.attribution.ordinal = 1;
    record.attribution.coverage = RatingCoverage::Open;
    const auto key = PendingPostMatchKey(record.primaryId, record.playlist);
    const auto carried = m_trackerPublicationBaselineByPlaylist.find(key);
    if (carried != m_trackerPublicationBaselineByPlaylist.end() &&
        m_pendingPostMatchesByPlaylist.at(key).front() == guid &&
        (!record.counterScope || record.counterScope == carried->second.scope) &&
        (record.preMatchMatchesPlayed < 0 || record.preMatchMatchesPlayed == carried->second.count) &&
        *carried->second.side.evidence->effectiveToMs <= record.endedAtUnixMs) {
        SetOpening(record, carried->second);
    } else {
        if (record.preMatchMmrIsPlaylistSpecific) record.attribution.pre = Estimated(record.preMatchMmr);
        if (record.HasCounterOrigin()) {
            const auto opening = CounterEvidence(record.counterScope, record.preMatchMatchesPlayed,
                                                 record.preReceivedAtMs, record.preReceivedAtMs);
            auto origin = nlohmann::json::parse(EncodeRatingEvidence(opening));
            if (record.attribution.pre.mmr) origin["capturedMmr"] = *record.attribution.pre.mmr;
            record.attribution.counterOriginJson = origin.dump();
            if (record.attribution.pre.mmr) {
                record.attribution.pre.evidence = RatingEvidence{
                    .source = opening.source, .receivedAtMs = opening.receivedAtMs, .count = opening.count};
            }
        }
    }
    if (record.destroyedMatch) {
        record.attribution.pendingOutcomeJson = nlohmann::json{
            {"v", 1}, {"disappeared", record.localPlayerDisappeared}, {"finished", record.finishedBeforeExit}}
                                                    .dump();
    }
}

const PendingPostMatchRecord& MmrReconciler::Restore(RestorableRatingMatch restored) {
    auto& saved = restored.match;
    PendingPostMatchRecord record{
        .matchGuid = std::move(saved.matchGuid),
        .primaryId = std::move(saved.account),
        .playlist = saved.attribution.ratingKey,
        .won = restored.win.value_or(false),
        .resultKnown = restored.win.has_value(),
        .destroyedMatch = !restored.win.has_value(),
        .localPlayerDisappeared = restored.disappeared,
        .finishedBeforeExit = restored.finishedBeforeExit,
        .localTeam = restored.localTeam,
        .score = restored.score,
        .destroyedAtUnixMs = restored.endedAtMs,
        .validCompetitiveMatch = !restored.win.has_value(),
        .databaseMatchFinalized = restored.win.has_value(),
        .sessionGeneration = (std::numeric_limits<uint64_t>::max)(),
        .endedAtUnixMs = restored.endedAtMs,
        .capture = std::move(saved.capture),
        .attribution = std::move(saved.attribution)};
    const auto& pre = record.attribution.pre;
    const auto opening = pre.state == RatingSideState::Observed ? pre.evidence
                         : record.attribution.counterOriginJson ? DecodeRatingEvidence(*record.attribution.counterOriginJson)
                                                                : std::nullopt;
    if (opening && opening->count && *opening->count >= 0 && *opening->count <= (std::numeric_limits<int>::max)()) {
        int bucket = -1;
        const auto* end = opening->scope.data() + opening->scope.size();
        const auto parsed = std::from_chars(opening->scope.data(), end, bucket);
        if (parsed.ec == std::errc{} && parsed.ptr == end && bucket >= 0 &&
            opening->receivedAtMs > 0 && opening->effectiveToMs &&
            *opening->effectiveToMs <= restored.endedAtMs) {
            record.counterScope = {opening->source, bucket};
            record.preMatchMatchesPlayed = static_cast<int>(*opening->count);
            record.preReceivedAtMs = *opening->effectiveToMs;
            if (pre.state == RatingSideState::Observed) {
                record.preMatchMmr = pre.mmr.value_or(0);
            } else {
                const auto origin = nlohmann::json::parse(*record.attribution.counterOriginJson, nullptr, false);
                const auto mmr = origin.find("capturedMmr");
                if (mmr != origin.end() && mmr->is_number_integer()) {
                    const auto value = mmr->get<int64_t>();
                    if (value > 0 && value <= (std::numeric_limits<int>::max)())
                        record.preMatchMmr = static_cast<int>(value);
                }
            }
            record.preMatchMmrIsPlaylistSpecific = record.preMatchMmr > 0;
        }
    }
    const auto guid = record.matchGuid;
    const auto [it, inserted] = m_postMatchRecordsByGuid.emplace(guid, std::move(record));
    const auto& savedRecord = it->second;
    if (inserted)
        m_pendingPostMatchesByPlaylist[PendingPostMatchKey(savedRecord.primaryId, savedRecord.playlist)].push_back(guid);
    return savedRecord;
}

void MmrReconciler::ResolvePendingDestroyedMatch(const std::string& matchGuid, bool won) {
    const auto it = m_postMatchRecordsByGuid.find(matchGuid);
    if (it != m_postMatchRecordsByGuid.end() && it->second.destroyedMatch) {
        it->second.won = won;
        it->second.resultKnown = true;
        it->second.databaseMatchFinalized = true;
    }
}

void MmrReconciler::VoidPendingDestroyedMatch(const std::string& matchGuid) {
    const auto it = m_postMatchRecordsByGuid.find(matchGuid);
    if (it == m_postMatchRecordsByGuid.end() || !it->second.destroyedMatch) return;
    const auto pending = m_pendingPostMatchesByPlaylist.find(PendingPostMatchKey(it->second.primaryId, it->second.playlist));
    std::erase(pending->second, matchGuid);
    if (pending->second.empty()) m_pendingPostMatchesByPlaylist.erase(pending);
    m_postMatchRecordsByGuid.erase(it);
    m_completedPostMatchGuids.insert(matchGuid);
}

bool MmrReconciler::HasPendingDestroyedMatch(const std::string& matchGuid) const {
    const auto it = m_postMatchRecordsByGuid.find(matchGuid);
    return it != m_postMatchRecordsByGuid.end() && it->second.destroyedMatch &&
           !it->second.databaseMatchFinalized;
}

size_t MmrReconciler::PendingPlaylistCount(const std::string& primaryId, const std::string& playlist) const {
    const auto it = m_pendingPostMatchesByPlaylist.find(PendingPostMatchKey(primaryId, playlist));
    return it == m_pendingPostMatchesByPlaylist.end() ? 0 : it->second.size();
}

const PendingPostMatchRecord* MmrReconciler::GetRecord(const std::string& matchGuid) const {
    const auto it = m_postMatchRecordsByGuid.find(matchGuid);
    return it == m_postMatchRecordsByGuid.end() ? nullptr : &it->second;
}

std::vector<MMRRequest> MmrReconciler::PendingRequestsForPlayer(const std::string& primaryId, uint64_t sessionGeneration) const {
    std::vector<MMRRequest> pendingPlaylists;
    for (const auto& [pendingKey, guids] : m_pendingPostMatchesByPlaylist) {
        if (guids.empty()) continue;
        const auto recordIt = m_postMatchRecordsByGuid.find(guids.front());
        if (recordIt == m_postMatchRecordsByGuid.end()) continue;
        const auto& record = recordIt->second;
        if (record.primaryId != primaryId || (record.sessionGeneration > sessionGeneration &&
                                              record.sessionGeneration != (std::numeric_limits<uint64_t>::max)())) {
            continue;
        }
        MMRRequest pendingReq;
        pendingReq.primaryId = record.primaryId;
        pendingReq.matchGuid = record.matchGuid;
        pendingReq.playlist = record.playlist;
        pendingReq.previousMmr = record.preMatchMmr;
        pendingReq.previousMatches = record.preMatchMatchesPlayed;
        pendingReq.previousMmrIsPlaylistSpecific = record.preMatchMmrIsPlaylistSpecific;
        pendingReq.won = record.won;
        pendingReq.resultKnown = record.resultKnown;
        pendingReq.sessionGeneration = record.sessionGeneration;
        pendingPlaylists.push_back(std::move(pendingReq));
    }
    return pendingPlaylists;
}

std::vector<std::string> MmrReconciler::PendingGuidsForPlayer(const std::string& primaryId) const {
    std::vector<std::string> guids;
    for (const auto& [guid, record] : m_postMatchRecordsByGuid) {
        if (record.primaryId == primaryId) guids.push_back(guid);
    }
    return guids;
}

void MmrReconciler::ResetPublicationBaselineForCounterRollback(const std::string& primaryId,
                                                               const std::string& playlist,
                                                               int previousMatches,
                                                               const RankCounterScope& scope,
                                                               int64_t preReceivedAtMs,
                                                               int64_t endedAtMs) {
    if (playlist.empty() || previousMatches < 0) return;
    const std::string key = PendingPostMatchKey(primaryId, playlist);
    const auto pendingIt = m_pendingPostMatchesByPlaylist.find(key);
    if (pendingIt != m_pendingPostMatchesByPlaylist.end() && !pendingIt->second.empty()) return;
    if (!scope || preReceivedAtMs <= 0 || preReceivedAtMs > endedAtMs) return;
    const auto baseline = m_trackerPublicationBaselineByPlaylist.find(key);
    if (baseline != m_trackerPublicationBaselineByPlaylist.end() && baseline->second.scope == scope &&
        previousMatches < baseline->second.count && preReceivedAtMs > baseline->second.side.evidence->receivedAtMs) {
        m_trackerPublicationBaselineByPlaylist.erase(baseline);
    }
    const auto found = m_publishedPostCounts.find(std::tie(key, scope.source, scope.bucket));
    if (found != m_publishedPostCounts.end() && !found->second.empty()) {
        const auto& [count, received] = *found->second.rbegin();
        if (previousMatches < count && preReceivedAtMs > received) found->second.clear();
    }
}

MmrReconciler::ReconcileResult MmrReconciler::ReconcileTrackerResponse(const MMRRequest& req,
                                                                       int fetchedMmr,
                                                                       int fetchedMatches,
                                                                       std::span<const float> visibleTail,
                                                                       uint64_t currentSessionGeneration,
                                                                       const std::string& myPrimaryId,
                                                                       bool inMatch,
                                                                       bool matchFinalized,
                                                                       const RawRatingLookup& rawRating,
                                                                       const RankCounterScope& replyScope,
                                                                       int64_t receivedAtMs,
                                                                       bool resolveDestroyedMatches,
                                                                       bool splitGaps,
                                                                       int64_t minLevelSettleMs) {
    ReconcileResult result;
    if (fetchedMmr <= 0 || fetchedMatches < 0 || req.playlist.empty() || !replyScope || receivedAtMs <= 0)
        return result;

    const std::string pendingKey = PendingPostMatchKey(req.primaryId, req.playlist);
    auto pendingIt = m_pendingPostMatchesByPlaylist.find(pendingKey);
    if (pendingIt == m_pendingPostMatchesByPlaylist.end() || pendingIt->second.empty()) {
        result.requestConfirmed = m_completedPostMatchGuids.count(req.matchGuid) > 0;
        return result;
    }

    const auto stream = std::tie(pendingKey, replyScope.source, replyScope.bucket);
    auto published = m_publishedPostCounts.find(stream);

    auto& pendingGuids = pendingIt->second;
    auto carried = m_trackerPublicationBaselineByPlaylist.find(pendingKey);
    const auto known = [](const PendingPostMatchRecord& record) { return record.HasCounterOrigin(); };
    const bool tracked = req.reason == MMRRequestReason::TrackedAccount;
    size_t freshnessCount = pendingGuids.size();
    if (tracked) {
        // Account refreshes supplement the post-match queue. Never skip an unanchored prefix or reset it.
        const auto& first = m_postMatchRecordsByGuid.at(pendingGuids.front());
        if (!known(first) || first.counterScope != replyScope || fetchedMatches <= first.preMatchMatchesPlayed ||
            receivedAtMs <= PreReceipt(first)) return result;
        // A saved sample can predate the opening of a later game outside its count.
        freshnessCount = static_cast<size_t>(fetchedMatches - first.preMatchMatchesPlayed);
        if (freshnessCount > pendingGuids.size()) return result;
    }
    // Recursive gap splits replay stored boundaries, not new provider observations.
    int64_t* trackedObservation = nullptr;
    if (splitGaps && replyScope.source == "ServerA") {
        auto& latest = m_latestServerObservations.try_emplace(stream, 0).first->second;
        if (receivedAtMs <= latest) return result;
        for (size_t i = 0; i < freshnessCount; ++i) {
            const auto& record = m_postMatchRecordsByGuid.at(pendingGuids[i]);
            if (known(record) && record.counterScope == replyScope && receivedAtMs <= PreReceipt(record))
                return result;
        }
        if (tracked)
            trackedObservation = &latest;
        else
            latest = receivedAtMs;
    }
    const auto closePrefix = [&](size_t size) {
        for (size_t i = 0; i < size; ++i) {
            const auto& guid = pendingGuids[i];
            auto& record = m_postMatchRecordsByGuid.at(guid);
            record.attribution.coverage = RatingCoverage::ClosedGap;
            const bool confirm = record.destroyedMatch && !record.databaseMatchFinalized && record.resultKnown;
            if (confirm) {
                record.attribution.pendingOutcomeJson.reset();
                result.confirmations.push_back({guid, record.won});
            }
            if (record.capture) result.span.push_back(WriteFor(record, confirm ? std::optional{record.won} : std::nullopt));
            m_completedPostMatchGuids.insert(guid);
            m_postMatchRecordsByGuid.erase(guid);
        }
        pendingGuids.erase(pendingGuids.begin(), pendingGuids.begin() + static_cast<std::ptrdiff_t>(size));
    };
    size_t opening = 0;
    if (carried == m_trackerPublicationBaselineByPlaylist.end() || carried->second.scope != replyScope) {
        while (opening < pendingGuids.size()) {
            const auto& record = m_postMatchRecordsByGuid.at(pendingGuids[opening]);
            if (record.endedAtUnixMs > receivedAtMs) return result;
            if (known(record) && record.counterScope == replyScope) {
                if (opening && fetchedMatches <= record.preMatchMatchesPlayed) return result;
                break;
            }
            ++opening;
        }
        if (opening == pendingGuids.size()) return result;
    }
    const auto& openingRecord = m_postMatchRecordsByGuid.at(pendingGuids[opening]);
    const bool hasPublishedCounts = published != m_publishedPostCounts.end() && !published->second.empty();
    size_t rollback = 0;
    if (known(openingRecord) && openingRecord.counterScope == replyScope &&
        fetchedMatches <= openingRecord.preMatchMatchesPlayed) {
        // A carried pre's effective time can precede the provider receipt that established its count.
        const auto highReceipt = hasPublishedCounts ? (std::max)(PreReceipt(openingRecord), published->second.rbegin()->second)
                                                    : PreReceipt(openingRecord);
        for (size_t i = opening + 1; i < pendingGuids.size(); ++i) {
            const auto& prior = m_postMatchRecordsByGuid.at(pendingGuids[i - 1]);
            const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[i]);
            if (next.endedAtUnixMs > receivedAtMs) break;
            const auto preReceipt = PreReceipt(next);
            if (known(next) && next.counterScope == replyScope && preReceipt <= next.endedAtUnixMs &&
                preReceipt > (std::max)(prior.endedAtUnixMs, highReceipt) &&
                next.preMatchMatchesPlayed < openingRecord.preMatchMatchesPlayed && fetchedMatches > next.preMatchMatchesPlayed) {
                rollback = i;
                break;
            }
        }
    }
    if (rollback) {
        closePrefix(rollback);
        m_trackerPublicationBaselineByPlaylist.erase(pendingKey);
        carried = m_trackerPublicationBaselineByPlaylist.end();
        if (hasPublishedCounts) published->second.clear();
    } else {
        if (hasPublishedCounts && published->second.contains(fetchedMatches)) return result;
        closePrefix(opening);
    }
    auto& oldestRecord = m_postMatchRecordsByGuid.at(pendingGuids.front());
    if (oldestRecord.endedAtUnixMs > receivedAtMs ||
        (oldestRecord.counterScope && oldestRecord.counterScope != replyScope)) return result;
    const bool usesCarried = carried != m_trackerPublicationBaselineByPlaylist.end() && carried->second.scope == replyScope &&
                             (!known(oldestRecord) || carried->second.count == oldestRecord.preMatchMatchesPlayed ||
                              (oldestRecord.attribution.pre.state == RatingSideState::Observed &&
                               oldestRecord.attribution.pre.evidence->count == carried->second.count));
    const int publicationBaseline = usesCarried ? carried->second.count : oldestRecord.preMatchMatchesPlayed;
    const auto baselineReceipt = usesCarried ? carried->second.side.evidence->receivedAtMs : PreReceipt(oldestRecord);
    const int ratingBaseline = usesCarried                                  ? carried->second.mmr
                               : oldestRecord.preMatchMmrIsPlaylistSpecific ? oldestRecord.preMatchMmr
                                                                            : 0;
    if (!tracked && (oldestRecord.levelCount != fetchedMatches || fetchedMmr != ratingBaseline))
        oldestRecord.levelCount = -1;
    if (publicationBaseline < 0 || fetchedMatches == publicationBaseline) return result;
    size_t eligible = 0;
    for (const auto& guid : pendingGuids) {
        const auto& record = m_postMatchRecordsByGuid.at(guid);
        if (record.endedAtUnixMs > receivedAtMs) break;
        if (eligible > 0 && known(record) && record.preMatchMatchesPlayed < publicationBaseline) {
            const auto& prior = m_postMatchRecordsByGuid.at(pendingGuids[eligible - 1]);
            const auto preReceipt = PreReceipt(record);
            if (preReceipt <= record.endedAtUnixMs &&
                preReceipt > (std::max)(prior.endedAtUnixMs, baselineReceipt)) break;
        }
        if (known(record) && (record.counterScope != replyScope ||
                              record.preMatchMatchesPlayed > publicationBaseline + static_cast<int64_t>(eligible))) break;
        ++eligible;
    }
    const auto advanced = static_cast<int64_t>(fetchedMatches) - publicationBaseline;
    const int maxStep = publicationBaseline < kEarlySeasonGames ? kEarlySeasonMaxStep : kMaxStep;
    if (tracked) {
        if (advanced <= 0 || advanced > static_cast<int64_t>(eligible) || (advanced > 1 && ratingBaseline <= 0))
            return result;
        if (eligible < pendingGuids.size() && m_postMatchRecordsByGuid.at(pendingGuids[eligible]).endedAtUnixMs <= receivedAtMs)
            return result;
        int64_t endedAt = 0;
        for (size_t i = 0; i < static_cast<size_t>(advanced); ++i) {
            const auto& record = m_postMatchRecordsByGuid.at(pendingGuids[i]);
            if (!record.resultKnown || record.endedAtUnixMs <= endedAt || record.endedAtUnixMs >= receivedAtMs ||
                (record.counterScope && record.counterScope != replyScope)) return result;
            endedAt = record.endedAtUnixMs;
        }
        if (static_cast<size_t>(advanced) < pendingGuids.size()) {
            const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[static_cast<size_t>(advanced)]);
            if (known(next) && next.counterScope == replyScope && next.preMatchMatchesPlayed == fetchedMatches &&
                next.preMatchMmrIsPlaylistSpecific && next.preMatchMmr != fetchedMmr) return result;
        }
    }
    const auto collect = [&](size_t size) {
        std::vector<PendingPostMatchRecord*> records;
        records.reserve(size);
        for (size_t index = 0; index < size; ++index) {
            auto& record = m_postMatchRecordsByGuid.at(pendingGuids[index]);
            if (record.destroyedMatch && !record.resultKnown && record.explicitLocalForfeit) {
                record.won = false;
                record.resultKnown = true;
            }
            records.push_back(&record);
        }
        return records;
    };
    if (advanced < 0 || advanced > static_cast<int64_t>(eligible)) {
        if (advanced > 0 && resolveDestroyedMatches) {
            // Settle what the last matching opening rating covers before giving up on the rest.
            for (size_t split = eligible; splitGaps && split > 1;) {
                --split;
                const auto& opened = m_postMatchRecordsByGuid.at(pendingGuids[split]);
                if (!known(opened) || opened.counterScope != replyScope || !opened.preMatchMmrIsPlaylistSpecific ||
                    opened.preMatchMmr <= 0 || opened.preMatchMatchesPlayed != publicationBaseline + static_cast<int>(split) ||
                    opened.preReceivedAtMs < m_postMatchRecordsByGuid.at(pendingGuids[split - 1]).endedAtUnixMs) continue;
                const auto front = pendingGuids.front();
                auto head = ReconcileTrackerResponse(req, opened.preMatchMmr, opened.preMatchMatchesPlayed, visibleTail,
                                                     currentSessionGeneration, myPrimaryId, inMatch, matchFinalized, rawRating,
                                                     replyScope, opened.preReceivedAtMs, true, false, minLevelSettleMs);
                if (GetRecord(front)) break;
                Append(result, std::move(head));
                Append(result, ReconcileTrackerResponse(req, fetchedMmr, fetchedMatches, visibleTail, currentSessionGeneration,
                                                        myPrimaryId, inMatch, matchFinalized, rawRating, replyScope,
                                                        receivedAtMs, true, false, minLevelSettleMs));
                return result;
            }
            int closingMmr = fetchedMmr;
            int64_t closingCount = fetchedMatches;
            if (eligible < pendingGuids.size()) {
                const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[eligible]);
                if (next.endedAtUnixMs <= receivedAtMs) {
                    const bool usable = known(next) && next.counterScope == replyScope && next.preMatchMmrIsPlaylistSpecific &&
                                        next.preMatchMatchesPlayed > publicationBaseline + static_cast<int64_t>(eligible) &&
                                        next.preReceivedAtMs >= m_postMatchRecordsByGuid.at(pendingGuids[eligible - 1]).endedAtUnixMs;
                    closingMmr = usable ? next.preMatchMmr : 0;
                    closingCount = usable ? next.preMatchMatchesPlayed : 0;
                }
            }
            const auto records = collect(eligible);
            const auto unrecorded = closingCount - publicationBaseline - static_cast<int64_t>(eligible);
            if (closingMmr > 0 && unrecorded > 0)
                (void)InferResults(ratingBaseline, closingMmr, maxStep, records, static_cast<int>(unrecorded));
        }
        closePrefix(eligible);
        m_trackerPublicationBaselineByPlaylist.erase(pendingKey);
        if (pendingGuids.empty()) m_pendingPostMatchesByPlaylist.erase(pendingIt);
        return result;
    }
    const size_t coveredCount = static_cast<size_t>(advanced);

    const auto covered = collect(coveredCount);
    const auto& targetRecord = *covered.back();
    if (ratingBaseline > 0 && coveredCount == 1 && targetRecord.resultKnown &&
        UseRankedSteps(req.playlist, publicationBaseline)) {
        const int change = fetchedMmr - ratingBaseline;
        if (change && (change > 0) != targetRecord.won) return result;
        // The rating can already include another finished game while the count still lags.
        if (eligible > 1 && std::abs(change) >= kCombinedRankedStep) {
            const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[1]);
            if (next.resultKnown && next.won == targetRecord.won) return result;
        }
    }
    if (known(targetRecord) && targetRecord.preMatchMmrIsPlaylistSpecific &&
        targetRecord.counterScope == replyScope &&
        targetRecord.preMatchMatchesPlayed == fetchedMatches - 1 && fetchedMmr == targetRecord.preMatchMmr) {
        return result;
    }
    if (ratingBaseline > 0 && fetchedMmr == ratingBaseline) {
        // The provider can publish a new count before the rating catches up
        if (oldestRecord.levelCount != fetchedMatches) {
            oldestRecord.levelCount = fetchedMatches;
            oldestRecord.levelSinceMs = receivedAtMs;
        }
        const auto wins = std::ranges::count_if(covered, [](const auto* record) { return ExpectedWin(*record); });
        if (wins == 0 || wins == static_cast<std::ptrdiff_t>(coveredCount)) return result;
        if (receivedAtMs - oldestRecord.levelSinceMs < (std::max)(kLevelRatingSettleMs, minLevelSettleMs)) {
            if (trackedObservation) *trackedObservation = receivedAtMs;
            return result;
        }
    }

    // Observed rating after each covered match, or 0. A later match's opening rating settles the ones before it.
    std::vector<int> checkpoints(coveredCount, 0);
    checkpoints.back() = fetchedMmr;
    size_t spanStart = 0;
    int spanMmr = ratingBaseline;
    for (size_t index = 0; index + 1 < coveredCount; ++index) {
        const auto& record = *covered[index];
        const auto& next = *covered[index + 1];
        const int boundaryCount = publicationBaseline + static_cast<int>(index) + 1;
        if (!known(next) || next.counterScope != replyScope || !next.preMatchMmrIsPlaylistSpecific || next.preMatchMmr <= 0 ||
            next.preMatchMatchesPlayed != boundaryCount || next.preReceivedAtMs < record.endedAtUnixMs ||
            (index == spanStart && next.preMatchMmr == spanMmr) ||
            (published != m_publishedPostCounts.end() && published->second.contains(boundaryCount))) continue;
        if (spanMmr > 0 && index == spanStart && record.resultKnown &&
            UseRankedSteps(req.playlist, boundaryCount - 1)) {
            const int change = next.preMatchMmr - spanMmr;
            if ((change > 0) != record.won ||
                (std::abs(change) >= kCombinedRankedStep && next.resultKnown && next.won == record.won)) continue;
        }
        checkpoints[index] = next.preMatchMmr;
        spanMmr = next.preMatchMmr;
        spanStart = index + 1;
    }

    const auto forEachSpan = [&](const auto& visit) {
        int openingMmr = ratingBaseline;
        for (size_t start = 0, index = 0; index < coveredCount; ++index) {
            if (checkpoints[index] <= 0) continue;
            visit(start, index + 1 - start, openingMmr, checkpoints[index]);
            openingMmr = checkpoints[index];
            start = index + 1;
        }
    };

    if (tracked) {
        // Check each measured interval, not just the total. An intermediate reading can expose a stale endpoint.
        bool consistent = true;
        forEachSpan([&](size_t start, size_t size, int openingMmr, int closingMmr) {
            if (openingMmr <= 0) return;
            const auto games = std::span(covered).subspan(start, size);
            const auto wins = std::ranges::count_if(games, [](const auto* record) { return record->won; });
            const auto losses = static_cast<int64_t>(size) - wins;
            const auto change = closingMmr - openingMmr;
            consistent &= change >= wins - losses * maxStep && change <= wins * maxStep - losses;
        });
        if (!consistent) return result;
        if (trackedObservation) *trackedObservation = receivedAtMs;
    }

    if (std::ranges::any_of(covered, [](const auto* record) { return !record->resultKnown; })) {
        if (!resolveDestroyedMatches) return result;
        bool settled = true;
        forEachSpan([&](size_t start, size_t size, int openingMmr, int closingMmr) {
            settled &= InferResults(openingMmr, closingMmr, maxStep, std::span(covered).subspan(start, size));
        });
        if (!settled) {
            // No later reply can split this span, so keeping it open would block every newer match.
            closePrefix(coveredCount);
            m_trackerPublicationBaselineByPlaylist.erase(pendingKey);
            if (pendingGuids.empty()) m_pendingPostMatchesByPlaylist.erase(pendingIt);
            return result;
        }
    }

    std::vector<int> reconciledPath(coveredCount, 0);
    forEachSpan([&](size_t start, size_t size, int openingMmr, int closingMmr) {
        if (size == 1) return;
        std::vector<int> estimatedPath;
        estimatedPath.reserve(size);
        std::vector<bool> results;
        results.reserve(size);
        int lastEstimatedMmr = openingMmr;
        for (size_t index = start; index < start + size; ++index) {
            const bool won = covered[index]->won;
            results.push_back(won);
            const auto& saved = covered[index]->attribution.post;
            if (saved.state == RatingSideState::Estimated && saved.mmr) {
                lastEstimatedMmr = *saved.mmr;
            } else if (const auto point = rawRating ? rawRating(pendingGuids[index]) : std::nullopt;
                       point && point->mmr > 0 && point->estimated) {
                lastEstimatedMmr = point->mmr;
            } else {
                const int synthesizedMmr = lastEstimatedMmr + (won ? 9 : -9);
                lastEstimatedMmr = synthesizedMmr > 0 ? synthesizedMmr : (std::max)(1, lastEstimatedMmr);
            }
            estimatedPath.push_back(lastEstimatedMmr);
        }
        auto path = MmrServiceDetail::ReconcileEstimatedPath(openingMmr, closingMmr, estimatedPath, results);
        if (openingMmr > 0 && UseRankedSteps(req.playlist, publicationBaseline + static_cast<int>(start))) {
            if (path.empty()) path = std::move(estimatedPath);
            FitRankedSteps(openingMmr, closingMmr, path, results);
        }
        std::ranges::copy(path, reconciledPath.begin() + static_cast<std::ptrdiff_t>(start));
    });
    int chainMmr = ratingBaseline;
    RatingSide previousSide = usesCarried ? carried->second.side : RatingSide{};
    if (!usesCarried && oldestRecord.attribution.pre.state == RatingSideState::Observed)
        previousSide = oldestRecord.attribution.pre;
    else if (!usesCarried && ratingBaseline > 0)
        previousSide = Observed(ratingBaseline, CounterEvidence(replyScope, publicationBaseline,
                                                                oldestRecord.preReceivedAtMs, oldestRecord.preReceivedAtMs));
    const auto segment = usesCarried ? carried->second.segment : *oldestRecord.attribution.segment;
    const auto firstOrdinal = usesCarried ? carried->second.ordinal + 1 : *oldestRecord.attribution.ordinal;
    if (published == m_publishedPostCounts.end()) published = m_publishedPostCounts.try_emplace(stream).first;

    for (size_t index = 0; index < coveredCount; ++index) {
        const std::string guid = pendingGuids[index];
        auto rIt = m_postMatchRecordsByGuid.find(guid);
        if (rIt == m_postMatchRecordsByGuid.end()) continue;
        auto& record = rIt->second;
        const bool inSession = record.sessionGeneration == currentSessionGeneration;

        const int boundaryCount = publicationBaseline + static_cast<int>(index) + 1;
        std::optional<RatingEvidence> evidence;
        int resolvedMmr = checkpoints[index];
        if (resolvedMmr > 0) {
            const auto observedAtMs = index + 1 == coveredCount ? receivedAtMs : covered[index + 1]->preReceivedAtMs;
            evidence = CounterEvidence(replyScope, boundaryCount, observedAtMs, record.endedAtUnixMs);
            published->second.try_emplace(boundaryCount, observedAtMs);
        } else if (reconciledPath[index] > 0) {
            resolvedMmr = reconciledPath[index];
        } else {
            const auto point = inSession && rawRating ? rawRating(guid) : std::nullopt;
            resolvedMmr = point && point->mmr > 0 ? point->mmr : EstimatePostMatchMmr(chainMmr, record.won, visibleTail);
        }
        if (resolvedMmr <= 0) resolvedMmr = (std::max)(1, chainMmr);

        const int sessionStartMmr = previousSide.state == RatingSideState::Observed
                                        ? previousSide.mmr.value_or(0)
                                        : 0;

        auto& facts = record.attribution;
        facts.segment = segment;
        facts.ordinal = firstOrdinal + static_cast<int64_t>(index);
        facts.coverage = RatingCoverage::Covered;
        // Preserve the measured endpoint, but not a per-game delta across an unexplained jump.
        const bool gap = evidence && previousSide.state == RatingSideState::Estimated &&
                         reconciledPath[index] > 0 && reconciledPath[index] != resolvedMmr;
        facts.pre = gap ? RatingSide{} : previousSide;
        facts.post = evidence ? Observed(resolvedMmr, std::move(*evidence)) : Estimated(resolvedMmr);
        if (index != 0 || usesCarried) facts.counterOriginJson.reset();
        facts.pendingOutcomeJson.reset();
        previousSide = facts.post;
        const bool confirm = record.destroyedMatch && !record.databaseMatchFinalized;
        if (record.capture) result.span.push_back(WriteFor(record, confirm ? std::optional{record.won} : std::nullopt));
        result.updates.push_back({guid, record.sessionGeneration, sessionStartMmr, facts});

        if (confirm) result.confirmations.push_back({guid, record.won});

        if (guid == req.matchGuid) {
            result.requestConfirmed = true;
        }
        m_completedPostMatchGuids.insert(guid);
        chainMmr = resolvedMmr;
    }

    if (coveredCount == pendingGuids.size() && result.updates.back().sessionGeneration != currentSessionGeneration &&
        oldestRecord.sessionGeneration != (std::numeric_limits<uint64_t>::max)())
        result.currentSessionSeedMmr = fetchedMmr;

    const bool allPendingCovered = coveredCount >= pendingGuids.size();
    result.allPendingCovered = allPendingCovered;

    const auto head = m_trackerPublicationBaselineByPlaylist.insert_or_assign(pendingKey, PublicationBoundary{
                                                                                              fetchedMatches, fetchedMmr, replyScope, previousSide, segment, firstOrdinal + static_cast<int64_t>(coveredCount) - 1})
                          .first;
    if (!allPendingCovered) {
        auto& next = m_postMatchRecordsByGuid.at(pendingGuids[coveredCount]);
        if ((!next.counterScope || next.counterScope == replyScope) &&
            (!known(next) || (next.preMatchMatchesPlayed <= fetchedMatches && next.preReceivedAtMs <= receivedAtMs)) &&
            next.endedAtUnixMs >= *previousSide.evidence->effectiveToMs) {
            // A delayed publication can replace the opening after we already estimated this match.
            if (next.resultKnown && next.attribution.post.state == RatingSideState::Estimated &&
                next.attribution.pre.mmr != fetchedMmr)
                next.attribution.post = Estimated(EstimatePostMatchMmr(fetchedMmr, next.won, visibleTail,
                                                                       UseRankedSteps(next.playlist, fetchedMatches)));
            SetOpening(next, head->second);
            if (next.capture) result.span.push_back(WriteFor(next));
        }
    }
    for (size_t index = 0; index < coveredCount; ++index) {
        m_postMatchRecordsByGuid.erase(pendingGuids[index]);
    }
    if (allPendingCovered) {
        m_pendingPostMatchesByPlaylist.erase(pendingIt);
    } else {
        pendingGuids.erase(pendingGuids.begin(), pendingGuids.begin() + static_cast<std::ptrdiff_t>(coveredCount));
    }

    result.shouldUpdatePreMatchSnapshot =
        allPendingCovered && inMatch && !matchFinalized && req.primaryId == myPrimaryId;
    result.applied = true;
    return result;
}

MmrReconciler::ProvisionalResult MmrReconciler::EnsureProvisionalPoint(const MMRRequest& req,
                                                                       int baselineMmr,
                                                                       int fetchedMmr,
                                                                       std::span<const float> visibleTail,
                                                                       int sessionInitialMmr) {
    ProvisionalResult result;
    if (req.matchGuid.empty() || req.playlist.empty()) return result;

    const auto recordIt = m_postMatchRecordsByGuid.find(req.matchGuid);
    if (recordIt == m_postMatchRecordsByGuid.end()) return result;
    auto& record = recordIt->second;

    auto& pre = record.attribution.pre;
    // The graph skips unknown outcomes. Only chain a repeated roster sample to its immediate predecessor.
    if (record.resultKnown && pre.state == RatingSideState::Estimated && pre.evidence &&
        record.HasCounterOrigin() && !visibleTail.empty()) {
        const int latest = static_cast<int>(std::lround(visibleTail.back()));
        if (latest > 0 && pre.mmr != latest) {
            const auto& pending = m_pendingPostMatchesByPlaylist.at(PendingPostMatchKey(record.primaryId, record.playlist));
            const auto current = std::find(pending.rbegin(), pending.rend(), record.matchGuid);
            if (current + 1 != pending.rend()) {
                const auto& prior = m_postMatchRecordsByGuid.at(*(current + 1));
                if (prior.resultKnown && prior.sessionGeneration == record.sessionGeneration &&
                    prior.endedAtUnixMs <= record.endedAtUnixMs && prior.counterScope == record.counterScope &&
                    prior.preMatchMatchesPlayed == record.preMatchMatchesPlayed && prior.preMatchMmr == record.preMatchMmr &&
                    prior.attribution.pre.evidence && prior.attribution.post.state == RatingSideState::Estimated &&
                    prior.attribution.post.mmr == latest)
                    pre.SetEstimatedMmr(latest);
            }
        }
    }

    int opening = pre.mmr.value_or(0);
    if (opening <= 0) opening = ResolvePostMatchBaseline(sessionInitialMmr, false, visibleTail);
    if (opening <= 0 && record.preMatchMmrIsPlaylistSpecific) opening = baselineMmr;
    int provisionalMmr = opening > 0 ? opening : fetchedMmr > 0 ? fetchedMmr
                                                                : baselineMmr;
    if (record.resultKnown && opening > 0)
        provisionalMmr = EstimatePostMatchMmr(opening, record.won, visibleTail,
                                              UseRankedSteps(record.playlist, record.preMatchMatchesPlayed));
    if (provisionalMmr <= 0) return result;

    result.openingMmr = record.followsPreviousSessionMatch ? 0 : pre.mmr.value_or(0);
    result.capturedCount = record.preMatchMatchesPlayed;
    if (record.destroyedMatch && !record.databaseMatchFinalized) {
        result.unresolvedMmr = provisionalMmr;
    } else {
        record.attribution.post = Estimated(provisionalMmr);
        result.attribution = record.attribution;
        if (record.capture) result.pendingWrite = WriteFor(record);
    }
    result.applied = true;
    return result;
}
