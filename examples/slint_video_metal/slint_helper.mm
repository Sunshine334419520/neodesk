#include <slint.h>

// Compiled without ARC: Slint's appkit_view() converts void* to NSView*
// without a bridge, which ARC rejects in the caller.
void* NeoSlintAppKitViewRaw(slint::Window* window) {
  if (!window) {
    return nullptr;
  }
  return window->appkit_view();
}
