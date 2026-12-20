#pragma once

#include <string_view>

#include "neortc/data_channel.h"
#include "neortc/error.h"
#include "neortc/runtime.h"
#include "neortc/session.h"
#include "neortc/signaling.h"
#include "neortc/stats.h"
#include "neortc/subscription.h"
#include "neortc/types.h"
#include "neortc/video.h"

namespace neortc {

// Library version string (e.g. "0.1.0-dev").
std::string_view Version();

}  // namespace neortc
