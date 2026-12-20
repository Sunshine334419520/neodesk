#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <string>
#include <vector>

int main() {
  nlohmann::json j = {{"hello", "neodesk"}, {"version", 1}};
  if (j["hello"].get<std::string>() != "neodesk") {
    return 1;
  }

  CLI::App app{"deps smoke"};
  int value = 0;
  app.add_option("--value", value);
  const char* argv[] = {"deps_smoke", "--value", "42"};
  app.parse(3, argv);
  if (value != 42) {
    return 1;
  }
  std::printf("deps smoke: nlohmann_json and CLI11 ok\n");
  return 0;
}
