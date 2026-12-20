#include <slint.h>

#include <chrono>
#include <cstdio>
#include <cstring>

#include "hello.h"

int main(int argc, char** argv) {
  auto window = HelloWindow::create();
  window->on_quit([] { slint::quit_event_loop(); });

  bool smoke = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--smoke") == 0) {
      smoke = true;
    }
  }

  if (smoke) {
    std::printf("slint hello: window created, auto-quit in 300ms\n");
    slint::Timer::single_shot(std::chrono::milliseconds(300), [] {
      slint::quit_event_loop();
    });
  }

  window->run();
  std::printf("slint hello: exited\n");
  return 0;
}
