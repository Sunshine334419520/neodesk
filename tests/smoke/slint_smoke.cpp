#include <slint.h>

#include <chrono>
#include <cstdio>

#include "slint_smoke.h"

int main() {
  auto window = SlintSmokeWindow::create();
  window->set_message("Slint 1.19.1 wired into NeoDesk");
  std::printf("slint smoke: window created (title=%s)\n",
              window->get_message().data());
  // Avoid blocking forever in automated runs; quit shortly after startup.
  slint::Timer::single_shot(std::chrono::milliseconds(150), [] {
    slint::quit_event_loop();
  });
  window->run();
  std::printf("slint smoke: event loop exited\n");
  return 0;
}
