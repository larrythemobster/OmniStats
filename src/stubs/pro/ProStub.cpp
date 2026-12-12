#include "pro/ProEngine.hpp"

namespace ProEngine {
    bool Available() {
        return false;
    }
    CoachReport BuildCoachReport(const EntitlementSnapshot&, const CoachInput&) {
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
}
