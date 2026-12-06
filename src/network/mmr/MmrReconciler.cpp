#include "network/mmr/MmrReconciler.hpp"
#include <algorithm>
#include <charconv>
#include <limits>
#include <cmath>
#include <numeric>
#include <nlohmann/json.hpp>

using namespace database::repository;

namespace {
    RatingEvidence CounterEvidence(const RankCounterScope& scope, int count, int64_t receivedAt, int64_t effectiveAt) {
        return {.source = scope.source, .receivedAtMs = receivedAt, .count = count, .scope = std::to_string(scope.bucket), .effectiveFromMs = effectiveAt, .effectiveToMs = effectiveAt};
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
                record.sessionGeneration == (std::numeric_limits<uint64_t>::max)()};
    }
}

bool MmrReconciler::IsPostMatchMmrStale(int previousMmr, int fetchedMmr, int previousMatches, int fetchedMatches) {
    if (fetchedMmr <= 0) return true;

    if (previousMatches >= 0 && fetchedMatches >= 0) {
        return fetchedMatches <= previousMatches;
    }

    if (previousMmr <= 0) return true;
    return fetchedMmr == previousMmr;
}

size_t MmrReconciler::CoveredPendingMatchCount(int oldestPreviousMatches,
                                               int fetchedMatches,
                                               size_t pendingCount) {
    if (oldestPreviousMatches < 0 || fetchedMatches <= oldestPreviousMatches || pendingCount == 0) return 0;
    const size_t matchDelta = static_cast<size_t>(fetchedMatches - oldestPreviousMatches);
    return (std::min)(matchDelta, pendingCount);
}

int MmrReconciler::ResolvePostMatchBaseline(int requestedPreviousMmr,
                                            bool previousMmrIsPlaylistSpecific,
                                            const std::vector<float>& recentHistory) {
    if (previousMmrIsPlaylistSpecific && requestedPreviousMmr > 0) {
        return requestedPreviousMmr;
    }
    if (!recentHistory.empty()) {
        const int latestHistoryMmr = static_cast<int>(std::lround(recentHistory.back()));
        if (latestHistoryMmr > 0) return latestHistoryMmr;
    }
    return requestedPreviousMmr;
}

int MmrReconciler::EstimatePostMatchMmr(int previousMmr, bool won, const std::vector<float>& recentHistory) {
    const int baselineMmr = ResolvePostMatchBaseline(previousMmr, false, recentHistory);
    if (baselineMmr <= 0) return 0;
    std::vector<int> deltas;
    constexpr size_t kMaximumTransitions = 12;
    const size_t firstIndex = recentHistory.size() > kMaximumTransitions + 1
                                  ? recentHistory.size() - kMaximumTransitions
                                  : 1;
    for (size_t i = firstIndex; i < recentHistory.size(); ++i) {
        const int current = static_cast<int>(std::lround(recentHistory[i]));
        const int previous = static_cast<int>(std::lround(recentHistory[i - 1]));
        const int delta = std::abs(current - previous);
        if (delta >= 3 && delta <= 15) deltas.push_back(delta);
    }

    int estimatedDelta = 9;
    if (!deltas.empty()) {
        std::sort(deltas.begin(), deltas.end());
        const size_t middle = deltas.size() / 2;
        estimatedDelta = deltas.size() % 2 == 0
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
    ResetPublicationBaselineForCounterRollback(primaryId, playlist, previousMatches);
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
    ResetPublicationBaselineForCounterRollback(pending.primaryId, pending.playlist, pending.previousMatches);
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

void MmrReconciler::SetCapture(const std::string& guid, const std::optional<MatchRatingCapture>& capture) {
    auto& record = m_postMatchRecordsByGuid.at(guid);
    record.capture = capture;
    record.attribution.ratingKey = record.playlist;
    record.attribution.segment = capture ? capture->generation + ":" + std::to_string(capture->order) : guid;
    record.attribution.ordinal = 1;
    record.attribution.coverage = RatingCoverage::Open;
    if (record.preMatchMmrIsPlaylistSpecific) record.attribution.pre = Estimated(record.preMatchMmr);
    if (record.counterScope && record.preMatchMatchesPlayed >= 0 &&
        record.preReceivedAtMs > 0 && record.preReceivedAtMs <= record.endedAtUnixMs) {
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
    if (record.destroyedMatch) {
        record.attribution.pendingOutcomeJson = nlohmann::json{
            {"v", 1}, {"disappeared", record.localPlayerDisappeared}}
                                                    .dump();
    }
}

void MmrReconciler::Restore(RestorableRatingMatch restored) {
    auto& saved = restored.match;
    PendingPostMatchRecord record{
        .matchGuid = std::move(saved.matchGuid),
        .primaryId = std::move(saved.account),
        .playlist = saved.attribution.ratingKey,
        .won = restored.win.value_or(false),
        .resultKnown = restored.win.has_value(),
        .destroyedMatch = !restored.win.has_value(),
        .localPlayerDisappeared = restored.disappeared,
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
    auto key = PendingPostMatchKey(record.primaryId, record.playlist);
    const auto guid = record.matchGuid;
    if (m_postMatchRecordsByGuid.emplace(guid, std::move(record)).second)
        m_pendingPostMatchesByPlaylist[std::move(key)].push_back(guid);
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
                                                               int previousMatches) {
    if (playlist.empty() || previousMatches < 0) return;
    const std::string key = PendingPostMatchKey(primaryId, playlist);
    const auto pendingIt = m_pendingPostMatchesByPlaylist.find(key);
    if (pendingIt != m_pendingPostMatchesByPlaylist.end() && !pendingIt->second.empty()) return;
    const auto baselineIt = m_trackerPublicationBaselineByPlaylist.find(key);
    if (baselineIt != m_trackerPublicationBaselineByPlaylist.end() && previousMatches < baselineIt->second.count) {
        m_trackerPublicationBaselineByPlaylist.erase(baselineIt);
    }
}

MmrReconciler::ReconcileResult MmrReconciler::ReconcileTrackerResponse(const MMRRequest& req,
                                                                       int fetchedMmr,
                                                                       int fetchedMatches,
                                                                       const std::vector<float>& historyY,
                                                                       uint64_t currentSessionGeneration,
                                                                       const std::string& myPrimaryId,
                                                                       bool inMatch,
                                                                       bool matchFinalized,
                                                                       const std::vector<SessionMmrPoint>* points,
                                                                       const RankCounterScope& replyScope,
                                                                       int64_t receivedAtMs,
                                                                       bool resolveDestroyedMatches) {
    ReconcileResult result;
    if (fetchedMmr <= 0 || fetchedMatches < 0 || req.playlist.empty() || !replyScope || receivedAtMs <= 0)
        return result;

    const std::string pendingKey = PendingPostMatchKey(req.primaryId, req.playlist);
    auto pendingIt = m_pendingPostMatchesByPlaylist.find(pendingKey);
    if (pendingIt == m_pendingPostMatchesByPlaylist.end() || pendingIt->second.empty()) {
        result.requestConfirmed = m_completedPostMatchGuids.count(req.matchGuid) > 0;
        return result;
    }

    auto& pendingGuids = pendingIt->second;
    auto carried = m_trackerPublicationBaselineByPlaylist.find(pendingKey);
    const auto known = [&](const PendingPostMatchRecord& record) {
        return record.counterScope && record.preMatchMatchesPlayed >= 0 &&
               record.preReceivedAtMs > 0 && record.preReceivedAtMs <= record.endedAtUnixMs;
    };
    const auto closePrefix = [&](size_t size) {
        for (size_t i = 0; i < size; ++i) {
            const auto& guid = pendingGuids[i];
            auto& record = m_postMatchRecordsByGuid.at(guid);
            record.attribution.coverage = RatingCoverage::ClosedGap;
            if (record.capture) result.span.push_back(WriteFor(record));
            m_completedPostMatchGuids.insert(guid);
            m_postMatchRecordsByGuid.erase(guid);
        }
        pendingGuids.erase(pendingGuids.begin(), pendingGuids.begin() + static_cast<std::ptrdiff_t>(size));
    };
    if (carried == m_trackerPublicationBaselineByPlaylist.end() || carried->second.scope != replyScope) {
        size_t opening = 0;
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
        closePrefix(opening);
    }
    const auto& openingRecord = m_postMatchRecordsByGuid.at(pendingGuids.front());
    if (known(openingRecord) && openingRecord.counterScope == replyScope) {
        for (size_t i = 1; i < pendingGuids.size(); ++i) {
            const auto& prior = m_postMatchRecordsByGuid.at(pendingGuids[i - 1]);
            const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[i]);
            if (next.endedAtUnixMs > receivedAtMs) break;
            if (known(next) && next.counterScope == replyScope &&
                next.preReceivedAtMs > prior.endedAtUnixMs &&
                next.preMatchMatchesPlayed < openingRecord.preMatchMatchesPlayed &&
                fetchedMatches > next.preMatchMatchesPlayed && fetchedMatches <= openingRecord.preMatchMatchesPlayed) {
                closePrefix(i);
                m_trackerPublicationBaselineByPlaylist.erase(pendingKey);
                carried = m_trackerPublicationBaselineByPlaylist.end();
                break;
            }
        }
    }
    auto& oldestRecord = m_postMatchRecordsByGuid.at(pendingGuids.front());
    if (oldestRecord.endedAtUnixMs > receivedAtMs ||
        (oldestRecord.counterScope && oldestRecord.counterScope != replyScope)) return result;
    const bool usesCarried = carried != m_trackerPublicationBaselineByPlaylist.end() && carried->second.scope == replyScope &&
                             (!known(oldestRecord) || carried->second.count == oldestRecord.preMatchMatchesPlayed ||
                              (oldestRecord.attribution.pre.state == RatingSideState::Observed &&
                               oldestRecord.attribution.pre.evidence->count == carried->second.count));
    const int publicationBaseline = usesCarried ? carried->second.count : oldestRecord.preMatchMatchesPlayed;
    const int ratingBaseline = usesCarried                                  ? carried->second.mmr
                               : oldestRecord.preMatchMmrIsPlaylistSpecific ? oldestRecord.preMatchMmr
                                                                            : 0;
    if (publicationBaseline < 0 || fetchedMatches == publicationBaseline) return result;
    size_t eligible = 0;
    for (const auto& guid : pendingGuids) {
        const auto& record = m_postMatchRecordsByGuid.at(guid);
        if (record.endedAtUnixMs > receivedAtMs) break;
        if (eligible > 0 && known(record) && record.preMatchMatchesPlayed < publicationBaseline) {
            const auto& prior = m_postMatchRecordsByGuid.at(pendingGuids[eligible - 1]);
            if (record.preReceivedAtMs > prior.endedAtUnixMs) break;
        }
        if (known(record) && (record.counterScope != replyScope ||
                              record.preMatchMatchesPlayed > publicationBaseline + static_cast<int64_t>(eligible))) break;
        ++eligible;
    }
    const auto advanced = static_cast<int64_t>(fetchedMatches) - publicationBaseline;
    if (advanced < 0 || advanced > static_cast<int64_t>(eligible)) {
        closePrefix(eligible);
        m_trackerPublicationBaselineByPlaylist.erase(pendingKey);
        if (pendingGuids.empty()) m_pendingPostMatchesByPlaylist.erase(pendingIt);
        return result;
    }
    const size_t coveredCount = static_cast<size_t>(advanced);

    const auto& targetRecord = m_postMatchRecordsByGuid.at(pendingGuids[coveredCount - 1]);
    if ((ratingBaseline > 0 && fetchedMmr == ratingBaseline) ||
        (known(targetRecord) && targetRecord.preMatchMmrIsPlaylistSpecific &&
         targetRecord.counterScope == replyScope &&
         targetRecord.preMatchMatchesPlayed == fetchedMatches - 1 && fetchedMmr == targetRecord.preMatchMmr)) {
        return result;
    }

    std::vector<size_t> unknownResultIndexes;
    for (size_t index = 0; index < coveredCount; ++index) {
        auto recordIt = m_postMatchRecordsByGuid.find(pendingGuids[index]);
        if (recordIt == m_postMatchRecordsByGuid.end()) continue;
        auto& record = recordIt->second;
        if (!record.destroyedMatch || record.resultKnown) continue;
        if (record.explicitLocalForfeit) {
            record.won = false;
            record.resultKnown = true;
        } else {
            unknownResultIndexes.push_back(index);
        }
    }

    if (!unknownResultIndexes.empty() &&
        resolveDestroyedMatches &&
        ratingBaseline > 0 &&
        unknownResultIndexes.size() < 16) {
        std::vector<int> unanimousResults(unknownResultIndexes.size(), -1);
        size_t feasibleAssignments = 0;
        const size_t assignmentCount = size_t{1} << unknownResultIndexes.size();
        for (size_t assignment = 0; assignment < assignmentCount; ++assignment) {
            std::vector<bool> candidateResults;
            candidateResults.reserve(coveredCount);
            size_t unknownOffset = 0;
            for (size_t index = 0; index < coveredCount; ++index) {
                const auto recordIt = m_postMatchRecordsByGuid.find(pendingGuids[index]);
                if (recordIt == m_postMatchRecordsByGuid.end()) {
                    candidateResults.push_back(false);
                    continue;
                }
                if (recordIt->second.resultKnown) {
                    candidateResults.push_back(recordIt->second.won);
                } else {
                    candidateResults.push_back((assignment & (size_t{1} << unknownOffset)) != 0);
                    ++unknownOffset;
                }
            }
            if (MmrServiceDetail::BuildDirectionalMmrPath(ratingBaseline, fetchedMmr, candidateResults).size() != coveredCount) {
                continue;
            }

            ++feasibleAssignments;
            for (size_t offset = 0; offset < unknownResultIndexes.size(); ++offset) {
                const int candidate = (assignment & (size_t{1} << offset)) != 0 ? 1 : 0;
                if (unanimousResults[offset] == -1) {
                    unanimousResults[offset] = candidate;
                } else if (unanimousResults[offset] != candidate) {
                    unanimousResults[offset] = 2;
                }
            }
        }

        if (feasibleAssignments > 0) {
            for (size_t offset = 0; offset < unknownResultIndexes.size(); ++offset) {
                if (unanimousResults[offset] != 0 && unanimousResults[offset] != 1) {
                    continue;
                }
                auto recordIt = m_postMatchRecordsByGuid.find(pendingGuids[unknownResultIndexes[offset]]);
                if (recordIt != m_postMatchRecordsByGuid.end()) {
                    recordIt->second.won = (unanimousResults[offset] == 1);
                    recordIt->second.resultKnown = true;
                }
            }
        }
    }

    for (const size_t index : unknownResultIndexes) {
        auto recordIt = m_postMatchRecordsByGuid.find(pendingGuids[index]);
        if (recordIt == m_postMatchRecordsByGuid.end() || recordIt->second.resultKnown ||
            !resolveDestroyedMatches) {
            continue;
        }

        auto& record = recordIt->second;
        if (record.localPlayerDisappeared) {
            record.won = false;
            record.resultKnown = true;
            continue;
        }
        if ((record.localTeam != 0 && record.localTeam != 1) || record.score[0] == record.score[1]) {
            continue;
        }

        record.won = record.score[record.localTeam] > record.score[1 - record.localTeam];
        record.resultKnown = true;
    }

    const bool allCoveredResultsKnown = std::all_of(
        pendingGuids.begin(), pendingGuids.begin() + static_cast<std::ptrdiff_t>(coveredCount),
        [&](const std::string& guid) {
            const auto recordIt = m_postMatchRecordsByGuid.find(guid);
            return recordIt != m_postMatchRecordsByGuid.end() && recordIt->second.resultKnown;
        });
    if (!allCoveredResultsKnown) {
        return result;
    }

    const int pathBaselineMmr = ratingBaseline;

    std::vector<int> estimatedPath;
    estimatedPath.reserve(coveredCount);
    std::vector<bool> coveredResults;
    coveredResults.reserve(coveredCount);
    int lastEstimatedMmr = pathBaselineMmr;

    for (size_t index = 0; index < coveredCount; ++index) {
        const std::string& guid = pendingGuids[index];
        const auto recordIt = m_postMatchRecordsByGuid.find(guid);
        bool won = recordIt != m_postMatchRecordsByGuid.end() ? recordIt->second.won : (index == 0 ? req.won : true);
        coveredResults.push_back(won);

        const SessionMmrPoint* point = nullptr;
        if (points) {
            const auto pointIt = std::find_if(points->begin(), points->end(), [&](const SessionMmrPoint& candidate) {
                return candidate.matchGuid == guid;
            });
            if (pointIt != points->end()) point = &*pointIt;
        }
        if (point && point->mmr > 0 && point->valueEstimated) {
            estimatedPath.push_back(point->mmr);
            lastEstimatedMmr = point->mmr;
        } else {
            const int step = won ? 9 : -9;
            int synthesizedMmr = lastEstimatedMmr + step;
            if (synthesizedMmr <= 0) synthesizedMmr = (std::max)(1, lastEstimatedMmr);
            estimatedPath.push_back(synthesizedMmr);
            lastEstimatedMmr = synthesizedMmr;
        }
    }

    const std::vector<int> reconciledPath =
        MmrServiceDetail::ReconcileEstimatedPath(pathBaselineMmr, fetchedMmr, estimatedPath, coveredResults);
    const bool reconciledPathAvailable = reconciledPath.size() == coveredCount;
    int chainMmr = pathBaselineMmr;
    RatingSide previousSide = usesCarried ? carried->second.side : RatingSide{};
    if (!usesCarried && oldestRecord.attribution.pre.state == RatingSideState::Observed)
        previousSide = oldestRecord.attribution.pre;
    else if (!usesCarried && ratingBaseline > 0)
        previousSide = Observed(ratingBaseline, CounterEvidence(replyScope, publicationBaseline,
                                                                oldestRecord.preReceivedAtMs, oldestRecord.preReceivedAtMs));
    const auto segment = usesCarried ? carried->second.segment : *oldestRecord.attribution.segment;
    const auto firstOrdinal = usesCarried ? carried->second.ordinal + 1 : *oldestRecord.attribution.ordinal;
    result.publication.primaryId = req.primaryId;
    result.publication.playlist = req.playlist;
    result.publication.sessionGeneration = currentSessionGeneration;
    result.publication.fetchedMatches = fetchedMatches;

    int recapLatestMmr = 0;
    for (size_t index = 0; index < coveredCount; ++index) {
        const std::string guid = pendingGuids[index];
        auto rIt = m_postMatchRecordsByGuid.find(guid);
        if (rIt == m_postMatchRecordsByGuid.end()) continue;
        auto& record = rIt->second;
        const bool inSession = record.sessionGeneration == currentSessionGeneration;

        const int boundaryCount = publicationBaseline + static_cast<int>(index) + 1;
        std::optional<RatingEvidence> evidence;
        int resolvedMmr = 0;
        if (index + 1 == coveredCount) {
            evidence = CounterEvidence(replyScope, fetchedMatches, receivedAtMs, record.endedAtUnixMs);
            resolvedMmr = fetchedMmr;
        } else {
            const auto& next = m_postMatchRecordsByGuid.at(pendingGuids[index + 1]);
            if (!record.destroyedMatch && known(next) && next.counterScope == replyScope &&
                next.preMatchMmrIsPlaylistSpecific && next.preMatchMmr > 0 &&
                next.preMatchMmr != previousSide.mmr.value_or(ratingBaseline) &&
                next.preMatchMatchesPlayed == boundaryCount && next.preReceivedAtMs >= record.endedAtUnixMs) {
                evidence = CounterEvidence(replyScope, boundaryCount, next.preReceivedAtMs, record.endedAtUnixMs);
                resolvedMmr = next.preMatchMmr;
            }
        }
        const bool valueEstimated = !evidence;
        if (valueEstimated && reconciledPathAvailable) {
            resolvedMmr = reconciledPath[index];
        } else if (valueEstimated && inSession && points) {
            const auto pointIt = std::find_if(points->begin(), points->end(), [&](const SessionMmrPoint& point) {
                return point.matchGuid == guid;
            });
            resolvedMmr = pointIt != points->end() && pointIt->mmr > 0
                              ? pointIt->mmr
                              : EstimatePostMatchMmr(chainMmr, record.won, historyY);
        } else if (valueEstimated) {
            resolvedMmr = EstimatePostMatchMmr(chainMmr, record.won, historyY);
        }
        if (resolvedMmr <= 0) resolvedMmr = (std::max)(1, chainMmr);

        if (!inSession) {
            recapLatestMmr = resolvedMmr;
        }

        const int matchesPlayed = valueEstimated ? -1 : boundaryCount;
        const int sessionStartMmr = previousSide.state == RatingSideState::Observed
                                        ? previousSide.mmr.value_or(0)
                                        : 0;

        MmrPublisher::ReconciledMatchUpdate update;
        update.matchGuid = guid;
        update.mmr = resolvedMmr;
        update.matchesPlayed = matchesPlayed;
        update.sessionStartMmr = sessionStartMmr;
        update.won = record.won;
        update.valueEstimated = valueEstimated;
        update.inSession = inSession;
        update.sessionGeneration = record.sessionGeneration;
        auto& facts = record.attribution;
        facts.segment = segment;
        facts.ordinal = firstOrdinal + static_cast<int64_t>(index);
        facts.coverage = RatingCoverage::Covered;
        facts.pre = previousSide;
        facts.post = evidence ? Observed(resolvedMmr, std::move(*evidence)) : Estimated(resolvedMmr);
        if (index != 0 || usesCarried) facts.counterOriginJson.reset();
        facts.pendingOutcomeJson.reset();
        previousSide = facts.post;
        const bool confirm = record.destroyedMatch && !record.databaseMatchFinalized;
        if (record.capture) result.span.push_back(WriteFor(record, confirm ? std::optional{record.won} : std::nullopt));
        update.attribution = facts;
        result.publication.updates.push_back(std::move(update));

        if (confirm) result.confirmations.push_back({guid, record.won});

        if (guid == req.matchGuid) {
            result.requestConfirmed = true;
        }
        m_completedPostMatchGuids.insert(guid);
        chainMmr = resolvedMmr;
    }

    const bool stillPendingEndedSession = std::any_of(
        pendingGuids.begin() + static_cast<std::ptrdiff_t>(coveredCount),
        pendingGuids.end(),
        [&](const std::string& g) {
            const auto recordIt = m_postMatchRecordsByGuid.find(g);
            return recordIt != m_postMatchRecordsByGuid.end() &&
                   recordIt->second.sessionGeneration != currentSessionGeneration;
        });

    if (recapLatestMmr > 0 && !stillPendingEndedSession && coveredCount == pendingGuids.size() &&
        !result.publication.updates.empty() && !result.publication.updates.back().inSession &&
        oldestRecord.sessionGeneration != (std::numeric_limits<uint64_t>::max)()) {
        result.publication.currentSessionSeedMmr = recapLatestMmr;
    }

    const bool allPendingCovered = coveredCount >= pendingGuids.size();
    result.allPendingCovered = allPendingCovered;

    m_trackerPublicationBaselineByPlaylist.insert_or_assign(pendingKey, PublicationBoundary{
                                                                            fetchedMatches, fetchedMmr, replyScope, previousSide, segment, firstOrdinal + static_cast<int64_t>(coveredCount) - 1});
    for (size_t index = coveredCount; index < pendingGuids.size(); ++index) {
        result.publication.pendingSessionGenerations.insert(
            m_postMatchRecordsByGuid.at(pendingGuids[index]).sessionGeneration);
    }
    if (!allPendingCovered) {
        auto& next = m_postMatchRecordsByGuid.at(pendingGuids[coveredCount]);
        if (known(next) && next.counterScope == replyScope && next.preMatchMatchesPlayed <= fetchedMatches &&
            next.preReceivedAtMs <= receivedAtMs && next.endedAtUnixMs >= *previousSide.evidence->effectiveToMs) {
            next.preMatchMmr = fetchedMmr;
            next.preMatchMmrIsPlaylistSpecific = true;
            next.preMatchMatchesPlayed = fetchedMatches;
            next.preReceivedAtMs = *previousSide.evidence->effectiveToMs;
            next.attribution.pre = previousSide;
            next.attribution.segment = segment;
            next.attribution.ordinal = firstOrdinal + static_cast<int64_t>(coveredCount);
            next.attribution.counterOriginJson.reset();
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

    result.publication.shouldUpdatePreMatchSnapshots =
        (allPendingCovered && fetchedMatches >= 0 && inMatch && !matchFinalized && req.primaryId == myPrimaryId);
    if (result.publication.shouldUpdatePreMatchSnapshots) {
        result.publication.protectedSnapshotGuids = m_completedPostMatchGuids;
        for (const auto& [guid, record] : m_postMatchRecordsByGuid) {
            result.publication.protectedSnapshotGuids.insert(guid);
        }
    }
    result.applied = true;
    return result;
}

MmrReconciler::ProvisionalResult MmrReconciler::EnsureProvisionalPoint(const MMRRequest& req,
                                                                       int baselineMmr,
                                                                       int fetchedMmr,
                                                                       int,
                                                                       const std::vector<float>& historyY,
                                                                       int sessionInitialMmr) {
    ProvisionalResult result;
    if (req.matchGuid.empty() || req.playlist.empty()) return result;

    const auto recordIt = m_postMatchRecordsByGuid.find(req.matchGuid);
    if (recordIt == m_postMatchRecordsByGuid.end()) return result;
    auto& record = recordIt->second;

    if (record.graphPointAppended) return result;
    if (record.preMatchMmrIsPlaylistSpecific && record.preMatchMmr > 0) {
        baselineMmr = record.preMatchMmr;
    }
    const int sessionStartMmr =
        record.preMatchMmrIsPlaylistSpecific && record.preMatchMmr > 0 &&
                !record.followsPreviousSessionMatch
            ? record.preMatchMmr
            : 0;
    bool canApplyResultDirection =
        record.resultKnown && record.preMatchMmrIsPlaylistSpecific && baselineMmr > 0;
    if (!historyY.empty()) {
        const int historyMmr = static_cast<int>(std::lround(historyY.back()));
        if (historyMmr > 0) {
            baselineMmr = historyMmr;
            canApplyResultDirection = true;
        }
    }
    if (!canApplyResultDirection && sessionInitialMmr > 0) {
        baselineMmr = sessionInitialMmr;
        canApplyResultDirection = true;
    }
    if (!canApplyResultDirection && fetchedMmr > 0) baselineMmr = fetchedMmr;
    const int provisionalMmr = canApplyResultDirection
                                   ? EstimatePostMatchMmr(baselineMmr, record.won, historyY)
                                   : baselineMmr;
    if (provisionalMmr <= 0) return result;

    record.graphPointAppended = true;

    result.publication.primaryId = req.primaryId;
    result.publication.playlist = req.playlist;
    result.publication.matchGuid = req.matchGuid;
    result.publication.sessionGeneration = record.sessionGeneration;
    result.publication.provisionalMmr = provisionalMmr;
    result.publication.sessionStartMmr = sessionStartMmr;
    result.publication.matchesPlayed = record.preMatchMatchesPlayed;
    result.publication.won = record.won;

    if (!record.destroyedMatch || record.databaseMatchFinalized) {
        record.attribution.post = Estimated(provisionalMmr);
        if (record.capture) result.pendingWrite = WriteFor(record);
    }
    result.applied = true;
    return result;
}
