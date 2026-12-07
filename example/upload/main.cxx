#include <clask/core.hpp>
#include <nlohmann/json.hpp>

static bool is_allowed_extension(std::string ext) {
  for (auto& c : ext) c = (char) std::tolower(static_cast<unsigned char>(c));
  static const char* allowed[] = {
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".txt", ".csv", ".pdf",
  };
  for (auto a : allowed) {
    if (ext == a) return true;
  }
  return false;
}

static bool save_file(clask::part p) {
  auto filename = p.filename();
  if (filename.empty() || clask::contains_nul(filename) || !clask::is_valid_utf8(filename)) {
    clask::logger().get(clask::log_level::ERR) << "filename is not provided";
    return false;
  }
  std::filesystem::path fn(clask::to_wstring(filename));
  if (!fn.has_filename()) {
    clask::logger().get(clask::log_level::ERR) << "filename is not provided";
    return false;
  }
  std::wstring wfn = fn.filename().wstring();
  if (wfn.empty() || wfn[0] == L'.') {
    clask::logger().get(clask::log_level::ERR) << "filename is not provided";
    return false;
  }
  if (!is_allowed_extension(fn.extension().string())) {
    clask::logger().get(clask::log_level::ERR) << "disallowed file extension";
    return false;
  }
  std::filesystem::path target = std::filesystem::path(L"files") / wfn;
  std::error_code ec;
  if (!clask::is_path_within_dir(target, std::filesystem::path(L"files"))
      || std::filesystem::exists(target, ec)) {
    clask::logger().get(clask::log_level::ERR) << "cannot overwrite or escape upload dir";
    return false;
  }
  std::ofstream out(target, std::ios::out | std::ios::binary);
  if (!out) {
    return false;
  }
  out.write(p.body.data(), static_cast<std::streamsize>(p.body.size()));
  out.close();
  return out.good();
}

int main() {
  auto s = clask::server();
  s.log.default_level = clask::log_level::INFO;
  s.static_dir("/files", "./files", false, {
    { "Content-Disposition", "attachment" },
    { "X-Content-Type-Options", "nosniff" },
  });
  s.static_dir("/", "./public");
  s.GET("/api", [](clask::request&) {
    nlohmann::json data;
    int n = 0;
    for (const auto& e : std::filesystem::directory_iterator("files")) {
      auto fn = e.path().filename().u8string();
      if (fn[0] == '.') continue;
      data[n++] = fn;
    }
    return data.dump();
  });
  s.POST("/upload", [](clask::request& req) -> clask::response {
    std::vector<clask::part> parts;
    if (req.header_value("expect") == "100-continue") {
      return clask::response {
        .code = 100,
      };
    }
    if (!req.parse_multipart(parts) || parts.size() == 0) {
      return clask::response {
        .code = 400,
        .content = "Bad Request",
      };
    }
    for (auto part : parts) {
      if (!save_file(part)) {
        return clask::response {
          .code = 400,
          .content = "Bad Request",
        };
      }
    }
    return clask::response {
      .code = 302,
      .content = "",
      .headers = {
        {"Location", "/"},
      },
    };
  });
  s.run();
}
