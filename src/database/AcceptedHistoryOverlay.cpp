#include "AcceptedHistoryOverlay.hpp"
#include "database/repository/HistoryRepository.hpp"
#include "core/game/PlaylistMetadata.hpp"
#include <algorithm>
#include <iterator>
#include <utility>

namespace database {
    namespace {
        bool RatingFactPublished(const repository::MatchRatingAttribution& actual, const repository::MatchRatingAttribution& accepted) {
            if (actual.ratingKey != accepted.ratingKey) return false;
            if (actual.coverage == repository::RatingCoverage::Covered && accepted.coverage == repository::RatingCoverage::Open &&
                accepted.post.state != repository::RatingSideState::Observed) return true;
            if (actual.coverage == repository::RatingCoverage::Covered && actual.coverage == accepted.coverage &&
                actual.segment == accepted.segment && actual.ordinal == accepted.ordinal &&
                ((actual.post.state == repository::RatingSideState::Observed && accepted.post.state == repository::RatingSideState::Estimated) ||
                 (actual.pre.state == repository::RatingSideState::Observed && accepted.pre.state == repository::RatingSideState::Estimated)))
                return true;
            const auto actualDelta = repository::MatchRatingDelta(actual);
            const auto acceptedDelta = repository::MatchRatingDelta(accepted);
            return actual.segment == accepted.segment && actual.ordinal == accepted.ordinal && actual.coverage == accepted.coverage &&
                   actual.post == accepted.post && actualDelta.has_value() == acceptedDelta.has_value() &&
                   (!actualDelta || (actualDelta->value == acceptedDelta->value && actualDelta->estimated == acceptedDelta->estimated));
        }
    }

    void AcceptedHistoryOverlay::Accept(const HistoryOverlayInput& input) {
        std::lock_guard lock(m_historyOverlayMutex);
        const auto publish = [&](std::vector<HistoryFact>& facts, size_t cap) {
            bool changed = false;
            const auto factFor = [&](std::string_view account, std::string_view guid) -> HistoryFact& {
                auto it = std::find_if(facts.begin(), facts.end(), [&](const auto& fact) {
                    return fact.account == account && fact.guid == guid;
                });
                if (it == facts.end()) {
                    facts.push_back({.account = std::string(account), .guid = std::string(guid)});
                    it = std::prev(facts.end());
                }
                changed = true;
                return *it;
            };
            const auto capture = [&](const HistoryOverlayInput::Capture& match) {
                if (match.matchGuid.empty() || match.myPrimaryId.empty()) return;
                auto& fact = factFor(match.myPrimaryId, match.matchGuid);
                fact.endedAtUnixMs = match.endedAtUnixMs;
                fact.key = PlaylistMetadata::MmrKey(match.playlistId);
                if (!match.validResult) {
                    fact.voided = true;
                    return;
                }
                SessionMatchSummary summary;
                summary.account = match.myPrimaryId;
                summary.matchGuid = match.matchGuid;
                const auto* playlist = PlaylistMetadata::Find(match.playlistId);
                summary.ranked = playlist && (playlist->playlistClass == PlaylistMetadata::PlaylistClass::Ranked ||
                                              playlist->playlistClass == PlaylistMetadata::PlaylistClass::Tournament);
                summary.mode = playlist ? (playlist->playlistClass == PlaylistMetadata::PlaylistClass::Casual ? "Casual" : playlist->displayName)
                                        : "Unknown Playlist (" + std::to_string(match.playlistId) + ")";
                summary.ourScore = match.score[match.myTeam == 1 ? 1 : 0];
                summary.theirScore = match.score[match.myTeam == 1 ? 0 : 1];
                summary.endedAtUnixMs = match.endedAtUnixMs;
                summary.endedAtUnix = match.endedAtUnixMs / 1000;
                summary.pendingTrackerConfirmation = match.resultPending;
                summary.win = !match.resultPending && match.myTeam == match.winnerTeam;
                fact.capture = std::move(summary);
                if (!match.resultPending) fact.win = fact.capture->win;
                if (match.localRating) fact.rating = match.localRating;
                fact.voided = false;
            };
            for (const auto& match : input.captures)
                capture(match);
            if (input.voided) {
                const auto& resolved = *input.voided;
                if (!resolved.account.empty() && !resolved.matchGuid.empty()) {
                    auto& fact = factFor(resolved.account, resolved.matchGuid);
                    fact.voided = true;
                    fact.endedAtUnixMs = resolved.endedAtUnixMs;
                }
            }
            for (const auto& write : input.ratings) {
                if (write.account.empty() || write.matchGuid.empty()) continue;
                auto& fact = factFor(write.account, write.matchGuid);
                fact.rating = write.attribution;
                fact.key = write.attribution.ratingKey;
                if (write.endedAtUnixMs > 0) fact.endedAtUnixMs = write.endedAtUnixMs;
                if (write.confirmedWin)
                    fact.win = write.confirmedWin;
                else if (write.outcome)
                    fact.win = write.outcome;
            }
            if (facts.size() > cap) {
                std::stable_sort(facts.begin(), facts.end(), [](const auto& a, const auto& b) {
                    return a.endedAtUnixMs < b.endedAtUnixMs;
                });
                facts.erase(facts.begin(), facts.end() - static_cast<std::ptrdiff_t>(cap));
            }
            return changed;
        };
        if (publish(m_recentFacts, kPreviousGamesMaxLimit)) ++m_recentFactRevision;
        if (publish(m_lifetimeFacts, kVisibleLifetimeGraphMatches)) ++m_lifetimeFactRevision;
    }

    database::ReadSnapshot<std::vector<SessionMatchSummary>> AcceptedHistoryOverlay::Recent(RecentMatchesKey::View key, const ReadSnapshot<std::vector<SessionMatchSummary>>& saved) {
        std::lock_guard lock(m_historyOverlayMutex);
        if (!m_recentProjectionKey || m_recentProjectionKey->account != key.account) {
            std::erase_if(m_recentFacts, [&](const auto& fact) { return fact.account != key.account; });
            ++m_recentFactRevision;
        }
        if (m_recentProjectionKey && *m_recentProjectionKey == key && m_recentProjectedFactRevision == m_recentFactRevision &&
            m_recentSavedRevision == saved.revision) return m_recentProjection;
        m_recentProjectionKey.emplace(key);
        m_recentSavedRevision = saved.revision;
        auto rows = saved.value ? *saved.value : std::vector<SessionMatchSummary>{};
        const auto applyFact = [](SessionMatchSummary& row, const HistoryFact& fact) {
            if (fact.win) {
                row.win = *fact.win;
                row.pendingTrackerConfirmation = false;
            }
            if (row.pendingTrackerConfirmation) {
                row.win = false;
                row.mmr = 0;
                row.mmrStatus = HistoryRatingStatus::Unknown;
                row.mmrEstimated = false;
                row.mmrDelta.reset();
                row.mmrDeltaStatus = HistoryRatingStatus::Unknown;
            } else if (fact.rating) {
                repository::HistoryRepository::ProjectRecentRating(row, *fact.rating);
            } else if (row.nativeRating) {
                repository::HistoryRepository::ProjectRecentRating(row, *row.nativeRating);
            }
        };
        const auto matchesFact = [&](const SessionMatchSummary& row, const HistoryFact& fact) {
            if (fact.voided) return false;
            if (fact.win && (row.pendingTrackerConfirmation || row.win != *fact.win)) return false;
            if (fact.capture && !fact.capture->pendingTrackerConfirmation &&
                (row.pendingTrackerConfirmation || row.ourScore != fact.capture->ourScore || row.theirScore != fact.capture->theirScore))
                return false;
            if (!fact.rating || (row.pendingTrackerConfirmation && !fact.win)) return true;
            if (!row.nativeRating) return false;
            return RatingFactPublished(*row.nativeRating, *fact.rating);
        };
        for (auto it = m_recentFacts.begin(); it != m_recentFacts.end();) {
            const auto& fact = *it;
            if (fact.account != key.account) {
                ++it;
                continue;
            }
            auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& candidate) {
                return !candidate.matchGuid.empty() && candidate.matchGuid == fact.guid;
            });
            if (row != rows.end() && matchesFact(*row, fact)) {
                it = m_recentFacts.erase(it);
                continue;
            }
            if (fact.voided) {
                if (row != rows.end()) rows.erase(row);
            } else if (row != rows.end()) {
                if (fact.capture) {
                    const auto id = row->matchId;
                    auto native = std::move(row->nativeRating);
                    *row = *fact.capture;
                    row->matchId = id;
                    row->nativeRating = std::move(native);
                }
                applyFact(*row, fact);
            } else if (fact.capture) {
                auto summary = *fact.capture;
                applyFact(summary, fact);
                rows.insert(rows.begin(), std::move(summary));
            }
            ++it;
        }
        std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.endedAtUnixMs != b.endedAtUnixMs) return a.endedAtUnixMs > b.endedAtUnixMs;
            if (a.matchId == 0 || b.matchId == 0) return a.matchId == 0 && b.matchId != 0;
            return a.matchId > b.matchId;
        });
        if (rows.size() > static_cast<size_t>(key.limit)) rows.resize(key.limit);
        m_recentProjectedFactRevision = m_recentFactRevision;
        m_recentProjection.state = saved.state;
        ++m_recentProjection.revision;
        m_recentProjection.value = saved.value || !rows.empty() ? std::make_shared<const std::vector<SessionMatchSummary>>(std::move(rows)) : nullptr;
        return m_recentProjection;
    }

    database::ReadSnapshot<LifetimeMmrSeries> AcceptedHistoryOverlay::Lifetime(LifetimeMmrKey::View key, const ReadSnapshot<LifetimeMmrSeries>& saved) {
        std::lock_guard lock(m_historyOverlayMutex);
        if (!m_lifetimeProjectionKey || m_lifetimeProjectionKey->account != key.account) {
            std::erase_if(m_lifetimeFacts, [&](const auto& fact) { return fact.account != key.account; });
            ++m_lifetimeFactRevision;
        }
        if (m_lifetimeProjectionKey && *m_lifetimeProjectionKey == key && m_lifetimeProjectedFactRevision == m_lifetimeFactRevision &&
            m_lifetimeSavedRevision == saved.revision) return m_lifetimeProjection;
        m_lifetimeProjectionKey.emplace(key);
        m_lifetimeSavedRevision = saved.revision;
        m_lifetimeProjectedFactRevision = m_lifetimeFactRevision;
        m_lifetimeProjection.state = saved.state;
        ++m_lifetimeProjection.revision;
        if (std::none_of(m_lifetimeFacts.begin(), m_lifetimeFacts.end(), [&](const auto& fact) { return fact.account == key.account; })) {
            m_lifetimeProjection.value = saved.value;
            return m_lifetimeProjection;
        }

        auto records = saved.value ? saved.value->records : std::vector<LifetimeMmrRecord>{};
        bool overlaid = false;
        for (auto it = m_lifetimeFacts.begin(); it != m_lifetimeFacts.end();) {
            const auto& fact = *it;
            if (fact.account != key.account) {
                ++it;
                continue;
            }
            auto record = std::find_if(records.begin(), records.end(), [&](const auto& candidate) {
                return !candidate.guid.empty() && candidate.guid == fact.guid;
            });
            const auto published = [&](const LifetimeMmrRecord& row) {
                if (fact.voided || (fact.win && row.pending)) return false;
                if (row.pending) return !fact.win && (!fact.capture || fact.capture->pendingTrackerConfirmation);
                if (!fact.rating) return true;
                if (!row.rating) return false;
                return RatingFactPublished(*row.rating, *fact.rating);
            };
            if (record != records.end() && published(*record)) {
                it = m_lifetimeFacts.erase(it);
                continue;
            }
            if (fact.voided) {
                if (record != records.end()) {
                    records.erase(record);
                    overlaid = true;
                }
            } else {
                if (record == records.end() && (fact.capture || (fact.rating && fact.endedAtUnixMs > 0))) {
                    records.push_back({.guid = fact.guid, .key = fact.key, .endedAtUnixMs = fact.endedAtUnixMs, .pending = !fact.win});
                    record = std::prev(records.end());
                }
                if (record != records.end()) {
                    if (fact.win) record->pending = false;
                    if (fact.rating) repository::HistoryRepository::ProjectLifetimeRating(*record, *fact.rating);
                    overlaid = true;
                }
            }
            ++it;
        }
        if (!overlaid) {
            m_lifetimeProjection.value = saved.value;
            return m_lifetimeProjection;
        }
        std::stable_sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
            if (a.endedAtUnixMs != b.endedAtUnixMs) return a.endedAtUnixMs < b.endedAtUnixMs;
            if (a.matchId == 0 || b.matchId == 0) return a.matchId != 0 && b.matchId == 0;
            return a.matchId < b.matchId;
        });
        m_lifetimeProjection.value = std::make_shared<const LifetimeMmrSeries>(
            repository::HistoryRepository::ProjectLifetimeHistory(std::move(records), key.playlist));
        return m_lifetimeProjection;
    }

    void AcceptedHistoryOverlay::Clear() {
        std::lock_guard lock(m_historyOverlayMutex);
        m_recentFacts.clear();
        m_lifetimeFacts.clear();
        ++m_recentFactRevision;
        ++m_lifetimeFactRevision;
    }
}
