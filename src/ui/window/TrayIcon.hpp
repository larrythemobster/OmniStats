#pragma once
#include <windows.h>
#include <shellapi.h>
#include <thread>
#include <memory>
#include <string>
#include <condition_variable>
#include <mutex>

// Messages posted from the tray thread to the main window
#define WM_TOGGLE_MODE (WM_APP + 1)
#define WM_OPEN_INSIGHTS (WM_APP + 3)
#define WM_OPEN_HISTORY (WM_APP + 5)
#define WM_OPEN_ACCOUNTS (WM_APP + 6)
#define WM_OPEN_SETTINGS (WM_APP + 7)
#define WM_CANCEL_UPDATE (WM_APP + 9)

// Free function shared by TrayIcon and Overlay (main window icon)
HICON LoadAppIcon(int width = 0, int height = 0);

class TrayIcon {
  public:
    TrayIcon(HWND mainHwnd);
    ~TrayIcon();

    static HMENU CreateMenu(bool dashboard, bool updatePending);
    bool Initialize();
    void Shutdown();
    void SetUpdatePending(bool pending);
    // Thread-safe; shows a Windows notification from the tray icon.
    void ShowNotification(std::wstring title, std::wstring text);

  private:
    struct WorkerState;
    std::shared_ptr<WorkerState> m_state;
    std::thread m_thread;
    bool m_detached = false;
};
