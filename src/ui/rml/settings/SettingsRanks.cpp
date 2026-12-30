#include "ui/rml/RmlUiPch.hpp"
#include "utils/DisplayText.hpp"
#include "ui/rml/controller/RmlUiController.hpp"
#include "ui/rml/settings/SettingsPages.hpp"
#include <commdlg.h>

#include "core/config/AppVersion.hpp"
#include "utils/Storage.hpp"
#include "core/config/StatsApiConfig.hpp"
#include "database/DatabaseManager.hpp"
#include "network/ExternalUpdaterLauncher.hpp"
#include <string>
#include "network/omninet/OmniNet.hpp"
#include "ui/Formatting.hpp"
#include "ui/window/KeyNames.hpp"
#include "ui/rml/backend/RmlInputWin32.hpp"
#include "ui/rml/widgets/RmlMmrGraphLines.hpp"

#include "ui/rml/controller/RmlUiHelpers.hpp"

using namespace RmlUiDetail;

std::string SettingsPages::RenderRanks(const ConfigData& config, const RmlRenderSnapshot& snap) {
    std::ostringstream out;
    const auto ranks = MmrCategoryOptions(true, config.show_extra_playlists);
    out << SectionStart("Follow the current playlist")
        << "<div class='setting-help section-help'>Turn off automatic switching for a card to use a fixed playlist.</div>"
        << ToggleControl("show_extra_playlists", "Show extra playlists",
                         config.show_extra_playlists ? "Hoops, Rumble, Dropshot, Snow Day and Heatseeker."
                                                     : "Want Hoops or Rumble? Turn this on to include them, Dropshot, Snow Day and Heatseeker.",
                         config.show_extra_playlists);
    const auto follow = [&](const char* name, const char* key, bool automatic, const char* pickerKey,
                            const std::string& preference, MmrCategory fallback, const std::vector<SelectOption>* options) {
        std::string picker;
        std::string help;
        if (options) {
            const auto selected = StringToMmrCategory(preference);
            const auto visible = config.VisibleMmrCategory(selected, fallback);
            picker = SelectControl(pickerKey, *options, PlaylistMetadata::RatingModeFor(visible).key);
            if (visible != selected)
                help = MmrLabel(selected) + " is hidden. Show extra playlists to use it again.";
            else if (automatic)
                help = "A manual choice lasts until the next match.";
        }
        picker += ToggleSwitch(key, automatic);
        out << ActionRow(name, help, picker);
    };
    follow("Live roster", "auto_switch_mmr_category", config.auto_switch_mmr_category,
           "mmr_category", config.mmr_category, MmrCategory::Best, &ranks);
    follow("Rank progress", "rank_progress_follow_current_playlist", config.rank_progress_follow_current_playlist,
           "rank_progress_mmr_category", config.rank_progress_mmr_category, MmrCategory::TwoVTwo,
           config.rank_progress_follow_current_playlist ? nullptr : &ranks);
    const auto graphOptions = config.graph_follow_current_playlist ? std::vector<SelectOption>{} : MmrCategoryOptions(false, config.show_extra_playlists);
    follow("MMR graph", "graph_follow_current_playlist", config.graph_follow_current_playlist,
           "graph_mmr_category", config.graph_mmr_category, MmrCategory::TwoVTwo,
           config.graph_follow_current_playlist ? nullptr : &graphOptions);
    out << SectionEnd()
        << SectionStart("Display")
        << ToggleControl("graph_default_lifetime", "Show lifetime MMR by default", "Turn off for the session graph. Use the graph shortcut in Controls to switch temporarily.", config.graph_default_lifetime)
        << SectionEnd();

    out << SectionStart("Your ranks");
    const PlayerData* me = nullptr;
    const auto& effectiveId = snap.myPrimaryId.empty() ? config.last_primary_id : snap.myPrimaryId;
    if (!effectiveId.empty()) {
        if (auto it = snap.live->roster.find(effectiveId); it != snap.live->roster.end()) me = &it->second;
    }
    if (me && (!me->playlistTiers.empty() || !me->playlists.empty() || !me->playlistMatches.empty())) {
        out << "<div class='rank-table'><div class='rank-table-row header'><div>Playlist</div><div>Rank</div><div>MMR</div><div>Matches</div></div>";
        for (auto category : MmrCategories(false, config.show_extra_playlists)) {
            const std::string key = MmrCategoryToString(category);
            const auto tier = me->playlistTiers.find(key);
            int mmr = 0;
            if (auto it = me->playlists.find(key); it != me->playlists.end()) mmr = it->second;
            int matches = 0;
            if (auto it = me->playlistMatches.find(key); it != me->playlistMatches.end()) matches = it->second;
            out << "<div class='rank-table-row'><div>" << Escape(MmrLabel(category)) << "</div>";
            if (tier != me->playlistTiers.end() && !tier->second.empty()) {
                out << "<div style='color:" << CssColor(Format::RankColor(tier->second)) << "'>"
                    << Escape(Format::RankTier(tier->second, config.use_roman_numerals)) << "</div>";
            } else {
                out << "<div>" << DisplayText::kNoValue << "</div>";
            }
            out << "<div class='mono'>" << (mmr > 0 ? std::to_string(mmr) : DisplayText::kNoValue) << "</div>"
                << "<div class='mono'>" << (matches > 0 ? std::to_string(matches) : DisplayText::kNoValue) << "</div></div>";
        }
        out << "</div>";
    } else {
        out << "<div class='setting-help'>"
            << (me ? "No playlist ranks available for this match yet."
                   : "Join a match to see your ranks. If your account isn't detected, choose it in Accounts.")
            << "</div>";
        if (!RankSourceAvailable(config, snap.accountSignedIn) && OmniNet::Available()) out << "<div class='row gap-sm' style='margin-top:8dp'>" << Button("open-rank-settings", "Connect live ranks", "primary") << "</div>";
    }
    out << SectionEnd();
    return out.str();
}
