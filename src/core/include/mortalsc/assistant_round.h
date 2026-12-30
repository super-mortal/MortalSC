#pragma once

#include "mortalsc/edit_history.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 AI editing assistant: atomic rounds.
//
// One assistant round (one user instruction -> N tool calls) maps to ONE
// history snapshot: the first assistant write pushes a new snapshot, every
// further assistant write of the same round is coalesced onto it
// (EditHistory::ReplaceCurrent), so "撤销本轮" or a single Ctrl+Z restores the
// state before the round. Manual edits made while the round is active keep
// their own clean undo step: the next assistant write then pushes again
// instead of coalescing, and "撤销本轮" is disabled (the round's final state
// is no longer the current one) while Ctrl+Z still undoes step by step.
// Rejected writes (REVISION_CONFLICT etc.) never reach OnAssistantCommit, so
// they never enter the history.
//
// Round lifetime vs. undoability
//   Begin() opens the coalescing window, End() (when the round finishes)
//   closes it: a later assistant write that arrives while no round is active
//   (e.g. an external MCP client through the bridge) is pushed as its own
//   history step instead of being merged into the finished round. The
//   finished round stays undoable as a whole ("撤销本轮") for as long as its
//   final state is still the current history state.
// ---------------------------------------------------------------------------

struct AssistantStepRecord {
    std::string tool;
    std::string argsSummary;
    bool ok = true;
    std::string code;        // stable error code ("" when ok)
    std::string summary;     // result text or error message
    double durationMs = 0.0;
    bool persisted = false;  // a write that entered the transaction
    bool conflicted = false; // REVISION_CONFLICT
    // Time range the host highlights with its inspection pointer (v0.15); -1 = none.
    int64_t inspectStart100ns = -1;
    int64_t inspectEnd100ns = -1;
};

class AssistantRoundTracker {
public:
    void Begin() {
        active_ = true;
        touched_ = false;
        broken_ = false;
        writes_ = 0;
        finalState_.reset();
    }

    void End() { active_ = false; }

    bool Active() const noexcept { return active_; }
    bool Touched() const noexcept { return touched_; }
    bool Broken() const noexcept { return broken_; }
    size_t WriteCount() const noexcept { return writes_; }
    const std::shared_ptr<const EditTimeline>& FinalState() const noexcept { return finalState_; }

    // Records one accepted assistant write. Coalesces onto the round's
    // snapshot while that snapshot is still the current history state;
    // otherwise (manual edit in between, or first write) pushes a new one.
    // A manual edit between two assistant writes breaks the round: its final
    // state can no longer be undone as a whole, so CanUndoRound() is false
    // for the rest of the round (Ctrl+Z still undoes step by step).
    // A write while NO round is active never coalesces and is not counted as
    // a round write: it becomes its own history step, so the finished round
    // keeps its own snapshot underneath it.
    void OnAssistantCommit(EditHistory& history, std::shared_ptr<const EditTimeline> next) {
        if (!next) return;
        if (!active_) {
            history.Push(next);
            return;
        }
        const bool coalesce = touched_ && finalState_ && history.Current() == finalState_;
        if (coalesce) {
            history.ReplaceCurrent(next);
        } else {
            if (touched_) broken_ = true;
            history.Push(next);
            touched_ = true;
        }
        finalState_ = next;
        ++writes_;
    }

    // True when the round's final state is the current history state and no
    // manual edit interleaved, i.e. one Undo() restores exactly the pre-round
    // snapshot. Holds during and after the round (a later standalone write
    // moves the current state away from finalState_ and disables it again).
    bool CanUndoRound(const EditHistory& history) const noexcept {
        return touched_ && !broken_ && finalState_ && history.Current() == finalState_ && history.CanUndo();
    }

    // Undoes the whole round; returns the restored snapshot or nullptr.
    std::shared_ptr<const EditTimeline> UndoRound(EditHistory& history) {
        if (!CanUndoRound(history)) return nullptr;
        if (!history.Undo()) return nullptr;
        finalState_.reset();
        touched_ = false;
        broken_ = false;
        return history.Current();
    }

    // Step log (tool, args summary, result / duration / conflict).
    void AddStep(AssistantStepRecord step) { steps_.push_back(std::move(step)); }
    const std::vector<AssistantStepRecord>& Steps() const noexcept { return steps_; }
    size_t StepCount() const noexcept { return steps_.size(); }
    void ClearSteps() { steps_.clear(); }

private:
    bool active_ = false;
    bool touched_ = false;
    bool broken_ = false;
    size_t writes_ = 0;
    std::shared_ptr<const EditTimeline> finalState_;
    std::vector<AssistantStepRecord> steps_;
};

} // namespace mortalsc
