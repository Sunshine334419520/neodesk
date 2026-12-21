#pragma once

#if defined(_WIN32)

#include <windows.h>

#include <string>

namespace neodesk::ipc::win {

// Returns the current process user's SID as a string (e.g. "S-1-5-21-...").
// Empty on failure.
std::string CurrentUserSidString();

std::wstring WidenAscii(const std::string& text);
std::string NarrowAscii(const std::wstring& text);

// Replaces the object's DACL with one that only grants the current user and
// SYSTEM full access. For directories the ACEs are inheritable.
bool ApplyPrivateDacl(HANDLE handle, bool directory, std::string* error);
bool ApplyPrivateDacl(const std::wstring& path, bool directory,
                      std::string* error);

// Verifies the file is owned by the current user (or SYSTEM/Administrators)
// and its DACL only allows access to the current user and SYSTEM.
bool HasPrivateDacl(const std::wstring& path, std::string* error);

// Checks whether another local process runs as the same user (by user SID).
bool IsSameUserProcess(unsigned long process_id);

}  // namespace neodesk::ipc::win

#endif
