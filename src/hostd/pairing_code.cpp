#include "hostd/pairing_code.h"

#include <cctype>
#include <string>

#include "ipc/endpoint_paths.h"

namespace neodesk::hostd {
namespace {

constexpr char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
constexpr std::size_t kCodeLength = 6;

int HexValue(char ch) {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return ch - 'a' + 10;
  }
  if (ch >= 'A' && ch <= 'F') {
    return ch - 'A' + 10;
  }
  return -1;
}

}  // namespace

ipc::Result<std::string> GeneratePairingCode() {
  auto token = ipc::GenerateToken();
  if (!token) {
    return token.error();
  }
  std::string code;
  code.reserve(kCodeLength);
  for (std::size_t i = 0; i < kCodeLength; ++i) {
    const int high = HexValue((*token)[i * 2]);
    const int low = HexValue((*token)[i * 2 + 1]);
    if (high < 0 || low < 0) {
      return ipc::Error{ipc::ErrorCode::Internal,
                        "failed to encode pairing code"};
    }
    const int value = high * 16 + low;
    code.push_back(kAlphabet[value % (sizeof(kAlphabet) - 1)]);
  }
  return code;
}

bool IsValidPairingCode(const std::string& code) {
  if (code.size() != kCodeLength) {
    return false;
  }
  for (const char ch : code) {
    bool found = false;
    for (const char allowed : kAlphabet) {
      if (allowed == '\0') {
        break;
      }
      if (ch == allowed) {
        found = true;
        break;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

}  // namespace neodesk::hostd
