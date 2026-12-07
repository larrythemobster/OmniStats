#include "core/state/MatchState.hpp"

#include <algorithm>
#include <cassert>

using namespace database::repository;

const MatchState::GraphInput* MatchState::FindGraphInput(const std::string& account, const std::string& playlist) const {
    const auto owner = m_graphInputs.find(account);
    if (owner == m_graphInputs.end()) return nullptr;
    const auto series = owner->second.find(playlist);
    return series == owner->second.end() ? nullptr : &series->second;
}

MatchState::GraphInput& MatchState::GraphInputFor(const std::string& account, const std::string& playlist) {
    auto [it, inserted] = m_graphInputs[account].try_emplace(playlist);
    m_graphDirty |= inserted;
    return it->second;
}

void MatchState::EnsureGraphKey(const std::string& account, const std::string& playlist) {
    GraphInputFor(account, playlist);
}

void MatchState::SeedGraphOpening(const std::string& account, const std::string& playlist, GraphOpening opening) {
    auto& input = GraphInputFor(account, playlist);
    if (input.opening || (opening.InRawSamples() && !input.slots.empty())) return;
    input.opening = opening;
    input.dirty = m_graphDirty = true;
}

void MatchState::RecordGraphSlot(const std::string& account, const std::string& playlist, const std::string& guid,
                                 int openingMmr, std::optional<GraphProvisional> provisional) {
    auto& input = GraphInputFor(account, playlist);
    const auto slot = std::ranges::find(input.slots, guid, &GraphSlot::guid);
    if (slot == input.slots.end()) {
        input.slots.push_back({guid, provisional});
    } else {
        if (provisional) return;
        slot->provisional.reset();
    }
    if (!input.opening && openingMmr > 0 && input.slots.front().guid == guid)
        input.opening = GraphOpening{openingMmr, provisional ? GraphOpeningSource::Provisional : GraphOpeningSource::Covered};
    input.dirty = m_graphDirty = true;
}

const MatchState::GraphSlot* MatchState::FindGraphSlot(const std::string& account, const std::string& playlist,
                                                       std::string_view guid) const {
    const auto* input = FindGraphInput(account, playlist);
    if (!input) return nullptr;
    const auto it = std::find_if(input->slots.rbegin(), input->slots.rend(), [&](const auto& slot) { return slot.guid == guid; });
    return it == input->slots.rend() ? nullptr : &*it;
}

bool MatchState::HasGraphSlot(const std::string& account, const std::string& playlist, std::string_view guid) const {
    return FindGraphSlot(account, playlist, guid) != nullptr;
}

int MatchState::GraphOpeningMmr(const std::string& account, const std::string& playlist) const {
    const auto* input = FindGraphInput(account, playlist);
    return input && input->opening ? input->opening->mmr : 0;
}

const MatchState::RatingAttribution* MatchState::FindGraphAttribution(const std::string& account, const std::string& playlist,
                                                                      std::string_view guid) const {
    const auto it = std::find_if(ratingMembers.rbegin(), ratingMembers.rend(), [&](const auto& member) {
        return member.guid == guid && member.account == account && member.key == playlist;
    });
    return it != ratingMembers.rend() && it->attribution ? &*it->attribution : nullptr;
}

GraphRating MatchState::ResolveGraphSlot(const GraphSlot& slot, const RatingAttribution* attribution) {
    if (slot.provisional && slot.provisional->unresolvedMmr) return {*slot.provisional->unresolvedMmr, true};
    assert(attribution && attribution->post.mmr);
    return {*attribution->post.mmr, slot.provisional || attribution->post.state == RatingSideState::Estimated};
}

std::optional<GraphRating> MatchState::PublishedGraphRating(const std::string& account, const std::string& playlist,
                                                            std::string_view guid) const {
    const auto* slot = FindGraphSlot(account, playlist, guid);
    if (!slot) return std::nullopt;
    return ResolveGraphSlot(*slot, FindGraphAttribution(account, playlist, guid));
}

std::span<const float> MatchState::RawGraphTail(const std::string& account, const std::string& playlist,
                                                std::span<float, GraphTailCapacity> buffer) const {
    const auto* input = FindGraphInput(account, playlist);
    if (!input) return {};
    const bool seeded = input->opening && input->opening->InRawSamples();
    const auto size = input->slots.size() + static_cast<size_t>(seeded);
    const auto count = (std::min)(buffer.size(), size);
    for (size_t i = size - count, out = 0; i < size; ++i, ++out) {
        if (seeded && i == 0) {
            buffer[out] = static_cast<float>(input->opening->mmr);
        } else {
            const auto& slot = input->slots[i - seeded];
            buffer[out] = static_cast<float>(ResolveGraphSlot(slot, FindGraphAttribution(account, playlist, slot.guid)).mmr);
        }
    }
    return buffer.first(count);
}

void MatchState::ProjectSessionGraph() {
    const bool reset = sessionGraph->sessionGeneration != sessionGeneration;
    if (!reset && !m_graphDirty && sessionGraph->mmrOwnerPrimaryId == mmrOwnerPrimaryId) return;
    auto next = reset ? std::make_shared<SessionGraph>() : std::make_shared<SessionGraph>(*sessionGraph);
    next->mmrOwnerPrimaryId = mmrOwnerPrimaryId;
    next->sessionGeneration = sessionGeneration;
    if (m_graphDirty) {
        for (auto& [account, playlists] : m_graphInputs) {
            for (auto& [playlist, input] : playlists) {
                if (!input.dirty) continue;
                auto series = std::make_shared<GraphSeries>();
                series->opening = input.opening;
                const auto size = input.slots.size() + static_cast<size_t>(series->OpeningInRawSamples());
                series->raw.reserve(size);
                series->visible.reserve(size);
                if (series->OpeningInRawSamples()) {
                    series->raw.push_back({.mmr = series->opening->mmr});
                    series->visible.push_back({0, false});
                }
                std::unordered_map<std::string_view, const RatingAttribution*> ratings;
                if (!input.slots.empty()) {
                    for (const auto& member : ratingMembers) {
                        if (member.attribution && member.account == account && member.key == playlist && !member.guid.empty())
                            ratings.try_emplace(member.guid, &*member.attribution);
                    }
                }
                const GraphSample* previous = nullptr;
                bool gap = false;
                for (const auto& slot : input.slots) {
                    const auto it = ratings.find(slot.guid);
                    const auto* row = it == ratings.end() ? nullptr : it->second;
                    const auto rating = ResolveGraphSlot(slot, row);
                    auto& point = series->raw.emplace_back();
                    point.matchGuid = slot.guid;
                    point.mmr = rating.mmr;
                    point.valueEstimated = rating.estimated;
                    if (slot.provisional) {
                        point.trackerMatchesPlayed = slot.provisional->capturedCount;
                        point.outcomePending = slot.provisional->unresolvedMmr.has_value();
                    } else {
                        point.trackerCovered = true;
                        if (row->post.evidence && row->post.evidence->count)
                            point.trackerMatchesPlayed = static_cast<int>(*row->post.evidence->count);
                        if (const auto delta = MatchRatingDelta(*row)) {
                            point.matchDelta = delta->value;
                            point.deltaEstimated = delta->estimated;
                        }
                        point.segment = row->segment;
                        point.ordinal = row->ordinal;
                    }
                    if (point.outcomePending) {
                        gap = true;
                        continue;
                    }
                    const bool broken = gap || (previous
                                                    ? !point.ordinal || !previous->ordinal || point.segment != previous->segment ||
                                                          *point.ordinal != *previous->ordinal + 1
                                                    : !point.matchDelta || static_cast<float>(point.mmr - *point.matchDelta) !=
                                                                               static_cast<float>(series->OpeningMmr()));
                    series->visible.push_back({series->raw.size() - 1, broken});
                    previous = &point;
                    gap = false;
                }
                next->accounts[account].playlists.insert_or_assign(playlist, std::move(series));
                input.dirty = false;
            }
        }
        m_graphDirty = false;
    }
    sessionGraph = std::move(next);
}
