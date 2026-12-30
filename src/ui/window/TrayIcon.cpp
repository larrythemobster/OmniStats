#include "ui/window/TrayIcon.hpp"
#include "utils/ShutdownJoin.hpp"
#include "core/config/Config.hpp"
#include <shellapi.h>
#include <gdiplus.h>
#include <objbase.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <iostream>
#include "utils/Storage.hpp"
#include <fstream>
#include <chrono>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <string>

#pragma comment(lib, "gdiplus.lib")

HICON LoadAppIcon(int width, int height) {
    HMODULE hModule = GetModuleHandle(nullptr);
    HICON hIcon = nullptr;
    if (width > 0 && height > 0) {
        hIcon = reinterpret_cast<HICON>(LoadImageW(
            hModule,
            MAKEINTRESOURCEW(1),
            IMAGE_ICON,
            width,
            height,
            LR_DEFAULTCOLOR | LR_SHARED));
    }
    if (!hIcon) {
        hIcon = LoadIconW(hModule, MAKEINTRESOURCEW(1));
    }
    if (!hIcon) {
        hIcon = LoadIcon(NULL, IDI_APPLICATION);
    }
    return hIcon;
}

#define WM_TRAYICON (WM_APP + 2)
#define ID_TRAY_EXIT 1001
#define ID_TRAY_TOGGLE_MODE 1002
#define ID_TRAY_INSIGHTS 1003
#define ID_TRAY_HISTORY 1004
#define ID_TRAY_ACCOUNTS 1005
#define ID_TRAY_SETTINGS 1006
#define ID_TRAY_RECOVER_DASHBOARD 1007
#define ID_TRAY_CANCEL_UPDATE 1008
#define WM_TRAY_NOTIFY (WM_APP + 4)
struct TrayIcon::WorkerState {
    explicit WorkerState(HWND mainHwnd) : m_mainHwnd(mainHwnd) {}
    void ThreadFunc();
    void AddIcon(HWND hwnd);
    void RemoveIcon();
    HICON LoadIconFromPNG(bool& owned);
    HWND m_mainHwnd;
    HWND m_hWnd = nullptr;
    DWORD m_threadId = 0;
    bool m_startupComplete = false;
    bool m_shutdownRequested = false;
    std::atomic<bool> m_updatePending{false};
    std::mutex m_startupMutex;
    std::condition_variable m_startupCv;

    NOTIFYICONDATAW m_nid = {};
    HICON m_appIcon = nullptr;
    bool m_appIconOwned = false;
    ULONG_PTR m_gdiplusToken = 0;
    std::mutex m_notificationMutex;
    std::wstring m_notificationTitle;
    std::wstring m_notificationText;

    bool IsStopping() {
        std::lock_guard lock(m_startupMutex);
        return m_shutdownRequested;
    }

    void PostToMainWindow(UINT msg) {
        std::lock_guard lock(m_startupMutex);
        if (!m_shutdownRequested && m_mainHwnd) PostMessageW(m_mainHwnd, msg, 0, 0);
    }
};

TrayIcon::TrayIcon(HWND mainHwnd) : m_state(std::make_shared<WorkerState>(mainHwnd)) {}

TrayIcon::~TrayIcon() {
    Shutdown();
}

bool TrayIcon::Initialize() {
    if (m_thread.joinable() || m_detached) return false;
    {
        std::lock_guard lock(m_state->m_startupMutex);
        m_state->m_startupComplete = false;
        m_state->m_shutdownRequested = false;
    }
    m_thread = std::thread([state = m_state] { state->ThreadFunc(); });
    std::unique_lock lock(m_state->m_startupMutex);
    m_state->m_startupCv.wait_for(lock, std::chrono::seconds(2), [this] { return m_state->m_startupComplete; });
    return m_state->m_hWnd != nullptr;
}

void TrayIcon::Shutdown() {
    if (!m_thread.joinable()) return;
    const auto deadline = ShutdownJoin::Deadline();
    {
        std::lock_guard lock(m_state->m_startupMutex);
        m_state->m_shutdownRequested = true;
        if (const HWND hwnd = m_state->m_hWnd) {
            PostMessageW(hwnd, WM_CANCELMODE, 0, 0);
            if (!PostMessageW(hwnd, WM_CLOSE, 0, 0)) PostThreadMessageW(m_state->m_threadId, WM_QUIT, 0, 0);
        }
    }
    m_detached = !ShutdownJoin::JoinUntil(m_thread, deadline, "TrayIcon");
}

void TrayIcon::SetUpdatePending(bool pending) {
    m_state->m_updatePending.store(pending, std::memory_order_relaxed);
}

void TrayIcon::ShowNotification(std::wstring title, std::wstring text) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_state->m_startupMutex);
        if (m_state->m_shutdownRequested) return;
        hwnd = m_state->m_hWnd;
    }
    if (!hwnd) return;
    {
        std::lock_guard<std::mutex> lock(m_state->m_notificationMutex);
        m_state->m_notificationTitle = std::move(title);
        m_state->m_notificationText = std::move(text);
    }
    PostMessageW(hwnd, WM_TRAY_NOTIFY, 0, 0);
}

HICON TrayIcon::WorkerState::LoadIconFromPNG(bool& owned) {
    owned = false;
    Gdiplus::GdiplusStartupInput startupInput;
    if (Gdiplus::GdiplusStartup(&m_gdiplusToken, &startupInput, nullptr) != Gdiplus::Ok) {
        return LoadIcon(NULL, IDI_APPLICATION);
    }

    HMODULE hModule = GetModuleHandle(NULL);
    HRSRC hRes = FindResourceA(hModule, "LOGO_PNG", RT_RCDATA);
    if (!hRes) {
        std::cout << "[Tray] LOGO_PNG resource not found in exe\n";
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
        return LoadIcon(NULL, IDI_APPLICATION);
    }

    HGLOBAL hData = LoadResource(hModule, hRes);
    DWORD dataSize = SizeofResource(hModule, hRes);
    void* pData = LockResource(hData);
    if (!pData || dataSize == 0) {
        std::cout << "[Tray] Failed to load LOGO_PNG resource\n";
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
        return LoadIcon(NULL, IDI_APPLICATION);
    }

    HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, dataSize);
    void* pGlobal = hGlobal ? GlobalLock(hGlobal) : nullptr;
    if (!pGlobal) {
        if (hGlobal) GlobalFree(hGlobal);
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
        return LoadIcon(NULL, IDI_APPLICATION);
    }
    memcpy(pGlobal, pData, dataSize);
    GlobalUnlock(hGlobal);

    Microsoft::WRL::ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(hGlobal, TRUE, stream.GetAddressOf())) || !stream) {
        GlobalFree(hGlobal);
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
        return LoadIcon(NULL, IDI_APPLICATION);
    }

    HICON hIcon = nullptr;
    {
        std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stream.Get()));
        if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) {
            std::cout << "[Tray] Failed to decode embedded Logo.png\n";
        } else {
            Gdiplus::Bitmap resized(32, 32, PixelFormat32bppARGB);
            {
                Gdiplus::Graphics g(&resized);
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                g.DrawImage(bmp.get(), 0, 0, 32, 32);
            }
            resized.GetHICON(&hIcon);
        }
    }
    stream.Reset();
    Gdiplus::GdiplusShutdown(m_gdiplusToken);
    m_gdiplusToken = 0;
    owned = hIcon != nullptr;
    return hIcon ? hIcon : LoadIcon(NULL, IDI_APPLICATION);
}

void TrayIcon::WorkerState::AddIcon(HWND hwnd) {
    if (!m_appIcon) m_appIcon = LoadIconFromPNG(m_appIconOwned);

    memset(&m_nid, 0, sizeof(NOTIFYICONDATAW));
    m_nid.cbSize = sizeof(NOTIFYICONDATAW);
    m_nid.hWnd = hwnd;
    m_nid.uID = 1;
    m_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    m_nid.uCallbackMessage = WM_TRAYICON;
    m_nid.hIcon = m_appIcon;
    wcscpy_s(m_nid.szTip, L"OmniStats");
    BOOL added = Shell_NotifyIconW(NIM_ADD, &m_nid);
    if (!added) {
        std::cout << "[Tray] Failed to add tray icon. Error=" << GetLastError() << "\n";
    }

    // Prefer latest notify icon behavior where available
    // This helps the system understand our icon version and can improve shell interactions
    m_nid.uVersion = NOTIFYICON_VERSION_4;
    BOOL setver = Shell_NotifyIconW(NIM_SETVERSION, &m_nid);
    if (!setver) {
        std::cout << "[Tray] Failed to set tray icon version. Error=" << GetLastError() << "\n";
    }
}

void TrayIcon::WorkerState::RemoveIcon() {
    Shell_NotifyIconW(NIM_DELETE, &m_nid);
    if (m_appIcon && m_appIconOwned) {
        DestroyIcon(m_appIcon);
    }
    m_appIcon = nullptr;
    m_appIconOwned = false;
    if (m_gdiplusToken) {
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
    }
}

void TrayIcon::WorkerState::ThreadFunc() {
    {
        std::lock_guard<std::mutex> lock(m_startupMutex);
        m_threadId = GetCurrentThreadId();
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wcx = {};
    wcx.cbSize = sizeof(wcx);
    wcx.lpfnWndProc = [](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
        static UINT taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
        if (msg == taskbarCreatedMsg) {
            auto* self = reinterpret_cast<WorkerState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
            if (self && !self->IsStopping()) self->AddIcon(hWnd);
            return 0;
        }

        switch (msg) {
        case WM_TRAYICON: {
            auto* self = reinterpret_cast<WorkerState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
            if (!self || self->IsStopping()) return 0;
            UINT event = LOWORD(lParam);
            if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU || event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK || event == 0x0400 /*NIN_SELECT*/) {
                POINT pt{};
                GetCursorPos(&pt);

                HMENU hMenu = CreatePopupMenu();
                if (!hMenu) {
                    std::cout << "[Tray] CreatePopupMenu failed. Error=" << GetLastError() << "\n";
                    return 0;
                }

                ConfigData conf = Config::Read();
                UINT modeFlags = MF_STRING;
                if (conf.second_monitor_mode) modeFlags |= MF_CHECKED;
                std::wstring menuText = conf.second_monitor_mode ? L"Second Monitor Dashboard: On" : L"Second Monitor Dashboard: Off";
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_SETTINGS, L"Settings");
                AppendMenuW(hMenu, modeFlags, ID_TRAY_TOGGLE_MODE, menuText.c_str());
                if (conf.second_monitor_mode)
                    AppendMenuW(hMenu, MF_STRING, ID_TRAY_RECOVER_DASHBOARD, L"Move dashboard to main screen");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_INSIGHTS, L"Insights");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_HISTORY, L"History");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_ACCOUNTS, L"Accounts");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
                if (self->m_updatePending.load(std::memory_order_relaxed))
                    AppendMenuW(hMenu, MF_STRING, ID_TRAY_CANCEL_UPDATE, L"Cancel update");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

                ShowWindow(hWnd, SW_SHOW);
                SetForegroundWindow(hWnd);
                UINT cmd = TrackPopupMenuEx(
                    hMenu,
                    TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
                    pt.x, pt.y, hWnd, nullptr);
                ShowWindow(hWnd, SW_HIDE);

                DestroyMenu(hMenu);
                PostMessageW(hWnd, WM_NULL, 0, 0);

                switch (cmd) {
                case ID_TRAY_EXIT:
                    self->PostToMainWindow(WM_CLOSE);
                    break;
                case ID_TRAY_SETTINGS:
                    self->PostToMainWindow(WM_OPEN_SETTINGS);
                    break;
                case ID_TRAY_TOGGLE_MODE:
                    self->PostToMainWindow(WM_TOGGLE_MODE);
                    break;
                case ID_TRAY_RECOVER_DASHBOARD:
                    self->PostToMainWindow(WM_RECOVER_DASHBOARD);
                    break;
                case ID_TRAY_CANCEL_UPDATE:
                    self->PostToMainWindow(WM_CANCEL_UPDATE);
                    break;
                case ID_TRAY_INSIGHTS:
                    self->PostToMainWindow(WM_OPEN_INSIGHTS);
                    break;
                case ID_TRAY_HISTORY:
                    self->PostToMainWindow(WM_OPEN_HISTORY);
                    break;
                case ID_TRAY_ACCOUNTS:
                    self->PostToMainWindow(WM_OPEN_ACCOUNTS);
                    break;
                }
            }
            return 0;
        }
        case WM_TRAY_NOTIFY: {
            auto* self = reinterpret_cast<WorkerState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
            if (!self || self->IsStopping()) return 0;
            NOTIFYICONDATAW nid = self->m_nid;
            nid.uFlags = NIF_INFO;
            nid.dwInfoFlags = NIIF_WARNING;
            {
                std::lock_guard<std::mutex> lock(self->m_notificationMutex);
                wcsncpy_s(nid.szInfoTitle, self->m_notificationTitle.c_str(), _TRUNCATE);
                wcsncpy_s(nid.szInfo, self->m_notificationText.c_str(), _TRUNCATE);
            }
            if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
                std::cout << "[Tray] Failed to show notification. Error=" << GetLastError() << "\n";
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hWnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    };
    wcx.hInstance = GetModuleHandle(nullptr);
    wcx.lpszClassName = L"OmniStatsTrayClass";
    bool classRegistered = true;
    if (!RegisterClassExW(&wcx)) {
        DWORD err = GetLastError();
        classRegistered = false;
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            std::cout << "[Tray] Failed to register tray window class. Error=" << err << "\n";
            {
                std::lock_guard<std::mutex> lock(m_startupMutex);
                m_startupComplete = true;
            }
            m_startupCv.notify_all();
            CoUninitialize();
            return;
        }
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        wcx.lpszClassName, L"OmniStatsTray",
        WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wcx.hInstance, nullptr);

    if (!hwnd) {
        std::cout << "[Tray] Failed to create tray window.\n";
        {
            std::lock_guard<std::mutex> lock(m_startupMutex);
            m_startupComplete = true;
        }
        m_startupCv.notify_all();
        if (classRegistered) {
            UnregisterClassW(wcx.lpszClassName, wcx.hInstance);
        }
        CoUninitialize();
        return;
    }

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    bool shutdownRequested = false;
    {
        std::lock_guard<std::mutex> lock(m_startupMutex);
        m_hWnd = hwnd;
        shutdownRequested = m_shutdownRequested;
        m_startupComplete = true;
    }
    m_startupCv.notify_all();

    if (shutdownRequested) {
        DestroyWindow(hwnd);
    } else {
        AddIcon(hwnd);
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(hwnd)) DestroyWindow(hwnd);

    RemoveIcon();
    {
        std::lock_guard<std::mutex> lock(m_startupMutex);
        m_hWnd = nullptr;
        m_threadId = 0;
    }
    if (classRegistered) {
        UnregisterClassW(wcx.lpszClassName, wcx.hInstance);
    }
    CoUninitialize();
}
