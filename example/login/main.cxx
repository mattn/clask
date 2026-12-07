#include <clask/core.hpp>
#include <mutex>
#include <random>
#include <memory>
#include <inja.hpp>
#include <digestpp/digestpp.hpp>

typedef struct {
  int id;
  std::string username;
  std::string password_hash;
  std::string realname;
} user;

static std::vector<user> users = {
  { .id = 123, .username = "trump", .password_hash = "c69c8b8a98f71390d531d488418243ca826d798185a40fcc4f39102c9de053e5", .realname = "Donald Trump" }, // trump:MakeAmericaGreatAgain
  { .id = 234, .username = "obama", .password_hash = "d79af1e37e966bff2ac1ba2f95527b33faae9238bcff3f26d21402e712e03361", .realname = "Barack Obama" }, // obama:YesWeCan
};

static std::string hash_string(const std::string& s) {
  return digestpp::sha512(256).absorb(s).hexdigest();
}

static bool constant_time_equal(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

static std::unique_ptr<user> authenticate(const std::string& username, const std::string& password) {
  auto hashed = hash_string(password);
  for (auto& u : users) {
    if (u.username == username && constant_time_equal(u.password_hash, hashed)) {
      std::unique_ptr<user> p(new user);
      *p.get() = u;
      return p;
    }
  }
  return nullptr;
}

static std::string random_string() {
  unsigned char bytes[32];
  std::random_device rd;
  for (size_t i = 0; i < sizeof(bytes); i += sizeof(unsigned int)) {
    unsigned int val = rd();
    size_t chunk = std::min(sizeof(val), sizeof(bytes) - i);
    std::memcpy(bytes + i, &val, chunk);
  }
  static const char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(sizeof(bytes) * 2);
  for (unsigned char b : bytes) {
    out.push_back(hex[b >> 4]);
    out.push_back(hex[b & 0x0f]);
  }
  return out;
}

struct session_entry {
  user u;
  std::chrono::steady_clock::time_point expires_at;
};

int main() {
  inja::Environment env;
  inja::Template temp = env.parse_template("./index.html");
  env.add_callback("escape", 1, [](inja::Arguments& args) {
    return clask::html_encode(args.at(0)->get<std::string>());
  });
  std::mutex mu;
  std::unordered_map<std::string, session_entry> sessions;
  constexpr size_t max_sessions = 4096;
  constexpr auto session_ttl = std::chrono::hours(1);

  auto prune_sessions = [&](std::chrono::steady_clock::time_point now) {
    for (auto it = sessions.begin(); it != sessions.end(); ) {
      if (it->second.expires_at <= now) {
        it = sessions.erase(it);
      } else {
        ++it;
      }
    }
    while (sessions.size() >= max_sessions) {
      sessions.erase(sessions.begin());
    }
  };

  auto s = clask::server();
  s.POST("/login", [&](clask::request& req) -> clask::response {
    auto params = clask::params(req.body);
    auto username = params["username"];
    auto password = params["password"];
    auto u = authenticate(username, password);
    if (nullptr != u.get()) {
      auto r = random_string();
      auto now = std::chrono::steady_clock::now();
      {
        std::lock_guard<std::mutex> lk(mu);
        prune_sessions(now);
        sessions[r] = session_entry{ *u, now + session_ttl };
      }
      return clask::response {
        .code = 302,
        .content = "",
        .headers = {
          {"Location", "/"},
          {"Set-Cookie", "session-id=" + r + "; Path=/; HttpOnly; SameSite=Lax" },
        },
      };
    }
    return clask::response {
      .code = 302,
      .content = "",
      .headers = {
        {"Location", "/?err=auth"},
      },
    };
  });
  s.POST("/logout", [&](clask::request& req) -> clask::response {
    auto session_id = req.cookie_value("session-id");
    {
      std::lock_guard<std::mutex> lk(mu);
      if (!session_id.empty()) {
        sessions.erase(session_id);
      }
    }
    return clask::response {
      .code = 302,
      .content = "",
      .headers = {
        {"Location", "/"},
        {"Set-Cookie", "session-id=; Path=/; Max-Age=0; HttpOnly; SameSite=Lax" },
      }
    };
  });
  s.GET("/", [&](clask::request& req) -> clask::response {
    auto session_id = req.cookie_value("session-id");
    nlohmann::json ctx;
    bool logged_in = false;
    if (!session_id.empty()) {
      auto now = std::chrono::steady_clock::now();
      std::lock_guard<std::mutex> lk(mu);
      auto it = sessions.find(session_id);
      if (it != sessions.end()) {
        if (it->second.expires_at > now) {
          const user& u = it->second.u;
          ctx["user"]["id"] = u.id;
          ctx["user"]["username"] = u.username;
          ctx["user"]["realname"] = u.realname;
          logged_in = true;
        } else {
          sessions.erase(it);
        }
      }
    }
    if (!logged_in && req.uri_params["err"] == "auth") {
      ctx["err"] = "auth";
    }
    return clask::response {
      .code = 200,
      .content = env.render(temp, ctx),
    };
  });
  s.run();
}
