# Wire Protocol

This document is the authoritative specification of the bytes exchanged between
`ftclient` and `ftserver`. The reference implementation lives in
[`src/protocol.c`](../src/protocol.c) and [`src/protocol.h`](../src/protocol.h).

## Conventions

- The transport is a single TCP connection. One connection serves exactly one request (one file download, or one directory listing) and is then closed.
- All multi-byte integers are **unsigned big-endian** (network byte order) unless stated otherwise. They are serialised and parsed byte-by-byte, so the protocol does not depend on the host's endianness or on C struct padding.
- TCP is a byte stream with no message boundaries, so every message is framed with an explicit length (below) and both peers read/write in loops until a whole frame has been transferred. The protocol never assumes that one `send()` maps to one `recv()`.

## Message framing

Every message is an 8-byte header followed by a payload:

```
 byte:  0       1     2     3     4     5     6     7     8 ...
       +--------+-----------------+-----------------------+-----------
       | type   |   reserved (0)  |  payload length (u32) | payload...
       +--------+-----------------+-----------------------+-----------
```

| Field          | Size | Notes                                              |
|----------------|------|----------------------------------------------------|
| type           | 1    | message type (see below)                           |
| reserved       | 3    | must be zero; reserved for future flags            |
| payload length | 4    | big-endian `uint32`, number of payload bytes       |

A receiver rejects any frame whose declared payload length exceeds `FT_MAX_PAYLOAD` (64 MiB) to bound the memory a single frame can demand.

## Message types

| Name             | Value | Direction        | Meaning                                  |
|------------------|-------|------------------|------------------------------------------|
| `REQUEST`        | 1     | client → server  | request a file (full or delta)           |
| `LIST_REQUEST`   | 2     | client → server  | request the directory listing            |
| `FILE_HEADER`    | 10    | server → client  | metadata for the file being sent         |
| `LITERAL`        | 11    | server → client  | raw bytes to append to the output        |
| `COPY`           | 12    | server → client  | copy a span from the client's old file   |
| `DONE`           | 13    | server → client  | end of transfer + whole-file CRC-32      |
| `ERROR`          | 14    | server → client  | the request could not be served          |
| `LIST_REPLY`     | 15    | server → client  | directory listing                        |

## Payload layouts

### REQUEST (type 1)

```
 u8   version            protocol version (currently 1)
 u8   mode               0 = full transfer, 1 = delta transfer
 u16  reserved           0
 u32  blocksize          delta block size in bytes (0 for full)
 u32  num_blocks         number of block signatures that follow
 u16  name_len           length of the file name in bytes
 u8[name_len] name       requested file name (relative, no NUL terminator)
 then num_blocks repetitions of:
   u32 weak              rolling weak checksum of the client's block
   u32 strong            CRC-32 of the client's block
```

Block *i*'s signature describes the bytes of the client's old copy at offset `i * blocksize`. Only whole blocks are signed; a trailing partial block is not included (any matching new data is simply sent as literal).

### FILE_HEADER (type 10)

```
 u64  file_size          size of the file being transferred
 u32  mode_bits          POSIX permission bits (lower 9), advisory
 u32  reserved           0
 i64  mtime              modification time, seconds since the epoch, advisory
```

### LITERAL (type 11)

Payload is raw file bytes to append to the output, in order. A transfer may contain many LITERAL frames; none exceeds `FT_IO_CHUNK` (64 KiB).

### COPY (type 12)

```
 u64  offset             offset into the client's OLD file
 u32  length             number of bytes to copy from there
 u32  reserved           0
```

The client appends `old_file[offset .. offset+length)` to the output. Adjacent matches are coalesced by the server, so an unchanged region is usually one COPY.

### DONE (type 13)

```
 u32  file_crc           CRC-32 (IEEE) of the entire reconstructed file
 u32  reserved           0
```

The CRC is a trailer (not in FILE_HEADER) so the server can stream the file in a single pass. The client compares it against the CRC it computed while writing.

### ERROR (type 14)

```
 u32  code               error code (see below)
 u16  msg_len            length of the message
 u8[msg_len] message     human-readable description (no NUL terminator)
```

| Code | Name            | Meaning                                          |
|------|-----------------|--------------------------------------------------|
| 1    | NOT_FOUND       | file does not exist, cannot be opened, or resolves outside the served directory (uniform, so out-of-tree existence cannot be probed) |
| 2    | ACCESS_DENIED   | the resolved name is not a regular file (e.g. a directory) |
| 3    | BAD_REQUEST     | malformed request                                |
| 4    | UNSUPPORTED     | unsupported protocol version                     |
| 5    | SERVER_BUSY     | too many concurrent connections                  |
| 6    | INTERNAL        | server-side I/O or allocation failure            |

### LIST_REPLY (type 15)

```
 u32  count              number of entries
 then count repetitions of:
   u16 name_len
   u8[name_len] name     file name (no NUL terminator)
   u64 size              file size in bytes
```

## Exchange

### File download

```
client ──> REQUEST(name, mode, [signatures])
server ──> FILE_HEADER(size, ...)
server ──> LITERAL / COPY  (zero or more, in output order)
server ──> DONE(file_crc)
```

If the request cannot be served, the server replies with a single `ERROR` instead of `FILE_HEADER`. If the server hits an I/O error after `FILE_HEADER` has been sent, it closes the connection without `DONE`; the client treats any close before `DONE` as a failed transfer and discards the partial download.

- **Full transfer** (`mode = 0`): the server sends the whole file as `LITERAL`
  frames.
- **Delta transfer** (`mode = 1`): the server uses the supplied signatures to
  send unchanged regions as `COPY` and changed regions as `LITERAL` (see
  [`src/delta.h`](../src/delta.h) for the algorithm). The reconstruction is
  identical on the client side; only the mix of `COPY` vs `LITERAL` differs.

The client writes output to a temporary file, computes its CRC-32 as it goes, and only on a CRC match `rename()`s it into place. If a delta result fails the CRC check, the client reconnects and retries with a full transfer.

### Directory listing

```
client ──> LIST_REQUEST
server ──> LIST_REPLY(entries)   (or ERROR)
```

## Versioning

`REQUEST.version` lets the server reject a client speaking an incompatible protocol with `ERROR(UNSUPPORTED)`. The 3 reserved header bytes and the reserved fields in several payloads leave room for additive, backward-compatible changes; any incompatible change bumps `FT_PROTO_VERSION`.
