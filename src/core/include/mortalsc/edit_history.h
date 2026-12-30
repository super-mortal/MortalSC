#pragma once

#include "mortalsc/edit_timeline.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace mortalsc {

// Default number of undo steps retained per project.
inline constexpr size_t kDefaultEditHistoryDepth = 100;

// Multi-step undo/redo for the immutable EditTimeline model.
//
// Every state is an immutable snapshot (shared_ptr<const EditTimeline>); edit
// operations always produce a new object, so snapshots never alias mutable
// data. Recording a state after undo discards the redo branch (linear history
// semantics). The undo stack is capped at maxDepth (oldest states are dropped
// first) and every operation is safe on an empty stack.
class EditHistory {
public:
    EditHistory() = default;
    explicit EditHistory(std::shared_ptr<const EditTimeline> initial, size_t maxDepth = kDefaultEditHistoryDepth)
        : current_(std::move(initial)),
          maxDepth_(maxDepth == 0 ? kDefaultEditHistoryDepth : maxDepth) {}

    // Replaces the whole history with a single initial state.
    void Reset(std::shared_ptr<const EditTimeline> initial) {
        undo_.clear();
        redo_.clear();
        current_ = std::move(initial);
        ++generation_;
    }

    // Records a new state. Pushing the current snapshot again is a no-op.
    // Any redo branch is discarded (branching after undo).
    void Push(std::shared_ptr<const EditTimeline> next) {
        if (!next || next == current_) return;
        if (current_) {
            undo_.push_back(std::move(current_));
            while (undo_.size() > maxDepth_) undo_.erase(undo_.begin());
        }
        current_ = std::move(next);
        redo_.clear();
        ++generation_;
    }

    // v0.15: replaces the current snapshot WITHOUT pushing the previous one
    // onto the undo stack, so several writes that belong together (one
    // assistant round) coalesce into a single undo step. The redo branch is
    // discarded like Push; replacing with the same pointer is a no-op.
    void ReplaceCurrent(std::shared_ptr<const EditTimeline> next) {
        if (!next || next == current_) return;
        current_ = std::move(next);
        redo_.clear();
        ++generation_;
    }

    bool Undo() {
        if (undo_.empty()) return false;
        if (current_) redo_.push_back(std::move(current_));
        current_ = std::move(undo_.back());
        undo_.pop_back();
        ++generation_;
        return true;
    }

    bool Redo() {
        if (redo_.empty()) return false;
        if (current_) undo_.push_back(std::move(current_));
        current_ = std::move(redo_.back());
        redo_.pop_back();
        ++generation_;
        return true;
    }

    bool CanUndo() const noexcept { return !undo_.empty(); }
    bool CanRedo() const noexcept { return !redo_.empty(); }
    size_t UndoDepth() const noexcept { return undo_.size(); }
    size_t RedoDepth() const noexcept { return redo_.size(); }
    size_t MaxDepth() const noexcept { return maxDepth_; }

    // v0.15: monotonic counter incremented by every state change (Reset, Push,
    // ReplaceCurrent, Undo, Redo). Two reads with the same generation saw the
    // same committed snapshot; the editor exposes it as the MCP `revision`.
    uint64_t Generation() const noexcept { return generation_; }

    // Current state (nullptr only when constructed/reset without an initial timeline).
    const std::shared_ptr<const EditTimeline>& Current() const noexcept { return current_; }

    bool HasState() const noexcept { return current_ != nullptr; }

private:
    std::vector<std::shared_ptr<const EditTimeline>> undo_;
    std::vector<std::shared_ptr<const EditTimeline>> redo_;
    std::shared_ptr<const EditTimeline> current_;
    size_t maxDepth_ = kDefaultEditHistoryDepth;
    uint64_t generation_ = 0;
};

} // namespace mortalsc
