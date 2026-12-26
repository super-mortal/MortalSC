#include "mortalsc/state_machine.h"

namespace mortalsc {

RecorderState RecorderStateMachine::Current() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool RecorderStateMachine::CanTransitionTo(RecorderState next) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return IsValidTransition(state_, next);
}

ErrorInfo RecorderStateMachine::TransitionTo(RecorderState next) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!IsValidTransition(state_, next)) {
        return ErrorInfo::Make(
            ErrorCode::InvalidState,
            std::string("Invalid recorder state transition: ") + ToString(state_) + " -> " + ToString(next));
    }
    state_ = next;
    return ErrorInfo::Success();
}

void RecorderStateMachine::Reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = RecorderState::Idle;
}

bool RecorderStateMachine::IsValidTransition(RecorderState from, RecorderState to) noexcept {
    switch (from) {
        case RecorderState::Idle:
            return to == RecorderState::Starting;
        case RecorderState::Starting:
            return to == RecorderState::Recording || to == RecorderState::Idle || to == RecorderState::Stopping;
        case RecorderState::Recording:
            return to == RecorderState::Paused || to == RecorderState::Stopping;
        case RecorderState::Paused:
            return to == RecorderState::Recording || to == RecorderState::Stopping;
        case RecorderState::Stopping:
            return to == RecorderState::Idle;
        default:
            return false;
    }
}

} // namespace mortalsc
