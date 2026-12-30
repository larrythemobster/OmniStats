#pragma once

#include <memory>
#include <string>

class UiState;

enum class BindCaptureTarget {
    None,
    KeyOverlay,
    KeyCycle,
    KeyExpand,
    KeySession,
    KeyMenu,
    KeySaveReplay,
    KeyGraphPanLeft,
    KeyGraphPanRight,
    KeyLifetimeGraph,
    KeyGlobalMenu,
    GamepadOverlay,
    GamepadCycle,
    GamepadExpand,
    GamepadSession,
    GamepadMenu,
    GamepadGraphPanLeft,
    GamepadGraphPanRight
};

class InputCaptureService {
  public:
    InputCaptureService() = default;

    void BeginCapture(std::shared_ptr<UiState> state, BindCaptureTarget target);
    void FinishCapture(std::shared_ptr<UiState> state);
    void ClearBind(BindCaptureTarget target);

    // Also refreshes the row after a rejected key, while capture stays active.
    bool Update(std::shared_ptr<UiState> state);

    bool IsCapturing() const noexcept {
        return m_target != BindCaptureTarget::None;
    }
    BindCaptureTarget ActiveTarget() const noexcept {
        return m_target;
    }

  private:
    BindCaptureTarget m_target = BindCaptureTarget::None;
};
