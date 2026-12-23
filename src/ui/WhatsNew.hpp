#pragma once

#include <string>
#include <string_view>
#include <vector>

// resources/whats-new.txt: the version on the first line, then one "- " line per change.
namespace WhatsNew {
    // empty unless the notes were written for `version`
    std::vector<std::string> For(std::string_view notes, std::string_view version);
    const std::vector<std::string>& Current();
}
