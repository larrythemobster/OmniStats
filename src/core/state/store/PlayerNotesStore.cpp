#include "PlayerNotesStore.hpp"

#include <utility>

namespace stores {

    void PlayerNotesStore::Publish(std::shared_ptr<PlayerNotesSnapshot> next) {
        ++next->version;
        m_snapshot.store(std::move(next), std::memory_order_release);
    }

    void PlayerNotesStore::PublishLoaded(bool inLoadFailed,
                                         std::unordered_map<std::string, PlayerNotes::Note> inNotes,
                                         std::unordered_map<std::string, std::vector<std::string>> inTags) {
        auto next = std::make_shared<PlayerNotesSnapshot>(*GetSnapshot());
        next->loaded = true;
        next->loadFailed = inLoadFailed;
        next->byKey = std::move(inNotes);
        next->tagsByKey = std::move(inTags);
        Publish(std::move(next));
    }

    void PlayerNotesStore::PublishNoteSaved(uint64_t reqId, bool ok, const std::string& err,
                                            const PlayerNotes::Identity& identity,
                                            std::string_view text, std::string_view lastKnownName, int64_t nowUnix) {
        auto next = std::make_shared<PlayerNotesSnapshot>(*GetSnapshot());
        const auto key = identity.Key();
        if (ok) {
            std::string norm = PlayerNotes::NormalizeNote(text);
            if (norm.empty()) {
                next->byKey.erase(key);
            } else {
                auto& n = next->byKey[key];
                n.identity = identity;
                n.text = std::move(norm);
                if (!lastKnownName.empty()) n.lastKnownName = std::string(lastKnownName);
                if (n.createdAtUnix <= 0) n.createdAtUnix = nowUnix;
                n.updatedAtUnix = nowUnix;
            }
        }
        next->completedRequestId = reqId;
        next->lastRequestOk = ok;
        next->lastRequestError = ok ? std::string{} : err;
        Publish(std::move(next));
    }

    void PlayerNotesStore::PublishNoteDeleted(uint64_t reqId, bool ok, const std::string& err,
                                              const PlayerNotes::Identity& identity) {
        auto next = std::make_shared<PlayerNotesSnapshot>(*GetSnapshot());
        if (ok) next->byKey.erase(identity.Key());
        next->completedRequestId = reqId;
        next->lastRequestOk = ok;
        next->lastRequestError = ok ? std::string{} : err;
        Publish(std::move(next));
    }

    void PlayerNotesStore::PublishTagUpdated(uint64_t reqId, bool ok, const std::string& err,
                                             const PlayerNotes::Identity& identity,
                                             std::optional<std::vector<std::string>> newTags) {
        auto next = std::make_shared<PlayerNotesSnapshot>(*GetSnapshot());
        if (ok && newTags.has_value()) {
            if (newTags->empty()) {
                next->tagsByKey.erase(identity.Key());
            } else {
                next->tagsByKey[identity.Key()] = std::move(*newTags);
            }
        }
        next->completedTagRequestId = reqId;
        next->lastTagRequestOk = ok;
        next->lastTagRequestError = ok ? std::string{} : err;
        Publish(std::move(next));
    }

} // namespace stores
