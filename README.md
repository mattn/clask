<img src="assets/clask.svg" alt="clask" width="128" align="right">

# clask

![C/C++ CI](https://github.com/mattn/clask/workflows/C/C++%20CI/badge.svg)

Very Very Experimental Web micro-framework like flask in C++.

*DO NOT USE THIS IN PRODUCTION*

## Usage

```cpp
#include "clask/core.hpp"

int main() {
  auto s = clask::server()
    .worker_count(32)
    .accept_queue_limit(4096)
    .socket_timeout(3000)
    .max_body_size(16 * 1024 * 1024);
  s.GET("/", [](clask::request& req) {
    return "OK!";
  });
  s.GET("/foo", [](clask::response& resp, clask::request& req) {
    resp.set_header("content-type", "text/html");
    resp.write("he<b>l</b>lo");
  });
  s.run();
}
```

`run()` uses a worker-pool runtime by default. Accepted sockets are queued, idle keep-alive connections stay in the event loop, and overloaded accepts return `503 Service Unavailable` instead of spawning unbounded threads.

## Reverse Proxy

```cpp
auto s = clask::server();
// /api/users?id=1 is forwarded to http://127.0.0.1:9000/v1/users?id=1
s.reverse_proxy("/api/", "http://127.0.0.1:9000/v1/");
s.run();
```

- `GET`/`HEAD`/`POST`/`QUERY` requests under the mount path are forwarded.
- Hop-by-hop headers are removed, `Host` is rewritten to the upstream, and `X-Forwarded-For`/`X-Forwarded-Host`/`X-Forwarded-Proto` are added. `X-Forwarded-Host`/`X-Forwarded-Proto` sent by the client are discarded, and the client address is appended to any existing `X-Forwarded-For` (earlier entries are client-controlled).
- The upstream response is streamed back as is, including chunked bodies. The client connection is closed after each proxied response.
- An unreachable upstream returns `502 Bad Gateway`, and a response that does not arrive within the timeout (third argument, default `30000` ms) returns `504 Gateway Timeout`.
- Only `http://` upstreams are supported.

## Runtime Tuning

`server_t` exposes a few knobs for the worker-pool based runtime:

```cpp
auto s = clask::server()
  .worker_count(32)
  .accept_queue_limit(4096)
  .socket_timeout(3000)
  .max_body_size(16 * 1024 * 1024);
```

- `worker_count(n)` sets the number of worker threads.
- `accept_queue_limit(n)` caps queued accepted sockets before returning `503 Service Unavailable`.
- `socket_timeout(ms)` sets socket send/receive timeout in milliseconds.
- `max_body_size(n)` caps the request body in bytes. A request declaring a larger
  `Content-Length` is answered with `413 Payload Too Large` before any of the body is
  buffered, so a client cannot make the server buffer unbounded memory. `0` disables
  the limit. The rejected body is then read and discarded with a bounded budget
  (1 second, 256 KiB) before the socket is closed, because closing a socket that
  still has unread data makes the kernel send `RST` and the client would lose the
  response that was just written.

### Client address behind a proxy

When clask runs behind a reverse proxy or tunnel (e.g. Cloudflare Tunnel), the socket
peer is the proxy. List the proxies you trust and the header that carries the client
address; `req.remote_addr` and the access log then show the real client:

```cpp
auto s = clask::server()
  .trusted_proxies({"10.244.0.0/16"})
  .real_ip_header("CF-Connecting-IP");  // default: X-Forwarded-For
```

The header is honored only when the connection comes from a trusted proxy, so other
clients cannot spoof their address. For a list header such as `X-Forwarded-For`, entries
are read from the right, skipping trusted proxies, and the first other address is used.
`example/file` exposes the same settings as `-trusted-proxy` (comma-separated) and
`-real-ip-header`.

The current worker-pool runtime supports HTTP keep-alive by routing only readable sockets to workers. Idle keep-alive connections stay in the event loop instead of occupying one worker thread each.

Reasonable defaults are used when these values are left unset:

- `worker_count()` defaults to roughly `2 * hardware_concurrency()`, with a fallback of `4`.
- `accept_queue_limit()` defaults to `worker_count * 64`.
- `socket_timeout()` defaults to `5000` milliseconds.
- `max_body_size()` defaults to `16 MiB`.

## Runtime Notes

- This runtime is intended to stay portable across Linux and Windows.
- The socket wait loop is abstracted so platform-specific implementations can be swapped later without changing the server API.
- Keep-alive is optimized for pooled workers by only dispatching readable sockets, not by pinning one worker per connection.

## TODO

* ~~Unescape paths in request~~
* ~~Unescape query parameters in request~~
* ~~Implement keep-alive~~
* ~~Serve static file~~
* Responses oriented classes such as JSON

## License

MIT

This product contains following third-party libraries:

* picohttpparser written by kazuho

## Author

Yasuhiro Matsumoto (a.k.a. mattn)
