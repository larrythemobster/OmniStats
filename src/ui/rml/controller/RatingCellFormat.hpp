#pragma once

#include <optional>
#include <string>

#include "core/state/SessionTypes.hpp"
#include "utils/DisplayText.hpp"

namespace RmlUiDetail {
    inline constexpr char kLegacyRatingTooltip[] = "Recorded by older versions";

    enum class RatingCellStyle { History,
                                 Recent,
                                 Graph };

    struct RatingCell {
        std::string text;
        bool legacy = false;
    };

    inline RatingCell FormatRatingCell(RatingCellStyle style, std::optional<int> rating, HistoryRatingStatus status,
                                       std::optional<int> delta = {}, HistoryRatingStatus deltaStatus = HistoryRatingStatus::Unknown,
                                       bool pending = false) {
        if (pending) return {DisplayText::kNoValue};

        const bool postEstimated = rating && status == HistoryRatingStatus::Estimated;
        const bool standaloneDelta = style == RatingCellStyle::History && !rating;
        RatingCell cell;
        cell.legacy = rating && status == HistoryRatingStatus::Legacy;
        if (!standaloneDelta || !delta) {
            if (rating) {
                if (postEstimated) cell.text = '~';
                cell.text += std::to_string(*rating);
            } else {
                cell.text = DisplayText::kNoValue;
            }
            if (style == RatingCellStyle::Graph) cell.text += " MMR";
        }
        if (delta) {
            if (!standaloneDelta) cell.text += " (";
            if (deltaStatus == HistoryRatingStatus::Estimated && !(style == RatingCellStyle::Recent && postEstimated))
                cell.text += '~';
            if (*delta > 0 || (*delta == 0 && style != RatingCellStyle::History)) cell.text += '+';
            cell.text += std::to_string(*delta);
            if (!standaloneDelta) cell.text += ')';
        }
        return cell;
    }
}
