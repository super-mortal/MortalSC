#pragma once

#include "mortalsc/types.h"

#include <mutex>

namespace mortalsc {

class RecorderStateMachine {
public:
    RecorderStateMachine() = default;

    RecorderState Current() const noexcept;
    bool CanTransitionTo(RecorderState next) const noexcept;
    ErrorInfo TransitionTo(RecorderState next);
    void Reset() noexcept;

    static bool IsValidTransition(RecorderState from, RecorderState to) noexcept;

private:
    mutable std::mutex mutex_;
    RecorderState state_ = RecorderState::Idle;
};

} // namespace mortalsc
