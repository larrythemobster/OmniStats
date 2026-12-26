#include "pro/ProEngine.hpp"

namespace ProEngine {
    bool Available() {
        return false;
    }
    CoachReport BuildCoachReport(const EntitlementSnapshot&, const CoachInput&) {
        return {};
    }
    CoachReport BuildFreeCoachReport(const EntitlementSnapshot&, const CoachInput&) {
        return {};
    }
    ProTrendsReport BuildTrends(const EntitlementSnapshot&, const TrendsInput&) {
        return {};
    }
    DuoReport BuildDuo(const EntitlementSnapshot&, const DuoInput&) {
        return {};
    }
    WrappedFull BuildWrappedFull(const EntitlementSnapshot&, const WrappedInput&) {
        return {};
    }
    ChallengePlan PlanChallenge(const EntitlementSnapshot&, const ChallengeInput&) {
        return {};
    }
    std::optional<ProProgress::ChallengeMatch> ScoreChallengeMatch(const ProProgress::Challenge&, const Match&, const std::string&, int64_t) {
        return std::nullopt;
    }
    ChallengeProgress EvaluateChallenge(const ProProgress::Challenge&, const std::vector<ProProgress::ChallengeMatch>&) {
        return {};
    }
    std::optional<ChallengeMetric> FindChallengeMetric(std::string_view) {
        return std::nullopt;
    }
    RoadmapReport BuildRoadmap(const EntitlementSnapshot&, const RoadmapInput&) {
        return {};
    }
    void CompareRoadmap(const EntitlementSnapshot&, RoadmapReport& report, const RankBenchmark&) {
        report = {};
    }
    FieldMapsReport BuildFieldMaps(const EntitlementSnapshot&, const FieldMapsInput&) {
        return {};
    }
    ReplayHabitsReport BuildReplayHabits(const EntitlementSnapshot&, const FieldMapsInput&) {
        return {};
    }
    MatchReview BuildMatchReview(const EntitlementSnapshot&, const ReviewInput&) {
        return {};
    }
}
