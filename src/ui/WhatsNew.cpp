#include "ui/WhatsNew.hpp"

#include "core/config/AppVersion.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

namespace WhatsNew {
    std::vector<Change> For(std::string_view notes, std::string_view version) {
        std::vector<Change> changes;
        bool first = true;
        while (!notes.empty()) {
            const auto end = notes.find('\n');
            auto line = notes.substr(0, end);
            notes.remove_prefix(end == std::string_view::npos ? notes.size() : end + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.remove_suffix(1);
            if (first && line != version) return {};
            first = false;
            const bool fix = line.starts_with("fix: ");
            if (!fix && !line.starts_with("new: ")) continue;
            line.remove_prefix(5);
            const auto split = line.find(" | ");
            changes.push_back({std::string(line.substr(0, split)), split == std::string_view::npos ? std::string{} : std::string(line.substr(split + 3)), fix});
        }
        return changes;
    }

    const std::vector<Change>& Current() {
        static const auto changes = [] {
            const auto bytes = RmlUiDetail::EmbeddedResource("WHATS_NEW");
            return For({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, AppVersion::Current);
        }();
        return changes;
    }
}
