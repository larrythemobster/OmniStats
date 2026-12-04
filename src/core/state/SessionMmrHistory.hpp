#pragma once

#include "core/state/SessionTypes.hpp"
#include <memory>
#include <cstdint>

struct SessionMmrHistory : AccountMmrHistory {
    std::string mmrOwnerPrimaryId;
    std::map<std::string, AccountMmrHistory> inactiveMmrHistories;
    uint64_t version = 1;

    const AccountMmrHistory* FindAccountHistory(const std::string& primaryId) const;
    void SelectMmrOwner(const std::string& primaryId);
    void ResetSessionMmr();
};

std::shared_ptr<const SessionMmrHistory> EmptySessionMmrHistory();
