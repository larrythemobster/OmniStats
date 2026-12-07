#pragma once

#include <string>

namespace DatabaseDetail {

    inline bool IsInMemoryDbPath(const std::string& dbPath) {
        if (dbPath.empty() || dbPath == ":memory:") return true;
        return dbPath.rfind("file:", 0) == 0 && dbPath.find("mode=memory") != std::string::npos;
    }
} // namespace DatabaseDetail
