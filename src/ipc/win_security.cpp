#include "ipc/win_security.h"

#if defined(_WIN32)

#include <aclapi.h>
#include <sddl.h>

#include <cstdint>
#include <system_error>
#include <vector>

namespace neodesk::ipc::win {
namespace {

std::string Win32ErrorText(DWORD code) {
  return std::system_category().message(static_cast<int>(code));
}

bool GetTokenUserSid(HANDLE token, std::vector<std::uint8_t>* sid) {
  DWORD needed = 0;
  ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
  if (needed == 0) {
    return false;
  }
  std::vector<std::uint8_t> buffer(needed);
  if (!::GetTokenInformation(token, TokenUser, buffer.data(), needed,
                             &needed)) {
    return false;
  }
  const auto* token_user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  const DWORD sid_length = ::GetLengthSid(token_user->User.Sid);
  sid->resize(sid_length);
  return ::CopySid(sid_length, sid->data(), token_user->User.Sid) != 0;
}

bool GetCurrentUserSid(std::vector<std::uint8_t>* sid) {
  HANDLE token = nullptr;
  if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return false;
  }
  const bool ok = GetTokenUserSid(token, sid);
  ::CloseHandle(token);
  return ok;
}

bool IsTrustedOwner(PSID sid, PSID current_user) {
  return ::EqualSid(sid, current_user) ||
         ::IsWellKnownSid(sid, WinLocalSystemSid) ||
         ::IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
}

bool IsAllowedTrustee(PSID sid, PSID current_user) {
  return ::EqualSid(sid, current_user) ||
         ::IsWellKnownSid(sid, WinLocalSystemSid);
}

bool BuildPrivateSd(bool directory, PSECURITY_DESCRIPTOR* sd,
                    std::string* error) {
  const std::string user_sid = CurrentUserSidString();
  if (user_sid.empty()) {
    if (error) {
      *error = "failed to resolve current user SID";
    }
    return false;
  }
  const std::wstring sid = WidenAscii(user_sid);
  const std::wstring ace_prefix =
      directory ? L"(A;OICI;FA;;;" : L"(A;;FA;;;";
  const std::wstring sddl =
      L"D:P" + ace_prefix + sid + L")" + ace_prefix + L"SY)";
  if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl.c_str(), SDDL_REVISION_1, sd, nullptr)) {
    if (error) {
      *error = "failed to build security descriptor: " +
               Win32ErrorText(::GetLastError());
    }
    return false;
  }
  return true;
}

}  // namespace

std::string CurrentUserSidString() {
  std::vector<std::uint8_t> sid;
  if (!GetCurrentUserSid(&sid)) {
    return {};
  }
  LPSTR text = nullptr;
  if (!::ConvertSidToStringSidA(sid.data(), &text)) {
    return {};
  }
  std::string result(text);
  ::LocalFree(text);
  return result;
}

std::wstring WidenAscii(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::MultiByteToWideChar(
      CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring result(static_cast<std::size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                        result.data(), length);
  return result;
}

std::string NarrowAscii(const std::wstring& text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::WideCharToMultiByte(
      CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
      nullptr, nullptr);
  if (length <= 0) {
    return {};
  }
  std::string result(static_cast<std::size_t>(length), '\0');
  ::WideCharToMultiByte(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                        result.data(), length, nullptr, nullptr);
  return result;
}

bool ApplyPrivateDacl(HANDLE handle, bool directory, std::string* error) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!BuildPrivateSd(directory, &sd, error)) {
    return false;
  }
  BOOL present = FALSE;
  BOOL defaulted = FALSE;
  PACL dacl = nullptr;
  if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) ||
      !present) {
    ::LocalFree(sd);
    if (error) {
      *error = "private security descriptor has no DACL";
    }
    return false;
  }
  const DWORD result = ::SetSecurityInfo(
      handle, SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
      nullptr, dacl, nullptr);
  ::LocalFree(sd);
  if (result != ERROR_SUCCESS) {
    if (error) {
      *error = "SetSecurityInfo failed: " + Win32ErrorText(result);
    }
    return false;
  }
  return true;
}

bool ApplyPrivateDacl(const std::wstring& path, bool directory,
                      std::string* error) {
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!BuildPrivateSd(directory, &sd, error)) {
    return false;
  }
  BOOL present = FALSE;
  BOOL defaulted = FALSE;
  PACL dacl = nullptr;
  if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) ||
      !present) {
    ::LocalFree(sd);
    if (error) {
      *error = "private security descriptor has no DACL";
    }
    return false;
  }
  std::wstring mutable_path = path;
  const DWORD result = ::SetNamedSecurityInfoW(
      mutable_path.data(), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
      nullptr, dacl, nullptr);
  ::LocalFree(sd);
  if (result != ERROR_SUCCESS) {
    if (error) {
      *error = "SetNamedSecurityInfo failed: " + Win32ErrorText(result);
    }
    return false;
  }
  return true;
}

bool HasPrivateDacl(const std::wstring& path, std::string* error) {
  std::vector<std::uint8_t> user_sid;
  if (!GetCurrentUserSid(&user_sid)) {
    if (error) {
      *error = "failed to resolve current user SID";
    }
    return false;
  }
  PSID owner = nullptr;
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  const DWORD result = ::GetNamedSecurityInfoW(
      path.c_str(), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
      &dacl, nullptr, &sd);
  if (result != ERROR_SUCCESS) {
    if (error) {
      *error = "GetNamedSecurityInfo failed: " + Win32ErrorText(result);
    }
    return false;
  }
  bool ok = true;
  if (owner == nullptr || !IsTrustedOwner(owner, user_sid.data())) {
    ok = false;
    if (error) {
      *error = "file is not owned by the current user";
    }
  }
  if (ok && dacl == nullptr) {
    ok = false;
    if (error) {
      *error = "file has a null DACL";
    }
  }
  if (ok) {
    ACL_SIZE_INFORMATION info{};
    if (!::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
      ok = false;
      if (error) {
        *error = "GetAclInformation failed";
      }
    } else {
      for (DWORD i = 0; i < info.AceCount && ok; ++i) {
        void* raw_ace = nullptr;
        if (!::GetAce(dacl, i, &raw_ace) || raw_ace == nullptr) {
          ok = false;
          if (error) {
            *error = "GetAce failed";
          }
          break;
        }
        const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
        if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
          const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
          const auto* trustee =
              reinterpret_cast<const SID*>(&ace->SidStart);
          if (!IsAllowedTrustee(const_cast<SID*>(trustee), user_sid.data())) {
            ok = false;
            if (error) {
              *error = "file ACL grants access to other principals";
            }
          }
        } else if (header->AceType != ACCESS_DENIED_ACE_TYPE) {
          ok = false;
          if (error) {
            *error = "file ACL contains an unexpected ACE type";
          }
        }
      }
    }
  }
  ::LocalFree(sd);
  return ok;
}

bool IsSameUserProcess(unsigned long process_id) {
  std::vector<std::uint8_t> current_sid;
  if (!GetCurrentUserSid(&current_sid)) {
    return false;
  }
  HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 static_cast<DWORD>(process_id));
  if (process == nullptr) {
    return false;
  }
  HANDLE token = nullptr;
  bool same = false;
  if (::OpenProcessToken(process, TOKEN_QUERY, &token)) {
    std::vector<std::uint8_t> peer_sid;
    if (GetTokenUserSid(token, &peer_sid)) {
      same = peer_sid.size() == current_sid.size() &&
             ::EqualSid(peer_sid.data(), current_sid.data()) != 0;
    }
    ::CloseHandle(token);
  }
  ::CloseHandle(process);
  return same;
}

}  // namespace neodesk::ipc::win

#endif
