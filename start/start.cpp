// start.cpp : Start menu translucency plugin - injector / resident watcher.
//
// Two run modes (automatically determined by the location of the exe itself):
//   1. Startup copy (TranslucentSM.exe): stays resident after login, watches for every
//      (re)start of StartMenuExperienceHost.exe and automatically injects StartTAP.dll -
//      after restarting File Explorer / ending the Start menu process in Task Manager, the
//      effect recovers on its own, no manual re-run needed (the same persistent logic as
//      ExplorerBlurMica registering into explorer).
//   2. Manual run (start.exe in the tool directory): refresh the auto-start deployment +
//      bring up the watcher + ensure the current Start menu has been injected, then exits.
//      Repeated injection is prevented by a "module check + registry fingerprint" double guard.

#include <iostream>
#include <array>
#include <cstdio>
#include <cstdarg>
#include <fstream>
#include <windows.h>
#include <tlhelp32.h>
#include <sddl.h>
#include <aclapi.h>
#include <Shlobj.h>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "resource.h"

PSECURITY_DESCRIPTOR sd = nullptr, sdFile = nullptr;

bool RegistryGrantAll(HKEY hKey)
{
	bool bResult = false;

	DWORD ok = 0;
	const TCHAR* szSD =
		TEXT("D:")                          // Discretionary ACL
		TEXT("(A;OICI;KR;;;S-1-5-12)")      // NT AUTHORITY\RESTRICTED
		TEXT("(A;OICI;KA;;;S-1-5-18)")      // NT AUTHORITY\SYSTEM
		TEXT("(A;OICI;KA;;;S-1-5-32-545)")  // BUILTIN\Users
		TEXT("(A;OICI;KA;;;S-1-5-32-544)")  // BUILTIN\Administrators
		TEXT("(A;OICI;KA;;;S-1-15-2-1)");   // APPLICATION PACKAGE AUTHORITY\ALL APPLICATION PACKAGES

	if (ConvertStringSecurityDescriptorToSecurityDescriptor((LPCTSTR)szSD, SDDL_REVISION_1, &sd, 0))
	{
		auto result = RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, sd);
		if (ERROR_SUCCESS == result)
			bResult = true;
		else
			SetLastError(result);
		// Free the memory allocated for the SECURITY_DESCRIPTOR.
		LocalFree(sd);
	}
	return bResult;
}

int FileGrantAll(LPCWSTR file)
{
	const TCHAR* szSD =
		TEXT("D:AI")                          // Discretionary ACL
		TEXT("(A;OICI;0x1200a9;;;AC)")
		TEXT("(A;OICIID;FA;;;BA)")
		TEXT("(A;OICIID;FA;;;SY)")
		TEXT("(A;OICIID;0x1200a9;;;BU)")
		TEXT("(A;ID;0x1301bf;;;AU)")
		TEXT("(A;OICIIOID;SDGXGWGR;;;AU)");
	if (ConvertStringSecurityDescriptorToSecurityDescriptor((LPCTSTR)szSD, SDDL_REVISION_1, &sdFile, 0))
	{
		SetFileSecurity(file, DACL_SECURITY_INFORMATION, sdFile);
	}
	return 1;
}

int CreateDwords(HKEY subKey, LPCWSTR value, DWORD defVal)
{
	DWORD dwSize = sizeof(DWORD);
	if (ERROR_FILE_NOT_FOUND == RegGetValue(HKEY_CURRENT_USER, L"Software\\TranslucentSM", value, RRF_RT_DWORD, NULL, NULL, &dwSize))
	{
		return RegSetValueEx(subKey, value, 0, REG_DWORD, (const BYTE*)&defVal, sizeof(defVal));
	}
	return -1;
}

// ==================== XAML Diagnostics injection ====================

typedef HRESULT(*InitializeXamlDiagnosticsExProto)(_In_ LPCWSTR endPointName, _In_ DWORD pid, _In_opt_ LPCWSTR wszDllXamlDiagnostics, _In_ LPCWSTR wszTAPDllName, _In_opt_ CLSID tapClsid, _In_ LPCWSTR wszInitializationData);
static InitializeXamlDiagnosticsExProto g_initFn = nullptr;
// TAP CLSID, consistent with DllGetClassObject in StartTAP/dllmain.cpp
static constexpr CLSID kTapClsid = { 0x36162bd3, 0x3531, 0x4131, { 0x9b, 0x8b, 0x7f, 0xb1, 0xa9, 0x91, 0xef, 0x51 } };
static constexpr wchar_t kStartHostName[] = L"StartMenuExperienceHost.exe";
static constexpr wchar_t kStartupDllName[] = L"StartTAP.dll";

static bool LoadInitFn()
{
	g_initFn = (InitializeXamlDiagnosticsExProto)GetProcAddress(LoadLibraryEx(L"Windows.UI.Xaml.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32), "InitializeXamlDiagnosticsEx");
	return g_initFn != nullptr;
}

// ==================== Logging (same file as TAP: %TEMP%\TranslucentSM.log) ====================

static void ExeLog(const wchar_t* fmt, ...)
{
	wchar_t msg[384];
	va_list args;
	va_start(args, fmt);
	_vsnwprintf_s(msg, _TRUNCATE, fmt, args);
	va_end(args);

	wchar_t dir[MAX_PATH];
	if (GetTempPathW(MAX_PATH, dir) == 0) return;
	wchar_t path[MAX_PATH];
	swprintf_s(path, L"%sTranslucentSM.log", dir);
	HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return;
	wchar_t line[512];
	SYSTEMTIME st;
	GetLocalTime(&st);
	int n = swprintf_s(line, L"[%02u:%02u:%02u.%03u] [exe] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
	DWORD written = 0;
	if (n > 0) WriteFile(h, line, (DWORD)(n * sizeof(wchar_t)), &written, nullptr);
	CloseHandle(h);
}

// ==================== Process helpers ====================

// Enumerate all PIDs of the target process; returns false = snapshot creation failed (do not clear existing state at this point, to avoid false-redo injection)
static bool FindHostPids(const std::wstring& hostName, std::vector<DWORD>& out)
{
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return false;
	PROCESSENTRY32W entry;
	entry.dwSize = sizeof(PROCESSENTRY32W);
	if (Process32FirstW(snapshot, &entry) == TRUE)
	{
		do
		{
			if (_wcsicmp(entry.szExeFile, hostName.c_str()) == 0)
				out.push_back(entry.th32ProcessID);
		} while (Process32NextW(snapshot, &entry) == TRUE);
	}
	CloseHandle(snapshot);
	return true;
}

// Whether the target process already has the TAP DLL loaded (prevents duplicate injection);
// when enumeration fails, treat it as not loaded, and let the registry fingerprint fallback decide
static bool IsTapLoadedInPid(DWORD pid, const std::wstring& dllName, const wchar_t* expectedPath = nullptr)
{
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
	if (snapshot == INVALID_HANDLE_VALUE) return false;
	bool found = false;
	MODULEENTRY32W me;
	me.dwSize = sizeof(MODULEENTRY32W);
	if (Module32FirstW(snapshot, &me) == TRUE)
	{
		do
		{
			if (_wcsicmp(me.szModule, dllName.c_str()) == 0 &&
				(!expectedPath || _wcsicmp(me.szExePath, expectedPath) == 0))
			{
				found = true;
				break;
			}
		} while (Module32NextW(snapshot, &me) == TRUE);
	}
	CloseHandle(snapshot);
	return found;
}

static bool PidAlive(DWORD pid)
{
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!h) return false;
	DWORD code = 0;
	bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
	CloseHandle(h);
	return alive;
}

struct HandleCloser
{
	void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using ScopedHandle = std::unique_ptr<void, HandleCloser>;

static bool ReadProcessUser(HANDLE process, PSID sid)
{
	HANDLE rawToken = nullptr;
	if (!OpenProcessToken(process, TOKEN_QUERY, &rawToken)) return false;
	ScopedHandle token(rawToken);
	alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
	DWORD size = sizeof(data);
	return GetTokenInformation(token.get(), TokenUser, data, size, &size) &&
		CopySid(SECURITY_MAX_SID_SIZE, sid, reinterpret_cast<TOKEN_USER*>(data)->User.Sid);
}

static ScopedHandle OpenOwnProcess(DWORD pid, DWORD access)
{
	DWORD ownSession = 0, targetSession = 0;
	if (!ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) ||
		!ProcessIdToSessionId(pid, &targetSession) || ownSession != targetSession)
		return {};

	ScopedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | access, FALSE, pid));
	alignas(DWORD) BYTE ownUser[SECURITY_MAX_SID_SIZE], targetUser[SECURITY_MAX_SID_SIZE];
	if (!process || !ReadProcessUser(GetCurrentProcess(), ownUser) ||
		!ReadProcessUser(process.get(), targetUser) || !EqualSid(ownUser, targetUser))
		return {};
	return process;
}

// ==================== Injection (with retry and duplicate-injection guard) ====================

static HRESULT InjectOnce(DWORD pid, const std::wstring& dllPath)
{
	return g_initFn(L"VisualDiagConnection1", pid, NULL, dllPath.c_str(), kTapClsid, L"");
}

static bool InjectWithRetry(DWORD pid, const std::wstring& dllPath)
{
	for (int attempt = 0; attempt < 8; attempt++)
	{
		if (!PidAlive(pid)) return false;   // host process disappeared during startup
		HRESULT hr = InjectOnce(pid, dllPath);
		if (SUCCEEDED(hr)) return true;
		if (attempt == 0)
			ExeLog(L"inject PID %lu hr=0x%08X, retrying...", pid, (unsigned long)(hr & 0xFFFFFFFF));
		Sleep(750);
	}
	return false;
}

// Registry fingerprint: LastInjectedPid + LastInjectTime (QWORD FILETIME).
// Used for mutual acknowledgment between the manual injector and the watcher, to prevent double injection on systems
// where module enumeration fails (most systems have readable modules, so this is only a fallback).
static void RememberInjectedPid(DWORD pid)
{
	HKEY k = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"SOFTWARE\\TranslucentSM", 0, nullptr,
		REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
	DWORD p = pid;
	ULONGLONG ft = 0;
	GetSystemTimeAsFileTime(reinterpret_cast<FILETIME*>(&ft));
	RegSetValueExW(k, L"LastInjectedPid", 0, REG_DWORD, (const BYTE*)&p, sizeof(p));
	RegSetValueExW(k, L"LastInjectTime", 0, REG_QWORD, (const BYTE*)&ft, sizeof(ft));
	RegCloseKey(k);
}

static bool RecentlyInjectedByOther(DWORD pid)
{
	DWORD savedPid = 0, sz = sizeof(savedPid);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TranslucentSM", L"LastInjectedPid", RRF_RT_DWORD, nullptr, &savedPid, &sz) != ERROR_SUCCESS)
		return false;
	if (savedPid != pid) return false;
	ULONGLONG ft = 0;
	DWORD szq = sizeof(ft);
	if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\TranslucentSM", L"LastInjectTime", RRF_RT_QWORD, nullptr, &ft, &szq) != ERROR_SUCCESS)
		return false;
	ULARGE_INTEGER now{}, then{};
	GetSystemTimeAsFileTime(reinterpret_cast<FILETIME*>(&now.QuadPart));
	then.QuadPart = ft;
	// 10 minutes is considered fresh (the host process's PID is unlikely to be reused within that window)
	return (now.QuadPart - then.QuadPart) < 10ULL * 60 * 10000000;
}

// Return value: 1 = newly injected, 2 = already injected (module/registry evidence), 0 = failed
static int EnsureInjectedPid(DWORD pid, const std::wstring& dllPath, const std::wstring& dllName)
{
	if (IsTapLoadedInPid(pid, dllName)) return 2;
	if (RecentlyInjectedByOther(pid)) return 2;
	if (InjectWithRetry(pid, dllPath))
	{
		RememberInjectedPid(pid);
		return 1;
	}
	return 0;
}

// ==================== Auto-start deployment (Startup self-copy, original logic kept) ====================

static std::wstring GetStartupDir()
{
	wchar_t appdata[MAX_PATH] = {};
	if (FAILED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, SHGFP_TYPE_CURRENT, appdata)))
		return L"";
	return std::wstring(appdata) + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup";
}

static std::wstring GetStartupExePath() { return GetStartupDir() + L"\\TranslucentSM.exe"; }
static std::wstring GetStartupDllPath() { return GetStartupDir() + L"\\StartTAP.dll"; }

static bool IsRunningFromStartup()
{
	wchar_t self[MAX_PATH] = {};
	GetModuleFileNameW(NULL, self, MAX_PATH);
	return _wcsicmp(self, GetStartupExePath().c_str()) == 0;
}

static std::wstring GetSelfDir()
{
	wchar_t self[MAX_PATH] = {};
	GetModuleFileNameW(NULL, self, MAX_PATH);
	std::wstring path(self);
	return path.substr(0, path.find_last_of(L'\\') + 1);
}

// Copy a single file; skip if source == target; if target is in use (a running copy), delete then retry
static bool CopyOne(const std::wstring& src, const std::wstring& dst)
{
	if (_wcsicmp(src.c_str(), dst.c_str()) == 0) return true;
	if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
	DeleteFileW(dst.c_str());
	return CopyFileW(src.c_str(), dst.c_str(), FALSE) != 0;
}

static bool InstallAutostart()
{
	std::wstring dir = GetStartupDir();
	if (dir.empty()) return false;
	CreateDirectoryW(dir.c_str(), nullptr);

	wchar_t self[MAX_PATH] = {};
	GetModuleFileNameW(NULL, self, MAX_PATH);
	std::wstring selfPath(self);
	std::wstring srcDll = GetSelfDir() + L"StartTAP.dll";

	bool ok = CopyOne(selfPath, GetStartupExePath());
	if (GetFileAttributesW(srcDll.c_str()) != INVALID_FILE_ATTRIBUTES)
		ok = CopyOne(srcDll, GetStartupDllPath()) && ok;

	// Clean up the old VBS approach (migration)
	DeleteFileW((dir + L"\\TranslucentSM.vbs").c_str());
	return ok;
}

// Show a prompt when double-clicked; only print to console when run in a terminal; fully silent when booting (launched from Startup)
static bool g_attachedConsole = false;
static void Notify(const wchar_t* msg)
{
	if (g_attachedConsole || IsRunningFromStartup()) return;
	MessageBoxW(NULL, msg, L"TranslucentSM", MB_OK | MB_ICONINFORMATION);
}

// ==================== Resident watcher ====================

static const wchar_t* kWatcherMutex = L"Local\\TranslucentSM.Watcher";

static bool WatcherRunning()
{
	HANDLE m = CreateMutexW(nullptr, FALSE, kWatcherMutex);
	if (!m) return false;
	bool exists = (GetLastError() == ERROR_ALREADY_EXISTS);
	CloseHandle(m);
	return exists;
}

// End the old watcher (the Startup copy) before refreshing the auto-start files; skip when running from the Startup directory itself
static bool KillStartupWatcher()
{
	if (IsRunningFromStartup()) return false;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) return false;
	PROCESSENTRY32W entry;
	entry.dwSize = sizeof(PROCESSENTRY32W);
	std::vector<DWORD> victims;
	if (Process32FirstW(snapshot, &entry) == TRUE)
	{
		do
		{
			if (_wcsicmp(entry.szExeFile, L"TranslucentSM.exe") == 0 && entry.th32ProcessID != GetCurrentProcessId())
				victims.push_back(entry.th32ProcessID);
		} while (Process32NextW(snapshot, &entry) == TRUE);
	}
	CloseHandle(snapshot);

	const auto startupExe = GetStartupExePath();
	for (DWORD pid : victims)
	{
		auto process = OpenOwnProcess(pid, 0);
		if (!process) continue;
		wchar_t path[MAX_PATH] = {};
		DWORD sz = MAX_PATH;
		if (!QueryFullProcessImageNameW(process.get(), 0, path, &sz) ||
			_wcsicmp(path, startupExe.c_str()) != 0)
			continue;

		auto writableProcess = OpenOwnProcess(pid, PROCESS_TERMINATE | SYNCHRONIZE);
		if (!writableProcess || !TerminateProcess(writableProcess.get(), 0) ||
			WaitForSingleObject(writableProcess.get(), 5000) != WAIT_OBJECT_0)
		{
			if (PidAlive(pid)) return false;
		}
	}
	return !WatcherRunning();
}

// End all host processes (the Startup DLL is mapped by the host and locked, so refreshing the copy requires
// unmapping first; the system will automatically pull the Start menu back up)
static void KillHostProcesses(const std::wstring& hostName)
{
	std::vector<DWORD> pids;
	if (!FindHostPids(hostName, pids)) return;
	for (DWORD pid : pids)
	{
		HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
		if (!h) continue;
		TerminateProcess(h, 0);
		CloseHandle(h);
	}
	if (!pids.empty())
	{
		ExeLog(L"killed host process(es) to unlock Startup files.");
		Sleep(800);   // Wait for the process to fully exit and the DLL mapping to be released
	}
}

// Launch the resident watcher from the Startup directory (GUI subsystem exe, no window)
static bool LaunchWatcher()
{
	std::wstring exe = GetStartupExePath();
	if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
	std::wstring cmd = L"\"" + exe + L"\"";
	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi = {};
	BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
		CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
	if (ok)
	{
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	return ok != FALSE;
}

// Wait for the host process to appear (manual-run UX keeps the original 30-second wait)
static DWORD WaitHostPid(const std::wstring& hostName)
{
	DWORD pid = 0;
	for (int attempt = 0; attempt < 60 && pid == 0; attempt++)
	{
		std::vector<DWORD> pids;
		if (FindHostPids(hostName, pids) && !pids.empty())
			pid = pids[0];
		if (pid == 0)
		{
			if (attempt == 0)
				std::wcout << L"\n- " << hostName.c_str() << L" is not running, waiting up to 30s for it to come back...";
			Sleep(500);
		}
	}
	return pid;
}

// Watcher main loop: inject once for each StartMenuExperienceHost process instance.
// The process record is cleared after it dies, so the new PID after a host rebuild will be injected again - this is
// the key to "automatically restoring after restarting File Explorer / the Start menu".
static void WatchLoop(const std::wstring& dllPath, const std::wstring& dllName, const std::wstring& hostName)
{
	HANDLE mutex = CreateMutexW(nullptr, TRUE, kWatcherMutex);
	if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS)
	{
		ExeLog(L"watcher: another instance is running, exit.");
		return;
	}
	FileGrantAll(dllPath.c_str());
	ExeLog(L"watcher started, tap=%s", dllPath.c_str());

	// pid -> 1 = already injected / already has TAP, 2 = temporary failure awaiting retry
	std::map<DWORD, int> state;
	std::map<DWORD, ULONGLONG> nextRetry;

	for (;;)
	{
		std::vector<DWORD> pids;
		if (FindHostPids(hostName, pids))
		{
			// Clean up dead PIDs (host restart => new PID will be treated as a new instance)
			for (auto it = state.begin(); it != state.end();)
			{
				if (std::find(pids.begin(), pids.end(), it->first) == pids.end())
				{
					DWORD dead = it->first;
					it = state.erase(it);
					nextRetry.erase(dead);
				}
				else
					++it;
			}
			for (auto it = nextRetry.begin(); it != nextRetry.end();)
			{
				if (state.find(it->first) == state.end()) it = nextRetry.erase(it);
				else ++it;
			}

			for (DWORD pid : pids)
			{
				auto st = state.find(pid);
				if (st != state.end())
				{
					if (st->second == 1) continue;
					if (GetTickCount64() < nextRetry[pid]) continue;
				}
				if (IsTapLoadedInPid(pid, dllName))
				{
					state[pid] = 1;
					ExeLog(L"host PID %lu already has %s, skip.", pid, dllName.c_str());
					continue;
				}
				if (RecentlyInjectedByOther(pid))
				{
					state[pid] = 1;
					ExeLog(L"host PID %lu was injected by another instance just now, skip.", pid);
					continue;
				}
				if (InjectWithRetry(pid, dllPath))
				{
					state[pid] = 1;
					RememberInjectedPid(pid);
					ExeLog(L"injected %s into host PID %lu.", dllName.c_str(), pid);
				}
				else
				{
					state[pid] = 2;
					nextRetry[pid] = GetTickCount64() + 30000;
					ExeLog(L"inject PID %lu FAILED, retry in 30s.", pid);
				}
			}
		}
		Sleep(1000);
	}
}

static bool FileExists(const std::filesystem::path& path)
{
	const DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool SameFileContents(const std::filesystem::path& first, const std::filesystem::path& second)
{
	std::ifstream left(first, std::ios::binary), right(second, std::ios::binary);
	if (!left || !right) return false;
	std::array<char, 16 * 1024> a, b;
	for (;;)
	{
		left.read(a.data(), a.size());
		right.read(b.data(), b.size());
		if (left.bad() || right.bad() || left.gcount() != right.gcount() ||
			!std::equal(a.data(), a.data() + left.gcount(), b.data()))
			return false;
		if (left.eof()) return right.eof();
	}
}

struct StartupUpdateFile
{
	std::filesystem::path source, target, staged, backup;
	bool existed = false;
};

static bool StageStartupUpdate(std::array<StartupUpdateFile, 2>& files, const std::filesystem::path& directory)
{
	for (auto& file : files)
	{
		file.staged = directory / (file.target.filename().wstring() + L".new");
		file.backup = directory / (file.target.filename().wstring() + L".old");
		file.existed = FileExists(file.target);
		if (!CopyFileW(file.source.c_str(), file.staged.c_str(), TRUE) ||
			(file.existed && !CopyFileW(file.target.c_str(), file.backup.c_str(), TRUE)))
		{
			ExeLog(L"update: staging %s failed (error %lu)", file.target.c_str(), GetLastError());
			return false;
		}
	}
	return true;
}

static bool ReplaceStartupUpdate(const std::array<StartupUpdateFile, 2>& files, bool& restored)
{
	constexpr DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
	for (size_t i = 0; i < files.size(); ++i)
	{
		const auto& file = files[i];
		if (MoveFileExW(file.staged.c_str(), file.target.c_str(), flags)) continue;

		ExeLog(L"update: replacing %s failed (error %lu)", file.target.c_str(), GetLastError());
		while (i > 0)
		{
			const auto& replaced = files[--i];
			const bool recovered = replaced.existed
				? MoveFileExW(replaced.backup.c_str(), replaced.target.c_str(), flags)
				: DeleteFileW(replaced.target.c_str());
			if (!recovered)
			{
				restored = false;
				ExeLog(L"update: restoring %s failed (error %lu)", replaced.target.c_str(), GetLastError());
			}
		}
		return false;
	}
	return true;
}

static bool RestartOwnStartHosts(std::vector<DWORD>& previous)
{
	if (!FindHostPids(kStartHostName, previous)) return false;
	for (DWORD pid : previous)
	{
		auto process = OpenOwnProcess(pid, SYNCHRONIZE);
		if (!process || WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) continue;
		auto writableProcess = OpenOwnProcess(pid, PROCESS_TERMINATE | SYNCHRONIZE);
		if (!writableProcess || !TerminateProcess(writableProcess.get(), 0))
		{
			if (WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) continue;
			ExeLog(L"update: restarting Start host PID %lu failed", pid);
			return false;
		}
		if (WaitForSingleObject(writableProcess.get(), 5000) != WAIT_OBJECT_0)
		{
			ExeLog(L"update: Start host PID %lu did not exit", pid);
			return false;
		}
		ExeLog(L"update: closed previous Start host PID %lu", pid);
	}
	return true;
}

static DWORD WaitForStartupDll(const std::vector<DWORD>& previous, const std::wstring& dllPath, bool watcherUp)
{
	const ULONGLONG deadline = GetTickCount64() + 30000;
	DWORD manualPid = 0;
	while (GetTickCount64() < deadline)
	{
		std::vector<DWORD> pids;
		if (FindHostPids(kStartHostName, pids))
		{
			for (DWORD pid : pids)
			{
				if (std::find(previous.begin(), previous.end(), pid) != previous.end() ||
					!OpenOwnProcess(pid, 0))
					continue;
				if (IsTapLoadedInPid(pid, kStartupDllName, dllPath.c_str())) return pid;
				if (!watcherUp && manualPid != pid)
				{
					manualPid = pid;
					EnsureInjectedPid(pid, dllPath, kStartupDllName);
					if (IsTapLoadedInPid(pid, kStartupDllName, dllPath.c_str())) return pid;
				}
			}
		}
		Sleep(250);
	}
	return 0;
}

static int UpdateInstalledStartup(const std::wstring& dllPath)
{
	ScopedHandle updateMutex(CreateMutexW(nullptr, FALSE, L"Local\\TranslucentSM.Update"));
	if (!updateMutex || GetLastError() == ERROR_ALREADY_EXISTS)
	{
		std::cout << "- Could not start update. Check whether an update is already running.\n";
		Notify(L"Could not start update. Check whether another update is already running.");
		return 1;
	}

	wchar_t self[MAX_PATH] = {};
	if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return 1;
	const auto startupDll = GetStartupDllPath();
	const auto startupExe = GetStartupExePath();
	const bool changed = !SameFileContents(dllPath, startupDll) || !SameFileContents(self, startupExe);
	std::vector<DWORD> previous;
	if (changed)
	{
		auto directory = std::filesystem::path(GetStartupDir()).parent_path() /
			(L".TranslucentSM-update-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
		std::array<StartupUpdateFile, 2> files{ {{dllPath, startupDll}, {self, startupExe}} };
		bool restored = true;
		const bool created = CreateDirectoryW(directory.c_str(), nullptr) != FALSE;
		if (!created) ExeLog(L"update: could not create staging directory (error %lu)", GetLastError());
		const bool staged = created && StageStartupUpdate(files, directory);
		const bool installed = staged && KillStartupWatcher() &&
			RestartOwnStartHosts(previous) && ReplaceStartupUpdate(files, restored);
		if (created && restored)
		{
			for (const auto& file : files)
			{
				if (!file.staged.empty()) DeleteFileW(file.staged.c_str());
				if (!file.backup.empty()) DeleteFileW(file.backup.c_str());
			}
			RemoveDirectoryW(directory.c_str());
		}
		else if (!restored)
		{
			ExeLog(L"update: recovery files retained in %s", directory.c_str());
		}
		if (!installed)
		{
			if (restored && !WatcherRunning() && FileExists(startupExe) && FileExists(startupDll))
				LaunchWatcher();
			ExeLog(L"update: Startup update failed (restored=%d)", restored);
			std::cout << "- Startup update failed. Details in %TEMP%\\TranslucentSM.log.\n";
			Notify(L"Startup update failed. See %TEMP%\\TranslucentSM.log for details.");
			return 1;
		}
		ExeLog(L"update: Startup pair replaced");
	}

	const bool watcherUp = WatcherRunning() || LaunchWatcher();
	if (!watcherUp) FileGrantAll(startupDll.c_str());
	const DWORD pid = WaitForStartupDll(previous, startupDll, watcherUp);
	if (!pid)
	{
		ExeLog(L"update: could not verify Startup DLL after waiting for a Start host");
		std::cout << "- Startup files are installed, but the running Start menu update could not be verified.\n";
		Notify(L"The Startup files are installed, but the running Start menu update could not be verified. See %TEMP%\\TranslucentSM.log.");
		return 1;
	}

	ExeLog(changed ? L"update: verified Startup DLL in fresh host PID %lu"
		: L"update: unchanged Startup pair verified in host PID %lu", pid);
	std::cout << (changed ? "- Updated TranslucentSM and verified it in the new Start menu.\n"
		: "- TranslucentSM is already up to date and active.\n");
	Notify(changed ? L"TranslucentSM has been updated and verified in the new Start menu."
		: L"TranslucentSM is already up to date and active.");
	return 0;
}

int main(int argc, char* argv[])
{
	// Output can be seen when run in a terminal; silent when double-clicked/booted (the boot copy does not pop up a window)
	// High-DPI: declare Per-Monitor V2 DPI awareness so MessageBox renders at the actual DPI
	// (otherwise the system stretches the dialog bitmap, which looks blurry on high-DPI screens)
	{
		typedef BOOL(WINAPI* SetCtxFn)(HANDLE);
		auto setCtx = (SetCtxFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
		if (setCtx) setCtx((HANDLE)-4);   // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
		else SetProcessDPIAware();
	}

	g_attachedConsole = AttachConsole(ATTACH_PARENT_PROCESS) != 0;
	std::cout << "TranslucentSM (Start menu translucency)\n================\n";

	// ---- Parameters ----
	bool noAutostart = false;
	std::wstring dllName = kStartupDllName;
	std::wstring hostName = kStartHostName;
	for (int i = 1; i < argc; i++)
	{
		std::string a = argv[i];
		for (auto& x : a) x = (char)tolower(x);
		if (a == "/noautostart") noAutostart = true;
		else if (a == "/dllname" && i + 1 < argc) { std::wstring ws(argv[i + 1], argv[i + 1] + strlen(argv[i + 1])); dllName = ws; i++; }
		else if (a == "/process" && i + 1 < argc) { std::wstring ws(argv[i + 1], argv[i + 1] + strlen(argv[i + 1])); hostName = ws; i++; }
	}

	const bool startupRun = IsRunningFromStartup();

	// ---- DLL path = directory containing the exe itself + dllName ----
	std::wstring dllPath = GetSelfDir() + dllName;
	const wchar_t* dllPathW = dllPath.c_str();

	if (!std::filesystem::exists(dllPathW))
	{
		std::wcout << L"\n- " << dllPathW << L" not found.\n\n";
		if (!startupRun) Notify(L"StartTAP.dll was not found. Extract both release files into the same folder before running start.exe.");
		return 1;
	}

	if (!LoadInitFn())
	{
		std::cout << "\n- Windows.UI.Xaml.dll does not export InitializeXamlDiagnosticsEx on this system.\n\n";
		return 1;
	}

	// ---- Settings registry (the TAP side reads these values after injection; keep the default-value logic) ----
	HKEY subKey = nullptr;
	DWORD disposition;
	RegCreateKeyEx(HKEY_CURRENT_USER, L"SOFTWARE\\TranslucentSM", 0, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &subKey, &disposition);
	if (disposition == REG_CREATED_NEW_KEY)
	{
		std::cout << "\n- Created HKCU\\SOFTWARE\\TranslucentSM registry key.";
		RegistryGrantAll(subKey);
	}
	CreateDwords(subKey, L"HideSearch", 0);
	CreateDwords(subKey, L"HideBorder", 0);
	CreateDwords(subKey, L"HideRecommended", 0);
	CreateDwords(subKey, L"TintOpacity", 30);
	CreateDwords(subKey, L"TintLuminosityOpacity", 30);
	CreateDwords(subKey, L"GearAutoPlace", 1);
	RegCloseKey(subKey);

	// ---- Login copy: become the resident watcher, never returns (the Start menu is not running? the loop waits for it) ----
	if (startupRun)
	{
		WatchLoop(dllPath, dllName, hostName);
		return 0;
	}

	if (!noAutostart && _wcsicmp(hostName.c_str(), kStartHostName) == 0 &&
		_wcsicmp(dllName.c_str(), kStartupDllName) == 0 && !GetStartupDir().empty() &&
		(FileExists(GetStartupExePath()) || FileExists(GetStartupDllPath())))
		return UpdateInstalledStartup(dllPath);

	// ---- Manual run: refresh the auto-start deployment and bring up the watcher ----
	bool watcherUp = false;
	if (!noAutostart)
	{
		KillStartupWatcher();
		if (!InstallAutostart())
		{
			// The Startup DLL is mapped by the Start menu process and locked: restart the host to release it and retry once
			std::cout << "- Startup files busy, restarting Start menu host to refresh...\n";
			KillHostProcesses(hostName);
			if (!InstallAutostart())
				std::cout << "- Autostart install failed.\n";
		}
		if (GetFileAttributesW(GetStartupExePath().c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			std::cout << "- Autostart refreshed: Startup\\TranslucentSM.exe + StartTAP.dll\n";
			watcherUp = LaunchWatcher();
			if (watcherUp)
				std::cout << "- Resident watcher started (auto re-inject whenever the Start menu restarts).\n";
			else
				std::cout << "- Watcher launch failed, injecting directly this run.\n";
		}
		else
		{
			std::cout << "- Autostart install failed, injecting directly this run.\n";
		}
	}

	// ---- Ensure the currently running Start menu has been injected ----
	DWORD pid = WaitHostPid(hostName);
	if (pid == 0)
	{
		std::wcout << L"\n- " << hostName.c_str() << L" is not running.\n";
		if (watcherUp)
		{
			std::cout << "- Watcher is on duty; the effect will be applied automatically next time the Start menu starts.\n";
			Notify(L"Resident watcher is in place; the translucency effect will be applied automatically the next time the Start menu starts.\n\nSettings panel: the pencil button in the Start menu bottom bar.");
		}
		std::cout << "\n";
		return 0;
	}
	std::wcout << L"\n- " << hostName.c_str() << L" PID: " << pid;

	int result = 0;
	if (watcherUp)
	{
		// The watcher injects within the first second after startup; here we only wait for its result, and inject ourselves only if it fails
		for (int waited = 0; waited < 10000; waited += 500)
		{
			result = EnsureInjectedPid(pid, dllPath, dllName);
			if (result != 0) break;
			Sleep(500);
		}
	}
	else
	{
		result = EnsureInjectedPid(pid, dllPath, dllName);
	}

	if (result == 1)
	{
		std::wcout << L"\n- Injected " << dllPathW << L" into " << hostName.c_str();
		std::cout << "\n- Open the Start menu to apply (settings: HKCU\\SOFTWARE\\TranslucentSM).";
		Notify(L"TranslucentSM has been injected into the Start menu, auto-start on boot is deployed, and a resident watcher is set:\n"
			   L"the effect recovers automatically after restarting File Explorer or the Start menu, no manual operation needed.\n\n"
			   L"Settings panel: the pencil button in the Start menu bottom bar.");
	}
	else if (result == 2)
	{
		std::cout << "\n- StartTAP.dll is already injected; watcher keeps it alive across restarts.";
		Notify(L"TranslucentSM is applied and a resident watcher is watching:\n"
			   L"the effect recovers automatically after restarting File Explorer or the Start menu, no manual operation needed.\n\n"
			   L"Settings panel: the pencil button in the Start menu bottom bar.");
	}
	else
	{
		std::wcout << L"\n- Injection FAILED for " << dllPathW;
		if (watcherUp)
			std::cout << "\n- Watcher will keep retrying in background.";
		Notify(L"Injection failed; the watcher will retry automatically. Details in %TEMP%\\TranslucentSM.log.");
	}
	std::cout << "\n\n";
	return result == 0 ? 1 : 0;
}
