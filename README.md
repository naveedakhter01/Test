# ftserver / ftclient — file transfer over TCP in C

A client and server that transfer files over TCP from a server to a client. The server serves files from a single directory and handles many clients concurrently. When the client already has an older copy of a file it downloads only the parts that changed (a delta), using the rsync rolling-checksum algorithm.

The only external dependency is the POSIX threads library (`-pthread`); the implementation otherwise uses just the C standard library and standard system headers.



## Features

- **Single-file download**: the client names a file and writes it locally.
- **Concurrency**: the server handles multiple simultaneous clients, each on its own thread, with bounded concurrency and graceful shutdown.
- **Integrity**: every transfer is verified end-to-end with a CRC-32; the client writes to a temporary file and atomically renames it into place only after the checksum matches, so a failed or corrupt transfer never leaves a bad file (and never clobbers a good existing copy).
- **Delta transfers** (the extra-credit feature): when a local copy exists, the client requests only the differences. Falls back to a full transfer automatically if needed.
- **Latency-aware protocol**: the bulk transfer is a one-way stream with no per-chunk round-trips, and `TCP_NODELAY` is set, so throughput is not limited by the link's round-trip time.
- **Robust framing**: a length-prefixed binary protocol with looping reads and writes; correctness does not depend on how TCP happens to split the stream.
- **Safety**: requested paths are canonicalized and confined to the served directory (directory-traversal attempts are refused).
- **Usability**: `--help` on both tools, a `--list` mode to see available files, and clear, timestamped logging.

## Building

Requirements: a C11 compiler (GCC or Clang), `make`, and a POSIX system (Linux, macOS, or a POSIX environment such as Cygwin/MSYS2 on Windows).


```sh
make            # builds ./ftserver and ./ftclient
make check      # builds everything and runs the unit + integration tests
make clean      # removes build artifacts
```


## Usage

### Server

```sh
./ftserver [options]
  -d, --dir DIR        directory to serve (default: current directory)
  -p, --port PORT      port to listen on, or 0 for an ephemeral port (default: 5050)
  -m, --max-conns N    max concurrent connections (default: 64)
  -v, --verbose        enable debug logging
  -h, --help           show help
```

Example — serve `/srv/files` on port 5050:

```sh
./ftserver -d /srv/files -p 5050
```

### Client

```sh
./ftclient [options] HOST REMOTE-FILE
./ftclient [options] --list HOST
  -p, --port PORT      server port (default: 5050)
  -o, --output PATH    local output path (default: basename of REMOTE-FILE)
  -b, --block SIZE     delta block size in bytes (default: 2048)
      --full           force a full transfer even if a local copy exists
  -l, --list           list files available on the server
  -v, --verbose        enable debug logging
  -h, --help           show help
```

Examples:

```sh
# Download report.bin into the current directory.
./ftclient -p 5050 server.example.com report.bin

# Download to a specific path.
./ftclient -o /tmp/report.bin server.example.com report.bin

# See what's available.
./ftclient --list server.example.com

# Re-download a file you already have: the client sends block signatures of the
# local copy and the server returns only the changed regions (delta). This is
# automatic whenever the output file already exists; use --full to disable it.
./ftclient -o /tmp/report.bin server.example.com report.bin
```

## Design

### Source overview

| File                          | Responsibility                                        |
|-------------------------------|-------------------------------------------------------|
| `src/net.{h,c}`               | socket setup; reliable, boundary-safe read/write      |
| `src/protocol.{h,c}`          | message framing and (de)serialisation                 |
| `src/checksum.{h,c}`          | CRC-32 and the rolling weak checksum                  |
| `src/delta.{h,c}`             | the rsync-style delta algorithm (socket-independent)  |
| `src/common.{h,c}`            | shared constants and thread-safe logging              |
| `src/server.c`                | accept loop, per-connection threads, request handlers |
| `src/client.c`                | request, reconstruction, verification, fallback       |

The wire format is specified in [`docs/PROTOCOL.md`](docs/PROTOCOL.md).

### Concurrency model

The server uses **one detached thread per connection**. This keeps each client
fully isolated: a slow or failed client only affects its own thread, and that
thread releases all of its resources (socket, file descriptors, memory maps,
buffers) on a single cleanup path before it ends. Compared with a single-threaded
`epoll` loop it is simpler to keep correct, and compared with `fork()` it avoids
per-request process overhead while still isolating per-connection state (there is
no shared mutable state — the served directory is read-only).

Supporting robustness details:

- `SIGPIPE` is ignored process-wide, so writing to a client that has disconnected
  returns an error to that one worker thread instead of killing the server.
- Concurrency is **bounded** (`--max-conns`); a connection over the limit is
  refused with a `SERVER_BUSY` error rather than growing threads without limit.
- On `SIGINT`/`SIGTERM` the server stops accepting and waits (briefly, with a
  timeout) for in-flight transfers to drain before exiting.

### Reliable, boundary-safe I/O

TCP is a byte stream: a single logical message can arrive split across several
`recv()` calls, or several messages can arrive in one. The protocol therefore
frames every message with an explicit length, and all I/O goes through
`read_full()` / `write_full()` helpers that loop until exactly the requested
number of bytes have moved (retrying on `EINTR`). Nothing in the code assumes
that message boundaries line up with TCP segment boundaries.

### Integrity and atomicity

The server streams the file and sends its CRC-32 as a trailer (`DONE`). The
client computes the CRC-32 of what it writes and compares. Crucially, the client
writes to a temporary file in the destination directory and only `rename()`s it
over the destination after the checksum verifies — an atomic operation on POSIX.
Consequences:

- A transfer that fails part-way leaves no partial file at the destination.
- An existing good copy is never destroyed unless a complete, verified new copy
  is ready to replace it (this also makes the delta feasible: the old copy is
  read while the new one is built alongside it).

### Delta transfers (efficient re-download)

This is the rsync algorithm; see [`src/delta.h`](src/delta.h) for the full
explanation. In brief: the client splits its old copy into fixed-size blocks and
sends a (weak rolling checksum, strong CRC-32) signature for each. The server
slides a one-byte-stepping window over the new file, cheaply testing the weak
checksum at every offset and confirming hits with the strong checksum. Matched
regions are sent as `COPY` instructions (and coalesced), and everything else as
`LITERAL` bytes. Because the window can match at any offset, the scheme handles
inserted and deleted bytes, not just in-place edits.

The delta logic is written against in-memory buffers and an output "sink"
abstraction with no knowledge of sockets, which is why it can be unit-tested
directly and reused by the server (with the new file `mmap`ped and a
socket-writing sink).

### Designing for limited bandwidth and latency

- The delta feature is the primary bandwidth optimisation for the
  repeated-transfer case described in the task.
- Bulk data is streamed without per-chunk acknowledgements, so the transfer is
  not throttled to one chunk per round-trip on a high-latency link.
- `TCP_NODELAY` avoids Nagle/delayed-ACK interactions that would otherwise add
  latency when small control frames are interleaved with data.
- Data is moved in large (64 KiB) chunks to amortise per-message overhead.

## Testing

```sh
make check
```

runs two layers:

- **Unit tests** (`tests/test_unit.c`) — exercise the internal algorithms with
  no network: CRC-32 against the known check vector, the rolling checksum
  against a recomputed reference at every offset, and the delta round-trip for
  many edit shapes (in-place change, insertion, deletion, append, completely
  different, empty, sub-block files). Each asserts byte-exact reconstruction.

- **Integration tests** (`tests/run_integration.sh`) — start a real server and
  drive the real client to verify observable behaviour:
  full transfers of text/binary/large files (byte-compared), **10 concurrent
  downloads**, a **delta transfer** that is checked both for correctness and for
  actually saving bandwidth, the **error path** (missing file) and the
  **security path** (a `../` traversal attempt is refused and creates no file),
  and the `--list` command.

### Memory checking

The code is written for clean memory behaviour (every allocation has a matching
free on all paths; the server cleans up per-connection state on a single exit
path). On Linux you can confirm this with:

```sh
make CC=gcc
valgrind --leak-check=full ./test_unit
# In one terminal:
valgrind --leak-check=full ./ftserver -d ./somedir -p 5050
# In another:
./ftclient -p 5050 127.0.0.1 somefile
# then Ctrl-C the server so it drains and exits cleanly.

# Or build with sanitizers:
make CC=gcc CFLAGS="-std=c11 -g -O1 -fsanitize=address,undefined \
  -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64 -Isrc -pthread"
```

## Assumptions and limitations

- **Trust / security model**: as stated in the task, content is not sensitive,
  so there is no authentication or encryption. The server does, however, confine
  requests to the served directory and refuses path-traversal attempts. CRC-32
  protects against accidental corruption, not deliberate tampering.
- **Availability / denial of service**: the task's non-adversarial model means
  DoS resistance is not a primary goal, but the server still bounds the obvious
  failure modes — a per-operation socket timeout drops connections that stop
  making progress, the request frame and the delta signature count are capped,
  and concurrency is bounded. One thing a blocking thread-per-connection model
  cannot fully prevent is a *deliberately trickling* client (one that reads or
  writes a few bytes just inside each timeout window): it can hold its one worker
  slot for a long time. Truly bounding that without penalising a genuinely slow
  link (which the task explicitly allows) needs either non-blocking/event-driven
  I/O — where a slow client costs no thread — or an enforced minimum-throughput
  policy; both are deliberate extensions beyond this scope.
- **Files are regular files in one directory.** Subdirectories, symlinks
  pointing outside the served directory, and special files are not served.
- **One request per connection.** The client opens a connection per file. This
  keeps the protocol and lifetime management simple; connection reuse would be a
  straightforward extension.
- **Delta memory**: the server `mmap`s the file being deltad, and the client
  `mmap`s its old copy; the client's uploaded signature list is held in memory.
  On a 32-bit host this bounds delta to files that fit the address space; larger
  files fall back to a full transfer automatically.
- **IPv4 listen.** The server binds IPv4; the client resolves IPv4 or IPv6.
- **Concurrency uses threads**, so an unhandled fault in one connection would, in
  principle, affect the process. The handlers are written defensively (all return
  codes checked, bounded allocations, no recursion on input) to avoid this.

## Project layout

```
.
├── Makefile
├── README.md
├── docs/
│   └── PROTOCOL.md          # byte-level wire protocol specification
├── src/
│   ├── common.{h,c}         # constants + logging
│   ├── net.{h,c}            # sockets + reliable I/O
│   ├── protocol.{h,c}       # framing + (de)serialisation
│   ├── checksum.{h,c}       # CRC-32 + rolling checksum
│   ├── delta.{h,c}          # rsync-style delta algorithm
│   ├── server.c
│   └── client.c
└── tests/
    ├── test_unit.c          # algorithm unit tests
    └── run_integration.sh   # end-to-end behaviour tests
```

## Notes on time and AI assistance

**Time spent:** approximately 3–4 hours, including design, implementation, testing, and documentation.

**AI assistance:** I used Claude as a coding assistant to help scaffold the modules, draft boilerplate code, write the tests and documentation, and review error/cleanup paths. I directed the design decisions (thread-per-connection model, length-prefixed framing, CRC checks, the rsync delta with a socket-independent core) and reviewed and tested all of the code. I used it because it speeds up the development and acts as a useful second pair of eyes on resource cleanup and edge cases, which is how I would use it day-to-day.

All code was compiled warning-free with `-Wall -Wextra -Wpedantic` and exercised with the included unit and integration tests.
