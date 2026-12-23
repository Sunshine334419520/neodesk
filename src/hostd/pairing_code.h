#pragma once

#include <string>

#include "ipc/error.h"

namespace neodesk::hostd {

// Generates a 6-character pairing code locally using CSPRNG bytes.
// Ambiguous characters (I, O, 0, 1) are excluded.
ipc::Result<std::string> GeneratePairingCode();

// Normalizes and validates a pairing code supplied by the Host.
bool IsValidPairingCode(const std::string& code);

}  // namespace neodesk::hostd
