#include <clask/core.hpp>
#include <inja.hpp>
#include <sqlite3.h>

int main() {
  sqlite3 *db = nullptr;
  int r = sqlite3_open("bbs.db", &db);
  if (SQLITE_OK != r) {
    throw std::runtime_error("can't open database");
  }
  std::ifstream file("schema.sql");
  std::stringstream buf;
  buf << file.rdbuf();
  std::string ss = buf.str();
  char* errmsg = nullptr;
  r = sqlite3_exec(db, ss.c_str(), nullptr, nullptr, &errmsg);
  if (SQLITE_OK != r) {
    ss = errmsg;
    sqlite3_free(errmsg);
    throw std::runtime_error("can't execute schema.sql: " + ss);
  }

  inja::Environment env;
  inja::Template temp = env.parse_template("./index.html");
  env.add_callback("escape", 1, [](inja::Arguments& args) {
    return clask::html_encode(args.at(0)->get<std::string>());
  });
  std::mutex db_mu;
  auto s = clask::server();

  s.GET("/", [&](clask::request& req) -> clask::response {
    nlohmann::json data;
    data["posts"] = nlohmann::json::array();
    auto sql = "select id, text from bbs order by created";
    {
      std::lock_guard<std::mutex> lk(db_mu);
      sqlite3_stmt *stmt = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
      int n = 0;
      int rc = SQLITE_OK;
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* id_text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const auto* body_text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        data["posts"][n]["id"] = id_text ? std::string(id_text) : std::string();
        data["posts"][n]["text"] = body_text ? std::string(body_text) : std::string();
        n++;
      }
      sqlite3_finalize(stmt);
      if (rc != SQLITE_DONE) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
    }
    return clask::response {
      .code = 200,
      .content = env.render(temp, data),
    };
  });

  s.QUERY("/search", [&](clask::request& req) -> clask::response {
    // RFC 10008: safe, idempotent query with the search term in the body.
    auto term = req.body;
    nlohmann::json data;
    data["posts"] = nlohmann::json::array();
    auto sql = "select id, text from bbs where text like '%' || ? || '%' order by created";
    {
      std::lock_guard<std::mutex> lk(db_mu);
      sqlite3_stmt *stmt = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
      sqlite3_bind_text(stmt, 1, term.c_str(), static_cast<int>(term.size()),
        (sqlite3_destructor_type) SQLITE_TRANSIENT);
      int n = 0;
      int rc = SQLITE_OK;
      while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* id_text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const auto* body_text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        data["posts"][n]["id"] = id_text ? std::string(id_text) : std::string();
        data["posts"][n]["text"] = body_text ? std::string(body_text) : std::string();
        n++;
      }
      sqlite3_finalize(stmt);
      if (rc != SQLITE_DONE) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
    }
    return clask::response {
      .code = 200,
      .content = data.dump(),
      .headers = {
        { "Content-Type", "application/json" },
      },
    };
  });

  s.POST("/post", [&](clask::request& req) -> clask::response {
    auto params = clask::params(req.body);
    auto q = params["text"];
    if (q.empty()) {
      return clask::response {
        .code = 400,
        .content = "Bad Request",
      };
    }
    auto sql = "insert into bbs(text) values(?)";
    {
      std::lock_guard<std::mutex> lk(db_mu);
      sqlite3_stmt *stmt = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
      sqlite3_bind_text(stmt, 1, q.c_str(), static_cast<int>(q.size()),
        (sqlite3_destructor_type) SQLITE_TRANSIENT);
      int rc = sqlite3_step(stmt);
      sqlite3_finalize(stmt);
      if (rc != SQLITE_DONE) {
        return clask::response { .code = 500, .content = "Database Error" };
      }
    }
    return clask::response {
      .code = 302,
      .headers = {
        { "Location", "/" },
      },
    };
  });

  s.run();
}
