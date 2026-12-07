# Fluxion Net

Web requests for games and the tools around them: a C core with a C3 module and
a C# layer over it.

A game asks a web API for its scores, its trophies or a file, and must not stop
while the answer comes. Here each request runs on a worker thread of the
client's, a few at a time, and the answers are collected on the thread that
asked, once a frame. A game's loop never waits for the network.

HTTP/1.1 is the library's own, over the system's sockets, with connections kept
alive and reused. HTTPS checks the server's certificate against the system's
trusted roots and the host's name: through Schannel, the system's own TLS, on
Windows, and through [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) (3.6, TLS
1.2 and 1.3, built into the core) on Linux and Android, with the roots read from
the system's bundle or folder (`/etc/ssl/certs/ca-certificates.crt` and its
kin; Android's `/apex/com.android.conscrypt/cacerts` and
`/system/etc/security/cacerts`).
Plain HTTP is refused unless the client is told to allow it: a game's requests
carry keys and scores.

## Use

```c
fx_net_client *net = fx_net_create(NULL);

fx_net_request scores;
fx_net_request_init(&scores, "https://api.example.com/scores?game=1&signature=...");
uint32_t asked = fx_net_send(net, &scores);

fx_net_request level;
fx_net_request_init(&level, "https://example.com/level2.bin");
level.save_to = "C:/Users/me/AppData/Roaming/game/level2.bin";
uint32_t saving = fx_net_send(net, &level);

// Each frame:
fx_net_done done[8];
size_t n = fx_net_update(net, done, 8);
for (size_t i = 0; i < n; i++) {
    if (done[i].error) log("%s: %s", fx_net_error_name(done[i].error), done[i].reason);
    else if (done[i].id == asked) show(done[i].response.status, done[i].response.body, done[i].response.body_len);
    fx_net_done_free(&done[i]);
}
fx_net_progress p;
if (fx_net_get_progress(net, saving, &p)) bar(p.received, p.has_total ? p.total : 0);
```

```csharp
using var net = new Client();
uint asked = net.Send(new Request("https://api.example.com/scores?game=1"));
// Each frame:
foreach (var done in net.Update())
    using (done) if (done.Error == NetError.Ok) Show(done.Status, done.BodyText);
```

## Pieces

| | What it is |
| --- | --- |
| `fx_net_client` | Sends, keeps what is on its way, and gives what has ended. `fx_net_send`, `fx_net_update` once a frame, `fx_net_cancel`, `fx_net_get_progress`, `fx_net_pending`. |
| `fx_net_request` | Its method, URL, headers, body and its type, how long it may take (`timeout_ms`, 30 s), the longest body it takes into memory (`max_body`, 64 MiB), how many redirects it follows (5), and `save_to` for a file. `fx_net_request_init` sets these. |
| `fx_net_response` | Its status (a 404 is an answer, not a failure), headers (`fx_net_header_find`), body, and size. |
| `fx_net_done` | A request that has ended: its `id`, its response or its `error`, and `reason`, the system's own word for what failed. The caller's to `fx_net_done_free`. |
| `fx_net_error` | `BAD_URL`, `NOT_SECURE`, `DNS`, `CONNECT`, `TLS`, `TIMEOUT`, `CANCELLED`, `TOO_LARGE`, `BROKEN`, `CANNOT_SAVE`, `OUT_OF_MEMORY`. |

A URL goes out as it is written: its path and query are not encoded again, so a
request signed over its URL arrives with the URL it was signed over.

An answer compressed with gzip or deflate (the two asked for) comes out plain;
the inflating is the library's own.

A body saved to a file is written as `<path>.part` and renamed when it is
whole; its folders are made. A file at the path is never half of one. Only a
success is saved: any other answer's body - a 404's page - is read into memory,
to say why.

`max_running` (4) is how many requests are on their way at once; the rest wait
their turn, in the order they were sent. A request being cancelled, or past its
time, stops within 20 ms: its worker waits on its socket in slices that short.

## Systems

| | |
| --- | --- |
| Windows | HTTP and HTTPS (Schannel). Tested. |
| Linux | HTTP and HTTPS (Mbed TLS). Tested (Ubuntu 24.04, under WSL). |
| Android | HTTP and HTTPS (Mbed TLS). Built and linked with the NDK (API 24); the same code as Linux's, not yet run on a device. |
| Browser (`wasm32-wasi`) | A request is the page's own `fetch`; see below. |

## In a browser

Built for `wasm32-wasi`, a request is the page's own `fetch`, and the same calls
ask and collect. `Code/EnginePlugins/Net/Implementation/Web/fluxion-net.js` is
the page's half - a dependant takes it from the build as
`dep.namedLazyPath("fluxion-net.js")` and installs it beside its module - and it
is one more glue for the platform's:

```js
import { Platform } from "./fluxion-platform.js";
import { Net } from "./fluxion-net.js";

await new Platform({ canvas }).run("./game.wasm", { with: [new Net()] });
```

The page's rules hold there. Another site answers only if it allows this page
to ask it (CORS), and a refusal looks to the page like a host that cannot be
reached: `CONNECT`, with the browser's own word in its console. The browser
sends its own user agent. A file saved to is written whole once the answer is,
into the program's own files.

## Speed

Against the Zig library this replaced, both run against one server on
127.0.0.1, best of three runs each (`zig build bench`, a 6-core laptop):

| Case | Zig | C | |
| --- | --- | --- | --- |
| a small GET, sent and collected | 47.0 µs | 39.2 µs | 17% less |
| a 1 KiB POST, echoed | 50.1 µs | 43.9 µs | 12% less |
| a 1 MiB body | 1.78 ms | 0.89 ms | half |
| 64 small GETs, 4 at a time | 972 µs | 888 µs | 9% less |
| `update` with nothing on its way | 38 ns | 4 ns | |
| a request with 8 headers queued and cancelled | 442 ns | 276 ns | 38% less |

A worker spins a moment before it sleeps, since a game's next request tends to
come right after its last answer; a body of known length is read straight into
the buffer it is given back in.

## Layout

| Folder | What is in it |
| --- | --- |
| `Code/EnginePlugins/Net/` | The C header (`fluxion_net.h`), the core (`Implementation/`: the client and HTTP, inflate, and the system's parts in `Win/`, `Posix/`, `Web/` and `NoImpl/`), the C3 module (`C3/`) and the C# layer (`Managed/Fluxion.Net/`). |
| `UnitTests/EnginePluginsTest/Net/` | The C, C3 and C# tests, against servers they run on this machine. |
| `Tools/Bench/` | The benchmark, and its server (`--serve`) for timing another client against the same one. |

## Build

```bash
zig build test [-- --internet]   # the C API against a server on this machine; with --internet, HTTPS too
zig build native                 # fluxion_net (shared) and fluxion_net_static
zig build test-c3 -Dc3c=<c3c>    # the C3 module
zig build test-managed           # the C# layer (.NET 10)
zig build bench [-- --out net.json]
```

Mbed TLS (Apache-2.0, used under that licence) is fetched only when the target
is not Windows or a browser: a Windows build neither downloads nor compiles it.
Its configuration changes are in `Implementation/Posix/fluxion_net_mbedtls_config.h`:
threading on, for the workers; key storage off, since a client keeps no keys.

The Zig API (`src/`) was replaced by this C core on 2026-12-07; a Zig program
uses the C header (`@cImport` or `addTranslateC`). Versions up to 0.2 are the
Zig library.

## Licence

BSD 2-Clause. See [LICENSE](LICENSE).
