#include "ui/WhatsNew.hpp"

#include "core/config/AppVersion.hpp"
#include "ui/rml/controller/RmlUiHelpers.hpp"

namespace WhatsNew {
    std::vector<std::string> For(std::string_view notes, std::string_view version) {
        std::vector<std::string> changes;
        bool first = true;
        while (!notes.empty()) {
            const auto end = notes.find('\n');
            auto line = notes.substr(0, end);
            notes.remove_prefix(end == std::string_view::npos ? notes.size() : end + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.remove_suffix(1);
            if (first && line != version) return {};
            first = false;
            if (line.starts_with("- ")) changes.emplace_back(line.substr(2));
        }
        return changes;
    }

    const std::vector<std::string>& Current() {
        static const auto changes = [] {
            const auto bytes = RmlUiDetail::EmbeddedResource("WHATS_NEW");
            return For({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, AppVersion::Current);
        }();
        return changes;
    }
}
