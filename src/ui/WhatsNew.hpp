#pragma once

#include <string>
#include <string_view>
#include <vector>

// resources/whats-new.txt: the version on the first line, then one change per line,
// "new: Title | Detail" or "fix: Title | Detail"
namespace WhatsNew {
    struct Change {
        std::string title;
        std::string detail;
        bool fix = false;
    };
    // empty unless the notes were written for that version
    std::vector<Change> For(std::string_view notes, std::string_view version);
    const std::vector<Change>& Current();
}
