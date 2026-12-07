#include <clask/core.hpp>

int main() {
  auto s = clask::server();
  s.log.default_level = clask::log_level::INFO;
  s.static_dir("/", "./public");
  s.GET("/api", [](clask::response_writer& resp, clask::request&) {
    resp.set_header("content-type", "application/json");
    time_t t = std::time(nullptr);
    std::tm tm{};
    clask::safe_gmtime(t, tm);
    std::stringstream date;
    date <<  R"({"time": ")"
      << std::put_time(&tm, "%a, %d %B %Y %H:%M:%S GMT")
      << R"("})";
    resp.write(date.str());
    resp.end();
  });
  s.run();
}
