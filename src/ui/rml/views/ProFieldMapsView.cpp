#include "ui/rml/views/ProFieldMapsView.hpp"
#include "utils/DisplayText.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace {
    std::string Games(int games) {
        return std::format("{} game{}", games, games == 1 ? "" : "s");
    }

    std::string Percent(float fraction) {
        return std::format("{:.1f}%", 100 * fraction);
    }

    ProTimeTable PositionTable(const char* title, const std::optional<ProEngine::TimeShares>& wins,
                               const std::optional<ProEngine::TimeShares>& losses, const std::array<const char*, 3>& labels) {
        ProTimeTable table{title, std::format("Wins · {}", wins ? wins->games : 0), std::format("Losses · {}", losses ? losses->games : 0)};
        table.rows.reserve(labels.size());
        for (size_t i = 0; i < labels.size(); ++i) {
            if (labels[i]) table.rows.push_back({labels[i], wins ? Percent(wins->shares[i]) : DisplayText::kNoValue, losses ? Percent(losses->shares[i]) : DisplayText::kNoValue});
        }
        return table;
    }

    ProFieldColumn Column(const ProEngine::FieldSplit& split, bool won, float topShare, float topRate) {
        ProFieldColumn column;
        column.won = won;
        column.title = std::format("{} · {}", won ? "Wins" : "Losses", split.matches);
        column.possession = split.teamPossession ? Percent(*split.teamPossession) + " · " + Games(split.possessionGames) : "Not recorded";
        if (split.touches) {
            const auto& map = *split.touches;
            column.touchSample = std::format("{} touch{} · {}", map.touches, map.touches == 1 ? "" : "es", Games(map.games));
            column.own = Percent(map.ownHalf);
            column.middle = Percent(std::max(0.0f, 1 - map.ownHalf - map.attackingHalf));
            column.attack = Percent(map.attackingHalf);
            column.cells.reserve(map.shares.size());
            for (size_t i = 0; i < map.shares.size(); ++i) {
                const float share = map.shares[i];
                const auto opacity = std::lround(220 * share / topShare);
                column.cells.push_back({Percent(static_cast<float>(i % 3) / 3), Percent(static_cast<float>(i / 3) / 3),
                                        std::format("#176ca4{:02x}", opacity), Percent(share)});
            }
        }
        if (split.padGames) {
            column.padSample = std::format("{} of {} with pad data", split.padGames, split.matches);
            if (split.padGamesWithTotals == split.padGames) {
                column.padSample += std::format(" · {} pickups, {} mapped, {} unmapped, {} inferred",
                                                split.mappedPickups + split.unmappedPickups, split.mappedPickups, split.unmappedPickups, split.inferredPickups);
            } else {
                column.padSample += std::format(" · {} mapped. Totals incomplete: {} known unmapped, {} known inferred.",
                                                split.mappedPickups, split.unmappedPickups, split.inferredPickups);
            }
            column.pads.reserve(split.pads.size());
            for (const auto& pad : split.pads) {
                const auto& p = pad.position;
                const float left = std::clamp((p.x + 4096) / 8192, 0.02f, 0.98f);
                const float top = std::clamp((5120 - p.y) / 10240, 0.02f, 0.98f);
                const int level = pad.pickupsPerGame == 0 ? 0 : static_cast<int>(std::ceil(pad.pickupsPerGame / topRate * 3));
                column.pads.push_back({Percent(left), Percent(top), std::format("boost-pad {} use-{}", p.big ? "big" : "small", level),
                                       std::format("tooltip-bubble pitch-tooltip{}{}", left >= 0.5f ? " align-right" : "", top < 0.45f ? " below" : ""),
                                       std::format("{:.2f} pickups/game", pad.pickupsPerGame),
                                       std::format("{} pad · {}", p.big ? "Big" : "Small", Games(pad.games))});
            }
        }
        return column;
    }
}

void ProFieldMapsView::Bind(Rml::DataModelConstructor& c) {
    if (auto cell = c.RegisterStruct<ProFieldCell>()) {
        cell.RegisterMember("left", &ProFieldCell::left);
        cell.RegisterMember("top", &ProFieldCell::top);
        cell.RegisterMember("color", &ProFieldCell::color);
        cell.RegisterMember("share", &ProFieldCell::share);
    }
    c.RegisterArray<std::vector<ProFieldCell>>();
    if (auto pad = c.RegisterStruct<ProFieldPad>()) {
        pad.RegisterMember("left", &ProFieldPad::left);
        pad.RegisterMember("top", &ProFieldPad::top);
        pad.RegisterMember("style", &ProFieldPad::style);
        pad.RegisterMember("tooltip", &ProFieldPad::tooltip);
        pad.RegisterMember("rate", &ProFieldPad::rate);
        pad.RegisterMember("sample", &ProFieldPad::sample);
    }
    c.RegisterArray<std::vector<ProFieldPad>>();
    if (auto column = c.RegisterStruct<ProFieldColumn>()) {
        column.RegisterMember("title", &ProFieldColumn::title);
        column.RegisterMember("won", &ProFieldColumn::won);
        column.RegisterMember("touch_sample", &ProFieldColumn::touchSample);
        column.RegisterMember("pad_sample", &ProFieldColumn::padSample);
        column.RegisterMember("own", &ProFieldColumn::own);
        column.RegisterMember("middle", &ProFieldColumn::middle);
        column.RegisterMember("attack", &ProFieldColumn::attack);
        column.RegisterMember("possession", &ProFieldColumn::possession);
        column.RegisterMember("cells", &ProFieldColumn::cells);
        column.RegisterMember("pads", &ProFieldColumn::pads);
    }
    c.RegisterArray<std::vector<ProFieldColumn>>();
    if (auto row = c.RegisterStruct<ProTimeRow>()) {
        row.RegisterMember("label", &ProTimeRow::label);
        row.RegisterMember("wins", &ProTimeRow::wins);
        row.RegisterMember("losses", &ProTimeRow::losses);
    }
    c.RegisterArray<std::vector<ProTimeRow>>();
    if (auto table = c.RegisterStruct<ProTimeTable>()) {
        table.RegisterMember("title", &ProTimeTable::title);
        table.RegisterMember("wins", &ProTimeTable::wins);
        table.RegisterMember("losses", &ProTimeTable::losses);
        table.RegisterMember("rows", &ProTimeTable::rows);
    }
    c.RegisterArray<std::vector<ProTimeTable>>();
    c.Bind("field_positioning", &m_positioning);
    c.Bind("field_positioning_takeaway", &m_positioningTakeaway);
    c.Bind("field_playlist", &m_playlist);
    c.Bind("field_days", &m_days);
    c.Bind("field_takeaway", &m_takeaway);
    c.Bind("field_columns", &m_columns);
}

void ProFieldMapsView::Reset(bool preview) {
    m_playlist = 11;
    m_days = 30;
    SetReport(preview ? ProEngine::Samples::FieldMaps() : ProEngine::FieldMapsReport{});
}

bool ProFieldMapsView::Select(int playlist, int days) {
    if ((playlist != 10 && playlist != 11 && playlist != 13) || (days != 30 && days != 90)) return false;
    if (m_playlist == playlist && m_days == days) return false;
    m_playlist = playlist;
    m_days = days;
    if (m_handle) {
        m_handle->DirtyVariable("field_playlist");
        m_handle->DirtyVariable("field_days");
    }
    return true;
}

void ProFieldMapsView::SetReport(const ProEngine::FieldMapsReport& report) {
    m_takeaway = report.takeaway;
    m_positioningTakeaway = report.positioningTakeaway;
    m_positioning.clear();
    m_columns.clear();
    if (!report.locked && (report.wins.matches || report.losses.matches)) {
        float topShare = 0, topRate = 0;
        for (const auto* split : {&report.wins, &report.losses}) {
            if (split->touches) topShare = std::max(topShare, std::ranges::max(split->touches->shares));
            for (const auto& pad : split->pads)
                topRate = std::max(topRate, pad.pickupsPerGame);
        }
        m_columns.reserve(2);
        m_columns.push_back(Column(report.wins, true, topShare, topRate));
        m_columns.push_back(Column(report.losses, false, topShare, topRate));
        if (report.wins.thirds || report.losses.thirds) {
            m_positioning.reserve(2);
            m_positioning.push_back(PositionTable("Time by third", report.wins.thirds, report.losses.thirds, {"Defensive", "Neutral", "Offensive"}));
            if (report.wins.roles || report.losses.roles)
                m_positioning.push_back(PositionTable("Rotation", report.wins.roles, report.losses.roles,
                                                      {"First man", "Second man", m_playlist == 13 ? "Third man" : nullptr}));
        }
    }
    if (m_handle) {
        m_handle->DirtyVariable("field_takeaway");
        m_handle->DirtyVariable("field_positioning");
        m_handle->DirtyVariable("field_positioning_takeaway");
        m_handle->DirtyVariable("field_columns");
    }
}
