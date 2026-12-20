#pragma once

#include <string>
#include <string_view>

#include "ipc/error.h"

namespace neodesk::ipc {

// Default per-user runtime location for local IPC endpoints.
struct LocalIpcPaths {
  std::string directory;
  std::string socket_path;
  std::string token_path;
};

// Computes the platform default endpoint paths. Honours NEODESK_IPC_DIR
// (primarily for tests and development launches).
LocalIpcPaths DefaultIpcPaths();

// Creates the runtime directory if needed and enforces mode 0700.
Result<void> EnsureIpcDirectory(const std::string& directory);

// Generates a 32-byte CSPRNG token encoded as lowercase hex (64 chars).
Result<std::string> GenerateToken();

// Atomically writes a token file with mode 0600 (temp file + rename).
Result<void> WriteTokenFile(const std::string& path, std::string_view token);

// Reads a token file, refusing symlinks and files readable by other users.
Result<std::string> ReadTokenFile(const std::string& path);

}  // namespace neodesk::ipc
