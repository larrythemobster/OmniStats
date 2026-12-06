#include "core/state/SessionRating.hpp"

#include "core/game/PlaylistMetadata.hpp"

namespace SessionRating {
    namespace {
        using namespace database::repository;

        bool IsBoundary(const RatingSide& side) {
            return side.state == RatingSideState::Observed && side.mmr && side.evidence && side.evidence->count;
        }

        bool SameScope(const RatingEvidence& a, const RatingEvidence& b) {
            return a.source == b.source && a.scope == b.scope;
        }

        bool SameBoundary(const RatingSide& a, const RatingSide& b) {
            return a.mmr == b.mmr && a.evidence->count == b.evidence->count && SameScope(*a.evidence, *b.evidence);
        }

        struct Run {
            Change change;
            const MatchRatingAttribution* previous = nullptr;
            const RatingSide* opening = nullptr;
            int length = 0;

            void Add(const Member& member) {
                ++change.expected;
                if (member.outcomePending || !member.attribution || member.attribution->ratingKey != member.key ||
                    member.attribution->coverage != RatingCoverage::Covered || !member.attribution->ordinal ||
                    !member.attribution->segment) {
                    previous = nullptr;
                    opening = nullptr;
                    length = 0;
                    return;
                }
                const auto& row = *member.attribution;
                const bool contiguous = previous && previous->segment == row.segment &&
                                        *row.ordinal - *previous->ordinal == 1 &&
                                        (!IsBoundary(previous->post) || !IsBoundary(row.pre) ||
                                         SameBoundary(previous->post, row.pre));
                if (!contiguous) {
                    opening = nullptr;
                    length = 0;
                }
                if (!opening && IsBoundary(row.pre)) {
                    opening = &row.pre;
                    length = 0;
                }
                ++length;
                if (IsBoundary(row.post)) {
                    if (opening && SameScope(*opening->evidence, *row.post.evidence) &&
                        *row.post.evidence->count - *opening->evidence->count == length) {
                        change.verified += length;
                        change.value = change.value.value_or(0) + *row.post.mmr - *opening->mmr;
                    }
                    opening = &row.post;
                    length = 0;
                }
                previous = &row;
            }
        };

        void SetStatus(Change& change, bool ended) {
            if (change.expected == 0)
                change.status = Status::NoRatedMatches;
            else if (change.verified == change.expected)
                change.status = Status::Complete;
            else if (change.verified && !ended)
                change.status = Status::Partial;
            else {
                change.status = Status::Unknown;
                change.value.reset();
            }
        }
    }

    Totals Fold(std::span<const Member> members, std::string_view account, bool ended) {
        std::map<std::string, Run> runs;
        for (const auto& member : members) {
            if (member.account == account && !member.key.empty()) runs[member.key].Add(member);
        }
        Totals totals;
        for (auto& [key, run] : runs) {
            auto& change = run.change;
            if (PlaylistMetadata::IsRankedMode(key)) {
                totals.ranked.expected += change.expected;
                totals.ranked.verified += change.verified;
                if (change.value) totals.ranked.value = totals.ranked.value.value_or(0) + *change.value;
            }
            SetStatus(change, false);
            totals.byKey.emplace(key, change);
        }
        SetStatus(totals.ranked, ended);
        return totals;
    }
}
