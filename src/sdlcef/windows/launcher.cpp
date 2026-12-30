#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#include "launcher_refresh.h"
#include "client_destination.h"
#include "demo_open.h"
namespace {
struct Lock {
  HANDLE handle=INVALID_HANDLE_VALUE;
  ~Lock(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}
  bool Open(const std::filesystem::path& p){if(!Production::NoLinks(p))return false;handle=CreateFileW(p.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);return handle!=INVALID_HANDLE_VALUE;}
};
int Failure(const wchar_t* text){MessageBoxW(nullptr,text,L"Qrazy",MB_OK|MB_ICONERROR);return 1;}
bool InstallWithProgress(const std::filesystem::path& root, std::string& output) {
  const HRESULT initialized=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
  IProgressDialog* dialog=nullptr;
  if(SUCCEEDED(initialized)&&SUCCEEDED(CoCreateInstance(CLSID_ProgressDialog,nullptr,
      CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))) {
    dialog->SetTitle(L"Qrazy update");
    dialog->SetLine(1,L"Installing and verifying the Qrazy update...",FALSE,nullptr);
    dialog->SetLine(2,L"Please wait before reopening Qrazy.",FALSE,nullptr);
    dialog->StartProgressDialog(nullptr,nullptr,PROGDLG_NOTIME|PROGDLG_NOCANCEL|PROGDLG_MARQUEEPROGRESS,nullptr);
  }
  const bool installed=Production::Helper(root,L"install",output);
  if(dialog){dialog->StopProgressDialog();dialog->Release();}
  if(SUCCEEDED(initialized))CoUninitialize();
  return installed;
}
bool SandboxRead(const std::filesystem::path& runtime) {
  if(!Production::NoLinks(runtime))return false;
  PSECURITY_DESCRIPTOR security=nullptr;PACL old_acl=nullptr,new_acl=nullptr;
  if(GetNamedSecurityInfoW(runtime.c_str(),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,nullptr,nullptr,&old_acl,nullptr,&security)!=ERROR_SUCCESS)return false;
  PSID packages=nullptr,restricted=nullptr;bool ok=ConvertStringSidToSidW(L"S-1-15-2-1",&packages)&&ConvertStringSidToSidW(L"S-1-15-2-2",&restricted);
  if(ok){EXPLICIT_ACCESSW grants[2]{};for(int i=0;i<2;++i){grants[i].grfAccessPermissions=FILE_GENERIC_READ|FILE_GENERIC_EXECUTE;grants[i].grfAccessMode=GRANT_ACCESS;grants[i].grfInheritance=SUB_CONTAINERS_AND_OBJECTS_INHERIT;grants[i].Trustee.TrusteeForm=TRUSTEE_IS_SID;grants[i].Trustee.TrusteeType=TRUSTEE_IS_GROUP;grants[i].Trustee.ptstrName=static_cast<LPWSTR>(i?restricted:packages);}
    ok=SetEntriesInAclW(2,grants,old_acl,&new_acl)==ERROR_SUCCESS&&SetNamedSecurityInfoW(const_cast<LPWSTR>(runtime.c_str()),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,nullptr,nullptr,new_acl,nullptr)==ERROR_SUCCESS;
  }if(new_acl)LocalFree(new_acl);if(packages)LocalFree(packages);if(restricted)LocalFree(restricted);LocalFree(security);return ok;
}
}
static void PreferHighPerformanceGpu(const std::wstring& executable) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER,
      L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0,
      KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
  DWORD type = 0, bytes = 0;
  const LSTATUS existing = RegQueryValueExW(key, executable.c_str(), nullptr, &type, nullptr, &bytes);
  std::wstring preference;
  bool writable = existing == ERROR_FILE_NOT_FOUND;
  if (existing == ERROR_SUCCESS && type == REG_SZ && bytes <= 65536 && bytes % sizeof(wchar_t) == 0) {
    std::vector<wchar_t> data(bytes / sizeof(wchar_t) + 1, L'\0');
    DWORD readBytes = bytes;
    if (RegQueryValueExW(key, executable.c_str(), nullptr, &type,
        reinterpret_cast<BYTE*>(data.data()), &readBytes) == ERROR_SUCCESS && type == REG_SZ) {
      preference.assign(data.data());
      writable = true;
      size_t start = 0;
      while (start < preference.size()) {
        const size_t end = preference.find(L';', start);
        const std::wstring field = preference.substr(start, end == std::wstring::npos ? end : end - start);
        if (field.compare(0, 14, L"GpuPreference=") == 0) {
          if (field == L"GpuPreference=0" || field == L"GpuPreference=1") preference.replace(start, field.size(), L"GpuPreference=2");
          // Preserve high performance and unknown future preference values.
          else writable = false;
          break;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
      }
    }
  }
  if (writable) {
    if (preference.find(L"GpuPreference=") == std::wstring::npos) {
      if (!preference.empty() && preference.back() != L';') preference += L';';
      preference += L"GpuPreference=2;";
    }
    RegSetValueExW(key, executable.c_str(), 0, REG_SZ,
        reinterpret_cast<const BYTE*>(preference.c_str()),
        static_cast<DWORD>((preference.size() + 1) * sizeof(wchar_t)));
  }
  RegCloseKey(key);
}

int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR command,int) {
  wchar_t name[32768];DWORD n=GetModuleFileNameW(nullptr,name,32768);if(!n||n>=32768)return 2;
  auto root=std::filesystem::path(name).parent_path();
  // A double-clicked demo goes to the client that is already open. It never starts one.
  if(const auto demo=DemoOpen::Argument(GetCommandLineW());!demo.empty()){
    if(DemoOpen::Send(root.wstring(),demo))return 0;
    Lock running;const bool closed=running.Open(root/L"install.lock");
    MessageBoxW(nullptr,closed?L"Start Qrazy first, then open the demo again.":L"Qrazy is busy or still starting. Open the demo again in a moment.",L"Qrazy",MB_OK|MB_ICONINFORMATION|MB_SETFOREGROUND);
    return 1;
  }
  bool local=false;if(!QrazyDestination::ParseLaunch(command?command:L"",local))return 2;
  Production::CleanEnvironment();
  Lock installation;if(!installation.Open(root/L"install.lock"))return Failure(L"Qrazy is already running, or an update is in progress. Close it normally before trying again.");
  auto profile=root/QrazyDestination::Profile(local);std::error_code error;std::filesystem::create_directories(profile,error);if(error||!Production::NoLinks(profile))return Failure(L"The Qrazy profile folder is unavailable.");
  std::string output;
  {Lock host,worker;if(!host.Open(profile/L"host.lock")||!worker.Open(profile/L"desktop-worker.lock"))return Failure(L"Close the running Qrazy client before starting this copy.");
  }
  DemoOpen::Register(root.wstring());
  auto runtime=root/L"runtime";auto exe=runtime/L"Qrazy.exe";
  if(!SandboxRead(runtime))return Failure(L"Qrazy could not prepare sandbox read access for its public runtime files.");
  PreferHighPerformanceGpu(std::filesystem::path(name).wstring());PreferHighPerformanceGpu(exe.wstring());
  SetEnvironmentVariableW(L"SHIM_MCCOMPAT",L"0x800000001");
  if(!SetEnvironmentVariableW(L"QRAZY_SDLCEF_ROOT",root.c_str())||
     !SetEnvironmentVariableW(QrazyDestination::LocalhostMarker,local?L"1":L"0"))return 2;
  DWORD code;
  do {
  auto cmd=Production::Quote(exe.wstring());STARTUPINFOW startup{};startup.cb=sizeof(startup);PROCESS_INFORMATION process{};
  if(!CreateProcessW(exe.c_str(),cmd.data(),nullptr,nullptr,FALSE,0,nullptr,runtime.c_str(),&startup,&process))return Failure(L"Unable to start the verified Qrazy runtime.");
  CloseHandle(process.hThread);WaitForSingleObject(process.hProcess,INFINITE);code=1;GetExitCodeProcess(process.hProcess,&code);CloseHandle(process.hProcess);
  } while(code==Production::RestartExit);
#ifdef QRAZY_STAGE0
  if(code==Production::InstallExit)return 2;
#endif
  if(code==Production::InstallExit){Lock host,worker;if(!host.Open(profile/L"host.lock")||!worker.Open(profile/L"desktop-worker.lock"))return Failure(L"Update refused because a Qrazy process still owns the profile. Close it normally and try again.");
    output.clear();if(!InstallWithProgress(root,output)) {
      std::wstring text=L"Update installation failed. Keep the folder intact for recovery on your next manual launch.";
      auto at=output.find("\"reason\":\"");
      if(at!=std::string::npos){auto from=at+10,to=output.find('"',from);if(to!=std::string::npos&&to>from&&to-from<=160){
        std::wstring reason;for(auto c:output.substr(from,to-from))reason.push_back(static_cast<unsigned char>(c)<128?static_cast<wchar_t>(c):L'?');
        text+=L"\n\nReason: "+reason;}}
      return Failure(text.c_str());
    }
    Production::RefreshLauncher(root,runtime);
    MessageBoxW(nullptr,L"Update installed. Open Qrazy manually.",L"Qrazy",MB_OK|MB_ICONINFORMATION);return 0;
  }
  return static_cast<int>(code);
}
