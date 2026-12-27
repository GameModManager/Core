#pragma once
// Windows types that appear in public signatures.
#ifdef _WIN32
#include <Windows.h>
#else
#include <cstdint>
using BYTE      = std::uint8_t;
using WORD      = std::uint16_t;
using DWORD     = std::uint32_t;
using UINT      = unsigned int;
using BOOL      = int;
using HRESULT   = std::int32_t;
using NTSTATUS  = std::int32_t;
using HANDLE    = void*;
using HWND      = void*;
using HINSTANCE = void*;
using HMODULE   = void*;
using HICON     = void*;
using LPCWSTR   = const wchar_t*;
using LPWSTR    = wchar_t*;
using LPDWORD   = DWORD*;
struct SYSTEMTIME {
  WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
};
// Identity only: the value is an index into GMM's table, not the Windows GUID.
struct KNOWNFOLDERID { std::uint32_t id; };
inline constexpr KNOWNFOLDERID FOLDERID_Profile{1};
inline constexpr KNOWNFOLDERID FOLDERID_Documents{2};
inline constexpr KNOWNFOLDERID FOLDERID_Desktop{3};
inline constexpr KNOWNFOLDERID FOLDERID_Downloads{4};
inline constexpr KNOWNFOLDERID FOLDERID_Music{5};
inline constexpr KNOWNFOLDERID FOLDERID_Pictures{6};
inline constexpr KNOWNFOLDERID FOLDERID_Videos{7};
inline constexpr KNOWNFOLDERID FOLDERID_SavedGames{8};
inline constexpr KNOWNFOLDERID FOLDERID_RoamingAppData{9};
inline constexpr KNOWNFOLDERID FOLDERID_LocalAppData{10};
inline constexpr KNOWNFOLDERID FOLDERID_LocalAppDataLow{11};
inline constexpr KNOWNFOLDERID FOLDERID_StartMenu{12};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramData{13};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramFiles{14};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramFilesX86{15};
inline constexpr KNOWNFOLDERID FOLDERID_Public{16};
inline constexpr KNOWNFOLDERID FOLDERID_PublicDocuments{17};
inline constexpr KNOWNFOLDERID FOLDERID_Windows{18};
inline constexpr KNOWNFOLDERID FOLDERID_Fonts{19};
inline const HANDLE INVALID_HANDLE_VALUE = reinterpret_cast<HANDLE>(-1);
// process "handles" are pids here: nothing to close
inline BOOL CloseHandle(HANDLE) { return 1; }
#endif
