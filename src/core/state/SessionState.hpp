#pragma once

#include <memory>
#include <string>

class LiveMatchStore;
class SessionMailbox;

class SessionState {
  public:
    explicit SessionState(std::string initialPrimaryId = {});

    const std::shared_ptr<LiveMatchStore> liveMatch;
    const std::shared_ptr<SessionMailbox> mailbox;
};
