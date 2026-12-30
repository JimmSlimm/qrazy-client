#pragma once
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <cwchar>
#include <string>
#include <string_view>

/* A .qdemo double-clicked in Explorer. Windows starts the launcher with the file; the launcher sends the
   path to the client that is already open (Send) and quits. The client receives it in a message-only
   window named after its installation folder (Inbox). */
namespace DemoOpen {
inline constexpr wchar_t WindowClass[] = L"QrazyDemoInbox";
inline constexpr ULONG_PTR Message = 0x51444d4f; // "QDMO"
inline constexpr std::size_t MaxPath = 32767;

inline bool IsDemo(std::wstring_view path) {
  constexpr std::wstring_view extension = L".qdemo";
  return path.size() > extension.size() && path.size() <= MaxPath &&
      _wcsnicmp(path.data() + path.size() - extension.size(), extension.data(), extension.size()) == 0;
}
/* The one file on the launcher's command line as a full path; empty for any other launch. */
inline std::wstring Argument(const wchar_t* command_line) {
  int count = 0;
  LPWSTR* list = CommandLineToArgvW(command_line, &count);
  std::wstring path;
  if (list && count == 2 && IsDemo(list[1])) {
    wchar_t full[MaxPath + 1];
    const DWORD size = GetFullPathNameW(list[1], MaxPath + 1, full, nullptr);
    if (size && size <= MaxPath) path = full;
  }
  if (list) LocalFree(list);
  return path;
}
inline bool Send(const std::wstring& root, const std::wstring& path) {
  const HWND inbox = FindWindowExW(HWND_MESSAGE, nullptr, WindowClass, root.c_str());
  if (!inbox) return false;
  DWORD process = 0;
  GetWindowThreadProcessId(inbox, &process);
  AllowSetForegroundWindow(process); // only the program the user just started may pass the foreground on
  COPYDATASTRUCT data{Message, static_cast<DWORD>(path.size() * sizeof(wchar_t)), const_cast<wchar_t*>(path.data())};
  DWORD_PTR taken = 0;
  return SendMessageTimeoutW(inbox, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 5000, &taken) && taken;
}

/* Lives on the client's main thread, whose event loop already dispatches window messages. */
class Inbox {
  HWND window_ = nullptr;
  std::wstring path_;
  static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* self = reinterpret_cast<Inbox*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message != WM_COPYDATA || !self) return DefWindowProcW(window, message, w, l);
    const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(l);
    if (!data || data->dwData != Message || !data->lpData || data->cbData % sizeof(wchar_t)) return FALSE;
    const std::wstring_view path(static_cast<const wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
    if (!IsDemo(path) || path.find(L'\0') != path.npos) return FALSE;
    self->path_ = path;
    return TRUE;
  }
 public:
  ~Inbox() { Stop(); }
  bool Start(const std::wstring& root) {
    WNDCLASSW type{};
    type.lpfnWndProc = Proc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = WindowClass;
    RegisterClassW(&type);
    window_ = CreateWindowExW(0, WindowClass, root.c_str(), 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, type.hInstance, nullptr);
    if (window_) SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    return window_ != nullptr;
  }
  void Stop() { if (window_) DestroyWindow(window_); window_ = nullptr; }
  bool Ready() const { return !path_.empty(); }
  std::wstring Take() { std::wstring path; path.swap(path_); return path; }
};

/* Registers .qdemo for this Windows user. The launcher does it on every start, so in-app updates bring it
   too. Only the installed copy: loose and test copies must never take the file type over.
   The uninstaller removes the same keys (installer.nsi). */
inline std::wstring ReadText(const wchar_t* key, const wchar_t* name) {
  wchar_t text[MaxPath + 1];
  DWORD bytes = sizeof text;
  return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, text, &bytes) == ERROR_SUCCESS ? std::wstring(text) : std::wstring();
}
inline bool WriteText(const wchar_t* key, const wchar_t* name, const std::wstring& text) {
  if (ReadText(key, name) == text) return false;
  return RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, text.c_str(), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
inline void Register(const std::wstring& root) {
  const std::wstring installed = ReadText(L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Qrazy", L"InstallLocation");
  if (installed.empty() || _wcsicmp(installed.c_str(), root.c_str()) != 0) return;
  const std::wstring program = L"\"" + root + L"\\Qrazy.exe\"";
  bool changed = WriteText(L"Software\\Classes\\Qrazy.Demo", nullptr, L"Qrazy demo");
  changed |= WriteText(L"Software\\Classes\\Qrazy.Demo\\DefaultIcon", nullptr, program + L",0");
  changed |= WriteText(L"Software\\Classes\\Qrazy.Demo\\shell\\open\\command", nullptr, program + L" \"%1\"");
  if (ReadText(L"Software\\Classes\\.qdemo", nullptr).empty()) changed |= WriteText(L"Software\\Classes\\.qdemo", nullptr, L"Qrazy.Demo");
  if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
}
