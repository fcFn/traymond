#include <Windows.h>
#include <windowsx.h>
#include <taskschd.h>
#include <comdef.h>
#include <wrl/client.h>
#include <string>
#include <vector>

#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "comsuppw.lib")
#pragma comment(lib, "ole32.lib")

#define VK_Z_KEY 0x5A
// These keys are used to send windows to tray
#define TRAY_KEY VK_Z_KEY
#define MOD_KEY MOD_WIN + MOD_SHIFT

#define WM_ICON     0x1C0A
#define WM_OURICON  0x1C0B
#define EXIT_ID     0x99
#define SHOW_ALL_ID 0x98
#define AUTOSTART_ID 0x97
#define LANGUAGE_ID  0x96
#define MAXIMUM_WINDOWS 100

// Periodic check that removes the tray icon of hidden windows which became
// visible again on their own (lock screen, Electron 'show', app relaunch).
#define CLEANUP_TIMER_ID 1
#define CLEANUP_TIMER_INTERVAL_MS 2000
// Retries tray icon deletions that failed on the first attempt.
#define DELETE_RETRY_TIMER_ID 2
#define DELETE_RETRY_INTERVAL_MS 150
#define MAX_DELETE_RETRIES 5

#ifndef ICON_SMALL2
#define ICON_SMALL2 2 // WM_GETICON wParam, not defined by older SDK headers
#endif

static const wchar_t TASK_NAME[] = L"Traymond";
static const wchar_t SETTINGS_KEY[] = L"Software\\Traymond";

// Stores hidden window record.
typedef struct HIDDEN_WINDOW {
  NOTIFYICONDATA icon;
  HWND window;
  LONG_PTR savedExStyle; // original extended style, restored on un-hide
} HIDDEN_WINDOW;

// Current execution context
typedef struct TRCONTEXT {
  HWND mainWindow;
  HIDDEN_WINDOW icons[MAXIMUM_WINDOWS];
  HMENU trayMenu;
  int iconIndex;         // How many windows are currently hidden
  UINT nextIconId;       // Monotonically increasing tray icon ID (starts at 2)
  NOTIFYICONDATA ownIcon; // Traymond's own tray icon; re-added on TaskbarCreated
  bool chineseUi;
} TRCONTEXT;

HANDLE saveFile;
char   g_datFilePath[MAX_PATH];  // Absolute path to traymond.dat
UINT   g_taskbarCreatedMsg;      // RegisterWindowMessage("TaskbarCreated")

// Tray icons whose NIM_DELETE failed and must be retried; if Explorer is busy
// the icon would otherwise linger in the tray forever.
static NOTIFYICONDATA g_pendingDeletes[MAXIMUM_WINDOWS];
static int g_pendingDeleteCount = 0;
static int g_deleteRetryCount = 0;

typedef struct UI_TEXT {
  const wchar_t* autostart;
  const wchar_t* language;
  const wchar_t* restoreAll;
  const wchar_t* exit;
} UI_TEXT;

static const UI_TEXT UI_EN = {
  L"Auto-start at login",
  L"Language: English",
  L"Restore all windows",
  L"Exit"
};

static const UI_TEXT UI_ZH = {
  L"开机自启动",
  L"语言：中文",
  L"恢复所有窗口",
  L"退出"
};

static const UI_TEXT& uiText(const TRCONTEXT* context) {
  return context->chineseUi ? UI_ZH : UI_EN;
}

static bool defaultChineseUi() {
  return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
}

static bool loadChineseUi() {
  HKEY key;
  wchar_t value[8] = {};
  DWORD valueSize = sizeof(value);
  if (RegOpenKeyExW(HKEY_CURRENT_USER, SETTINGS_KEY, 0, KEY_READ, &key) == ERROR_SUCCESS) {
    LONG result = RegQueryValueExW(key, L"Language", nullptr, nullptr,
      reinterpret_cast<LPBYTE>(value), &valueSize);
    RegCloseKey(key);
    if (result == ERROR_SUCCESS) {
      if (wcscmp(value, L"zh") == 0) return true;
      if (wcscmp(value, L"en") == 0) return false;
    }
  }
  return defaultChineseUi();
}

static void saveChineseUi(bool chineseUi) {
  HKEY key;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, SETTINGS_KEY, 0, nullptr, 0,
      KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
    return;
  const wchar_t* value = chineseUi ? L"zh" : L"en";
  RegSetValueExW(key, L"Language", 0, REG_SZ,
    reinterpret_cast<const BYTE*>(value),
    (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
}

// ---------------------------------------------------------------------------
// Task Scheduler helpers
// ---------------------------------------------------------------------------

static bool isAutoStartEnabled() {
  using Microsoft::WRL::ComPtr;
  ComPtr<ITaskService> svc;
  if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
          IID_PPV_ARGS(&svc))))
    return false;
  if (FAILED(svc->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t())))
    return false;
  ComPtr<ITaskFolder> folder;
  if (FAILED(svc->GetFolder(_bstr_t(L"\\"), &folder)))
    return false;
  ComPtr<IRegisteredTask> task;
  return SUCCEEDED(folder->GetTask(_bstr_t(TASK_NAME), &task));
}

static bool disableAutoStart() {
  using Microsoft::WRL::ComPtr;
  ComPtr<ITaskService> svc;
  if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
          IID_PPV_ARGS(&svc))))
    return false;
  if (FAILED(svc->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t())))
    return false;
  ComPtr<ITaskFolder> folder;
  if (FAILED(svc->GetFolder(_bstr_t(L"\\"), &folder)))
    return false;
  return SUCCEEDED(folder->DeleteTask(_bstr_t(TASK_NAME), 0));
}

static bool enableAutoStart() {
  using Microsoft::WRL::ComPtr;

  wchar_t exePath[MAX_PATH], exeDir[MAX_PATH];
  GetModuleFileNameW(nullptr, exePath, MAX_PATH);
  wcscpy_s(exeDir, exePath);
  wchar_t* lastSlash = wcsrchr(exeDir, L'\\');
  if (lastSlash) *lastSlash = L'\0';

  ComPtr<ITaskService> svc;
  if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
          IID_PPV_ARGS(&svc))))
    return false;
  if (FAILED(svc->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t())))
    return false;

  ComPtr<ITaskFolder> folder;
  if (FAILED(svc->GetFolder(_bstr_t(L"\\"), &folder)))
    return false;

  ComPtr<ITaskDefinition> def;
  if (FAILED(svc->NewTask(0, &def)))
    return false;

  // Author metadata
  ComPtr<IRegistrationInfo> regInfo;
  if (SUCCEEDED(def->get_RegistrationInfo(&regInfo)))
    regInfo->put_Author(_bstr_t(L"Traymond"));

  // Settings: no time limit, run even on battery
  ComPtr<ITaskSettings> settings;
  if (SUCCEEDED(def->get_Settings(&settings))) {
    settings->put_StartWhenAvailable(VARIANT_TRUE);
    settings->put_ExecutionTimeLimit(_bstr_t(L"PT0S"));
    settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
    settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
  }

  // Logon trigger with 30s delay so Shell_TrayWnd is ready when Traymond starts
  ComPtr<ITriggerCollection> triggers;
  if (FAILED(def->get_Triggers(&triggers))) return false;
  ComPtr<ITrigger> trigger;
  if (FAILED(triggers->Create(TASK_TRIGGER_LOGON, &trigger))) return false;
  ComPtr<ILogonTrigger> logon;
  if (SUCCEEDED(trigger->QueryInterface(IID_PPV_ARGS(&logon))))
    logon->put_Delay(_bstr_t(L"PT30S"));

  // Exec action pointing at this exe, with working dir set to its directory
  // so traymond.dat is always written next to the exe regardless of CWD.
  ComPtr<IActionCollection> actions;
  if (FAILED(def->get_Actions(&actions))) return false;
  ComPtr<IAction> action;
  if (FAILED(actions->Create(TASK_ACTION_EXEC, &action))) return false;
  ComPtr<IExecAction> exec;
  if (FAILED(action->QueryInterface(IID_PPV_ARGS(&exec)))) return false;
  exec->put_Path(_bstr_t(exePath));
  exec->put_WorkingDirectory(_bstr_t(exeDir));

  // Run as the current interactive user with highest privileges (required for
  // requireAdministrator manifest; TASK_RUNLEVEL_HIGHEST = no UAC prompt at boot)
  ComPtr<IPrincipal> principal;
  if (FAILED(def->get_Principal(&principal))) return false;
  principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
  principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST);

  ComPtr<IRegisteredTask> registered;
  return SUCCEEDED(folder->RegisterTaskDefinition(
    _bstr_t(TASK_NAME), def.Get(),
    TASK_CREATE_OR_UPDATE,
    _variant_t(), _variant_t(),
    TASK_LOGON_INTERACTIVE_TOKEN,
    _variant_t(L""),
    &registered));
}

// ---------------------------------------------------------------------------
// Core tray logic
// ---------------------------------------------------------------------------

// Saves our hidden windows so they can be restored in case of crashing.
void save(const TRCONTEXT *context) {
  DWORD numbytes;
  SetFilePointer(saveFile, 0, NULL, FILE_BEGIN);
  SetEndOfFile(saveFile);
  if (!context->iconIndex) return;
  for (int i = 0; i < context->iconIndex; i++) {
    if (context->icons[i].window) {
      std::string str = std::to_string((long)context->icons[i].window) + ',';
      WriteFile(saveFile, str.c_str(), (DWORD)str.size(), &numbytes, NULL);
    }
  }
}

static void retryTrayIconDeletions(HWND timerWindow) {
  int remaining = 0;
  for (int i = 0; i < g_pendingDeleteCount; i++)
    if (!Shell_NotifyIcon(NIM_DELETE, &g_pendingDeletes[i]))
      g_pendingDeletes[remaining++] = g_pendingDeletes[i];
  g_pendingDeleteCount = remaining;
  g_deleteRetryCount++;

  // Give up after a few attempts; an explorer restart clears the leftovers.
  if (!g_pendingDeleteCount || g_deleteRetryCount >= MAX_DELETE_RETRIES) {
    g_pendingDeleteCount = 0;
    g_deleteRetryCount = 0;
    KillTimer(timerWindow, DELETE_RETRY_TIMER_ID);
  }
}

// Deletes a tray icon; if Explorer rejects the request right now (e.g. the
// taskbar is being recreated), retries on a timer so the icon does not linger.
static void deleteTrayIcon(const NOTIFYICONDATA& icon) {
  NOTIFYICONDATA nid = icon;
  if (Shell_NotifyIcon(NIM_DELETE, &nid)) return;
  if (g_pendingDeleteCount < MAXIMUM_WINDOWS)
    g_pendingDeletes[g_pendingDeleteCount++] = icon;
  SetTimer(icon.hWnd, DELETE_RETRY_TIMER_ID, DELETE_RETRY_INTERVAL_MS, NULL);
}

// Moves the remaining hidden-window records up so there are no holes.
static void compactHiddenWindows(TRCONTEXT* context) {
  int x = 0;
  for (int i = 0; i < context->iconIndex; i++)
    if (context->icons[i].window)
      context->icons[x++] = context->icons[i];
  context->iconIndex = x;
}

// Removes the tray icons of hidden windows that became visible again without
// going through Traymond (lock screen, Electron 'show', relaunching the app).
// Without this the icon stays in the tray while the window is already back.
static void cleanupSelfShownWindows(TRCONTEXT* context) {
  bool changed = false;
  for (int i = 0; i < context->iconIndex; i++) {
    if (context->icons[i].window && IsWindowVisible(context->icons[i].window)) {
      deleteTrayIcon(context->icons[i].icon);
      context->icons[i] = {};
      changed = true;
    }
  }
  if (changed) {
    compactHiddenWindows(context);
    save(context);
  }
}

static void restoreHiddenWindow(TRCONTEXT* context, int index, bool foreground) {
  HIDDEN_WINDOW& hidden = context->icons[index];
  if (hidden.savedExStyle)
    SetWindowLongPtr(hidden.window, GWL_EXSTYLE, hidden.savedExStyle);
  ShowWindow(hidden.window, SW_RESTORE);
  deleteTrayIcon(hidden.icon);
  if (foreground) {
    SetForegroundWindow(hidden.window);
    BringWindowToTop(hidden.window);
  }
  hidden = {};
}

// Restores a single hidden window.
void showWindow(TRCONTEXT *context, UINT iconId) {
  for (int i = 0; i < context->iconIndex; i++) {
    if (context->icons[i].icon.uID == iconId) {
      restoreHiddenWindow(context, i, true);
      compactHiddenWindows(context);
      save(context);
      break;
    }
  }
}

static UINT trayCallbackIconId(WPARAM wParam, LPARAM lParam) {
  UINT iconId = HIWORD(lParam);
  return iconId ? iconId : (UINT)wParam;
}

// Minimizes the current window to tray.
// Uses currently focused window unless supplied a handle as the argument.
void minimizeToTray(TRCONTEXT *context, long restoreWindow) {
  // Taskbar, desktop, and invisible Chromium root/system windows are restricted.
  const char* restrictWins[] = {
    "WorkerW", "Shell_TrayWnd", "Chrome_WidgetWin_0",
    "Windows.UI.Core.CoreWindow", "Progman", "MSCTFIME UI", "Default IME"
  };

  HWND currWin = 0;
  if (!restoreWindow) {
    currWin = GetForegroundWindow();
    // Walk up to the true root; skips IME/PiP/overlay sub-windows in Chromium.
    if (currWin) currWin = GetAncestor(currWin, GA_ROOT);
  } else {
    currWin = reinterpret_cast<HWND>(restoreWindow);
  }

  if (!currWin || !IsWindowVisible(currWin)) return;
  if (GetWindowLongPtr(currWin, GWL_STYLE) & WS_CHILD) return;

  // Already hidden: never create a second tray icon for the same window.
  for (int i = 0; i < context->iconIndex; i++)
    if (context->icons[i].window == currWin) return;

  char className[256];
  if (!GetClassName(currWin, className, 256)) return;
  for (int i = 0; i < (int)(sizeof(restrictWins) / sizeof(*restrictWins)); i++) {
    if (strcmp(restrictWins[i], className) == 0) return;
  }

  if (context->iconIndex == MAXIMUM_WINDOWS) {
    MessageBox(NULL, "Error! Too many hidden windows. Please unhide some.",
      "Traymond", MB_OK | MB_ICONERROR);
    return;
  }

  // UWP / Microsoft Store apps use ApplicationFrameWindow as the outer shell;
  // the real app icon lives on the inner Windows.UI.Core.CoreWindow child.
  HICON icon = NULL;
  if (strcmp(className, "ApplicationFrameWindow") == 0) {
    HWND coreWin = FindWindowEx(currWin, NULL, "Windows.UI.Core.CoreWindow", NULL);
    if (coreWin) {
      icon = (HICON)SendMessage(coreWin, WM_GETICON, ICON_BIG, 0);
      if (!icon) icon = (HICON)SendMessage(coreWin, WM_GETICON, ICON_SMALL, 0);
    }
  }
  if (!icon) icon = (HICON)GetClassLongPtr(currWin, GCLP_HICONSM);
  if (!icon) icon = (HICON)SendMessage(currWin, WM_GETICON, ICON_SMALL2, 0);
  if (!icon) icon = (HICON)SendMessage(currWin, WM_GETICON, ICON_SMALL, 0);
  if (!icon) icon = (HICON)SendMessage(currWin, WM_GETICON, ICON_BIG, 0);
  if (!icon) icon = (HICON)GetClassLongPtr(currWin, GCLP_HICON);
  if (!icon) icon = LoadIcon(NULL, IDI_APPLICATION);
  if (!icon) return;

  // Monotonic ID avoids LOWORD(HWND) collisions that silently fail NIM_ADD.
  if (context->nextIconId >= 0xFFFF) context->nextIconId = 1;
  UINT iconId = ++context->nextIconId;

  NOTIFYICONDATA nid = {};
  nid.cbSize = sizeof(NOTIFYICONDATA);
  nid.hWnd = context->mainWindow;
  nid.hIcon = icon;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  nid.uVersion = NOTIFYICON_VERSION_4;
  nid.uID = iconId;
  nid.uCallbackMessage = WM_ICON;
  GetWindowText(currWin, nid.szTip, 128);

  if (!Shell_NotifyIcon(NIM_ADD, &nid)) return;
  Shell_NotifyIcon(NIM_SETVERSION, &nid);

  LONG_PTR savedExStyle = GetWindowLongPtr(currWin, GWL_EXSTYLE);
  ShowWindow(currWin, SW_HIDE);

  // Detect UIPI rejection (target runs at higher integrity level).
  if (IsWindowVisible(currWin)) {
    Shell_NotifyIcon(NIM_DELETE, &nid);
    static bool shownUipiWarning = false;
    if (!shownUipiWarning) {
      shownUipiWarning = true;
      MessageBox(NULL,
        "Could not hide window.\n\nIf the target application runs as administrator,"
        " Traymond must also run as administrator.",
        "Traymond", MB_OK | MB_ICONWARNING);
    }
    return;
  }

  // Strip WS_EX_APPWINDOW / add WS_EX_TOOLWINDOW so apps that call show()
  // themselves (e.g. Electron 'hide' event handlers) stay off the taskbar.
  SetWindowLongPtr(currWin, GWL_EXSTYLE,
    (savedExStyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW);

  context->icons[context->iconIndex].icon = nid;
  context->icons[context->iconIndex].window = currWin;
  context->icons[context->iconIndex].savedExStyle = savedExStyle;
  context->iconIndex++;

  if (!restoreWindow) save(context);
}

// Adds Traymond's own icon to the tray.
void createTrayIcon(HWND mainWindow, HINSTANCE hInstance, TRCONTEXT* context) {
  NOTIFYICONDATA& icon = context->ownIcon;
  icon.cbSize = sizeof(NOTIFYICONDATA);
  icon.hWnd = mainWindow;
  icon.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(101));
  icon.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
  icon.uVersion = NOTIFYICON_VERSION_4;
  icon.uID = 1; // Reserved; hidden-window IDs start at 2
  icon.uCallbackMessage = WM_OURICON;
  strcpy_s(icon.szTip, "Traymond");
  Shell_NotifyIcon(NIM_ADD, &icon);
  Shell_NotifyIcon(NIM_SETVERSION, &icon);
}

// Creates the tray icon right-click menu.
void createTrayMenu(TRCONTEXT* context) {
  const UI_TEXT& text = uiText(context);
  context->trayMenu = CreatePopupMenu();
  AppendMenuW(context->trayMenu,
    MF_STRING | (isAutoStartEnabled() ? MF_CHECKED : MF_UNCHECKED),
    AUTOSTART_ID, text.autostart);
  AppendMenuW(context->trayMenu, MF_STRING, LANGUAGE_ID, text.language);
  AppendMenuW(context->trayMenu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(context->trayMenu, MF_STRING, SHOW_ALL_ID, text.restoreAll);
  AppendMenuW(context->trayMenu, MF_STRING, EXIT_ID, text.exit);
}

void refreshTrayMenuText(TRCONTEXT* context) {
  const UI_TEXT& text = uiText(context);
  ModifyMenuW(context->trayMenu, AUTOSTART_ID,
    MF_BYCOMMAND | MF_STRING | (isAutoStartEnabled() ? MF_CHECKED : MF_UNCHECKED),
    AUTOSTART_ID, text.autostart);
  ModifyMenuW(context->trayMenu, LANGUAGE_ID, MF_BYCOMMAND | MF_STRING,
    LANGUAGE_ID, text.language);
  ModifyMenuW(context->trayMenu, SHOW_ALL_ID, MF_BYCOMMAND | MF_STRING,
    SHOW_ALL_ID, text.restoreAll);
  ModifyMenuW(context->trayMenu, EXIT_ID, MF_BYCOMMAND | MF_STRING,
    EXIT_ID, text.exit);
}

// Shows all hidden windows.
void showAllWindows(TRCONTEXT *context) {
  for (int i = 0; i < context->iconIndex; i++) {
    restoreHiddenWindow(context, i, false);
  }
  save(context);
  context->iconIndex = 0;
}

void exitApp() {
  PostQuitMessage(0);
}

// Creates and reads the save file to restore hidden windows in case of unexpected termination.
void startup(TRCONTEXT *context) {
  if ((saveFile = CreateFile(g_datFilePath, GENERIC_READ | GENERIC_WRITE,
        0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)) == INVALID_HANDLE_VALUE) {
    MessageBox(NULL, "Error! Traymond could not create a save file.", "Traymond",
      MB_OK | MB_ICONERROR);
    exitApp();
  }
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    DWORD numbytes;
    DWORD fileSize = GetFileSize(saveFile, NULL);
    if (!fileSize) return;

    FILETIME saveFileWriteTime;
    GetFileTime(saveFile, NULL, NULL, &saveFileWriteTime);
    uint64_t writeTime = ((uint64_t)saveFileWriteTime.dwHighDateTime << 32 |
      (uint64_t)saveFileWriteTime.dwLowDateTime) / 10000;
    GetSystemTimeAsFileTime(&saveFileWriteTime);
    writeTime = (((uint64_t)saveFileWriteTime.dwHighDateTime << 32 |
      (uint64_t)saveFileWriteTime.dwLowDateTime) / 10000) - writeTime;
    if (GetTickCount64() < writeTime) return;

    std::vector<char> contents(fileSize);
    ReadFile(saveFile, contents.data(), fileSize, &numbytes, NULL);
    char handle[10] = {};
    int index = 0;
    for (size_t i = 0; i < fileSize; i++) {
      if (contents[i] != ',') {
        handle[index++] = contents[i];
      } else {
        index = 0;
        minimizeToTray(context, std::stoi(std::string(handle)));
        memset(handle, 0, sizeof(handle));
      }
    }
    std::string msg = "Traymond had previously been terminated unexpectedly.\n\nRestored " +
      std::to_string(context->iconIndex) +
      (context->iconIndex > 1 ? " icons." : " icon.");
    MessageBox(NULL, msg.c_str(), "Traymond", MB_OK);
  }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
  TRCONTEXT* context = reinterpret_cast<TRCONTEXT*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));

  // Re-add all tray icons when the taskbar is recreated (explorer crash/restart).
  if (uMsg == g_taskbarCreatedMsg && context) {
    Shell_NotifyIcon(NIM_ADD, &context->ownIcon);
    Shell_NotifyIcon(NIM_SETVERSION, &context->ownIcon);
    for (int i = 0; i < context->iconIndex; i++) {
      Shell_NotifyIcon(NIM_ADD, &context->icons[i].icon);
      Shell_NotifyIcon(NIM_SETVERSION, &context->icons[i].icon);
    }
    return 0;
  }

  POINT pt;
  switch (uMsg) {
  case WM_ICON:
    // NIN_SELECT/NIN_KEYSELECT: activation via keyboard (Enter/Space).
    if (LOWORD(lParam) == WM_LBUTTONDBLCLK ||
        LOWORD(lParam) == NIN_SELECT ||
        LOWORD(lParam) == NIN_KEYSELECT)
      showWindow(context, trayCallbackIconId(wParam, lParam));
    break;
  case WM_OURICON:
    if (LOWORD(lParam) == WM_RBUTTONUP) {
      // Sync checkmark with actual task scheduler state before showing.
      CheckMenuItem(context->trayMenu, AUTOSTART_ID,
        MF_BYCOMMAND | (isAutoStartEnabled() ? MF_CHECKED : MF_UNCHECKED));
      refreshTrayMenuText(context);
      SetForegroundWindow(hwnd);
      GetCursorPos(&pt);
      TrackPopupMenuEx(context->trayMenu,
        (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN) | TPM_BOTTOMALIGN,
        pt.x, pt.y, hwnd, NULL);
    }
    break;
  case WM_COMMAND:
    if (HIWORD(wParam) == 0) {
      switch (LOWORD(wParam)) {
      case SHOW_ALL_ID:
        showAllWindows(context);
        break;
      case LANGUAGE_ID:
        context->chineseUi = !context->chineseUi;
        saveChineseUi(context->chineseUi);
        refreshTrayMenuText(context);
        break;
      case EXIT_ID:
        exitApp();
        break;
      case AUTOSTART_ID:
        if (isAutoStartEnabled()) {
          if (!disableAutoStart())
            MessageBox(NULL, "Failed to disable auto-start.", "Traymond",
              MB_OK | MB_ICONERROR);
        } else {
          if (!enableAutoStart())
            MessageBox(NULL, "Failed to enable auto-start.", "Traymond",
              MB_OK | MB_ICONERROR);
        }
        refreshTrayMenuText(context);
        break;
      }
    }
    break;
  case WM_TIMER:
    if (wParam == CLEANUP_TIMER_ID)
      cleanupSelfShownWindows(context);
    else if (wParam == DELETE_RETRY_TIMER_ID)
      retryTrayIconDeletions(hwnd);
    break;
  case WM_HOTKEY:
    minimizeToTray(context, NULL);
    break;
  default:
    return DefWindowProc(hwnd, uMsg, wParam, lParam);
  }
  return 0;
}

#pragma warning(push)
#pragma warning(disable : 4100)
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd) {
#pragma warning(pop)

  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

  // Build absolute path for the save file so it's always next to the exe,
  // regardless of the current working directory (critical for Task Scheduler launch).
  GetModuleFileNameA(NULL, g_datFilePath, MAX_PATH);
  char* lastSlash = strrchr(g_datFilePath, '\\');
  if (lastSlash) strcpy_s(lastSlash + 1, MAX_PATH - (lastSlash + 1 - g_datFilePath), "traymond.dat");
  else strcpy_s(g_datFilePath, "traymond.dat");

  g_taskbarCreatedMsg = RegisterWindowMessage(TEXT("TaskbarCreated"));

  TRCONTEXT context = {};
  context.nextIconId = 1; // 1 is reserved for Traymond's own icon; hidden windows start at 2
  context.chineseUi = loadChineseUi();

  // Mutex to allow only one instance
  const char szUniqueNamedMutex[] = "traymond_mutex";
  HANDLE mutex = CreateMutex(NULL, TRUE, szUniqueNamedMutex);
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    MessageBox(NULL, "Error! Another instance of Traymond is already running.",
      "Traymond", MB_OK | MB_ICONERROR);
    CoUninitialize();
    return 1;
  }

  BOOL bRet;
  MSG msg;

  const char CLASS_NAME[] = "Traymond";
  WNDCLASS wc = {};
  wc.lpfnWndProc = WindowProc;
  wc.hInstance = hInstance;
  wc.lpszClassName = CLASS_NAME;
  if (!RegisterClass(&wc)) { CoUninitialize(); return 1; }

  context.mainWindow = CreateWindow(CLASS_NAME, NULL, NULL, 0, 0, 0, 0,
    HWND_MESSAGE, NULL, hInstance, NULL);
  if (!context.mainWindow) { CoUninitialize(); return 1; }

  SetWindowLongPtr(context.mainWindow, GWLP_USERDATA, reinterpret_cast<LONG>(&context));

  if (!RegisterHotKey(context.mainWindow, 0, MOD_KEY | MOD_NOREPEAT, TRAY_KEY)) {
    MessageBox(NULL, "Error! Could not register the hotkey.", "Traymond",
      MB_OK | MB_ICONERROR);
    CoUninitialize();
    return 1;
  }

  createTrayIcon(context.mainWindow, hInstance, &context);
  createTrayMenu(&context);
  startup(&context);
  // Watch for hidden windows that become visible on their own, so their
  // tray icon is removed instead of lingering in the tray.
  SetTimer(context.mainWindow, CLEANUP_TIMER_ID, CLEANUP_TIMER_INTERVAL_MS, NULL);

  while ((bRet = GetMessage(&msg, 0, 0, 0)) != 0) {
    if (bRet != -1) DispatchMessage(&msg);
  }

  showAllWindows(&context);
  Shell_NotifyIcon(NIM_DELETE, &context.ownIcon);
  ReleaseMutex(mutex);
  CloseHandle(mutex);
  CloseHandle(saveFile);
  DestroyMenu(context.trayMenu);
  DestroyWindow(context.mainWindow);
  DeleteFile(g_datFilePath);
  UnregisterHotKey(context.mainWindow, 0);
  CoUninitialize();
  return msg.wParam;
}
