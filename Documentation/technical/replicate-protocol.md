# Git Replicate Protocol Specification

## Overview

`git replicate` is a long-running command that fetches from a remote repository
on a configurable interval and emits a structured event stream describing ref
updates and new pack files. It is designed for building replication pipelines,
audit systems, and real-time synchronization tools.

### Design Goals

1. **Streaming**: Events are emitted as they occur, not batched at the end
2. **Non-destructive**: Never unpacks packfiles; enumerates `.idx` for metadata
3. **Efficient**: Minimal overhead; binary protocol by default
4. **Observable**: Every fetch produces a complete batch with start/end markers
5. **Resumable**: Sequence numbers and timestamps enable consumer checkpointing

### Use Cases

- Replicating repositories to secondary storage systems
- Building audit trails of repository changes
- Triggering CI/CD pipelines on ref updates
- Synchronizing repository metadata to search indices
- Implementing custom backup solutions

## Quick Start

```bash
# Single fetch with JSON output (good for testing)
git replicate --single-batch --json

# Continuous replication every 30 seconds
git replicate --remote origin --interval 30000

# Replication with object enumeration
git replicate --emit-objects=oids --json
```

## Command Line Interface

```
git replicate [<options>]

OPTIONS
    --remote <name>
        Remote to fetch from. Default: origin

    --interval <milliseconds>
        Time between fetch attempts. Default: 30000 (30 seconds)

    --heartbeat <milliseconds>
        Interval for emitting heartbeat events during idle periods.
        Default: 30000 (30 seconds)

    --json
        Emit JSON (newline-delimited) instead of binary protocol.
        Useful for debugging and simple consumers.

    --emit-objects=<mode>
        Control object OID emission from pack indices.
        Modes:
          none          - Don't emit object OIDs (default)
          oids          - Emit object OIDs only
          oids+offsets  - Emit object OIDs with pack offsets

    --emit-idx
        Emit raw .idx file contents as IDX_BLOB events.
        Useful for consumers that cannot access the filesystem.

    --single-batch
        Perform one fetch and exit. Useful for testing and
        cron-based replication.

    -v, --verbose
        Enable verbose output to stderr.
```

## Configuration

All options can be set via git config:

```ini
[replicate]
    remote = origin
    interval = 30000
    heartbeat = 30000
    protocol = binary    # or "json"
    emitObjects = none   # or "oids" or "oids+offsets"
    emitIdx = false
    maxBackoff = 300000  # max backoff on errors (5 minutes)
```

## Wire Protocol Specification

### Version

This document describes **Protocol Version 1**.

### Framing

All frames use the following structure (network byte order / big-endian):

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|            Length (32-bit)        |  Type  | Flags  |    Reserved     |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                              Payload                                  |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field    | Size    | Description                                |
|----------|---------|-------------------------------------------|
| Length   | 4 bytes | Payload length in bytes (excludes header) |
| Type     | 1 byte  | Event type identifier                     |
| Flags    | 1 byte  | Event-specific flags (reserved, set to 0) |
| Reserved | 2 bytes | Reserved for future use (set to 0)        |
| Payload  | N bytes | Event-specific payload                    |

### Primitive Types

| Type     | Encoding                                      |
|----------|-----------------------------------------------|
| u8       | 1 byte, unsigned                              |
| u16      | 2 bytes, big-endian, unsigned                 |
| u32      | 4 bytes, big-endian, unsigned                 |
| u64      | 8 bytes, big-endian, unsigned                 |
| oid      | 20 bytes (SHA-1) or 32 bytes (SHA-256)        |
| string   | u32 length + raw bytes (no null terminator)   |
| bytes    | u32 length + raw bytes                        |

### Hash Algorithm Identifiers

| ID | Algorithm |
|----|-----------|
| 1  | SHA-1     |
| 2  | SHA-256   |

### Event Types

#### STREAM_HEADER (0x01)

Emitted once at process start. Establishes protocol version and repository identity.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
| Version|HashAlgo|           Features (32-bit)       |                 |
+--------+--------+--------+--------+--------+--------+                 +
|                         Repository ID (32 bytes)                      |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field      | Type | Description                                    |
|------------|------|------------------------------------------------|
| version    | u8   | Protocol version (1)                           |
| hash_algo  | u8   | Hash algorithm (1=SHA-1, 2=SHA-256)            |
| features   | u32  | Feature bitmask (see below)                    |
| repo_id    | 32B  | Stable repository identifier                   |

**Feature Flags:**

| Bit | Name               | Description                          |
|-----|--------------------|--------------------------------------|
| 0   | JSON_DEBUG         | JSON protocol is enabled             |
| 1   | EMIT_PACK_OIDS     | Object OIDs will be emitted          |
| 2   | EMIT_IDX_BLOB      | Raw .idx blobs will be emitted       |

**Repository ID:** A 32-byte hash derived from the repository's `.git` directory
path and the remote URL. Provides a stable identifier across restarts.

---

#### BATCH_START (0x02)

Marks the beginning of a fetch batch.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                         Sequence Number (64-bit)                      |
+--------+--------+--------+--------+--------+--------+--------+--------+
|  Remote Name Length (32-bit)      |         Remote Name (string)      |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                        Started Timestamp (64-bit ns)                  |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field      | Type   | Description                              |
|------------|--------|------------------------------------------|
| seq        | u64    | Monotonically increasing batch number    |
| remote     | string | Name of the remote being fetched         |
| started_ns | u64    | Start time (nanoseconds since Unix epoch)|

---

#### REF_UPDATE (0x03)

Emitted for each ref that changed during the fetch.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|   Refname Length (32-bit)         |           Refname (string)        |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                            Old OID (20 or 32 bytes)                   |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                            New OID (20 or 32 bytes)                   |
+--------+--------+--------+--------+--------+--------+--------+--------+
|     Flags (16-bit)    |
+--------+--------+-----+
```

| Field   | Type   | Description                               |
|---------|--------|-------------------------------------------|
| refname | string | Full ref name (e.g., "refs/heads/main")   |
| old_oid | oid    | Previous OID (null OID if created)        |
| new_oid | oid    | New OID (null OID if deleted)             |
| flags   | u16    | Update flags (see below)                  |

**Ref Update Flags:**

| Bit | Name      | Description                              |
|-----|-----------|------------------------------------------|
| 0   | CREATE    | Ref was created (old_oid is null)        |
| 1   | DELETE    | Ref was deleted (new_oid is null)        |
| 2   | FORCE     | Non-fast-forward update                  |
| 3   | ANNOTATED | Points to an annotated tag object        |

---

#### PACK_ADD (0x04)

Emitted when a new pack file is detected after fetch.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Pack ID (OID)                                |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Index ID (OID)                               |
+--------+--------+--------+--------+--------+--------+--------+--------+
|        Object Count (32-bit)      |                                   |
+--------+--------+--------+--------+                                   +
|                         Pack Size in Bytes (64-bit)                   |
+--------+--------+--------+--------+--------+--------+--------+--------+
|     Path Length (32-bit)          |            Path (string)          |
+--------+--------+--------+--------+--------+--------+--------+--------+
| Source |
+--------+
```

| Field      | Type   | Description                                |
|------------|--------|--------------------------------------------|
| pack_id    | oid    | Pack checksum (from pack trailer)          |
| idx_id     | oid    | Index checksum (from idx trailer)          |
| count      | u32    | Number of objects in pack                  |
| size_bytes | u64    | Pack file size in bytes                    |
| path       | string | Relative path (e.g., "pack-abc123.pack")   |
| source     | u8     | How pack was obtained (1=fetch)            |

---

#### OBJECT_IN_PACK (0x05)

Emitted for each object in a new pack (when `--emit-objects` is enabled).

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Pack ID (OID)                                |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Object ID (OID)                              |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Offset (64-bit)                              |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field   | Type | Description                                   |
|---------|------|-----------------------------------------------|
| pack_id | oid  | Pack this object belongs to                   |
| obj_id  | oid  | Object identifier                             |
| offset  | u64  | Byte offset within pack (0 if not requested)  |

**Note:** Object type is not included to avoid parsing pack data. Consumers
can determine type by reading the object if needed.

---

#### IDX_BLOB (0x06)

Emitted when `--emit-idx` is enabled. Contains the raw `.idx` file contents.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Pack ID (OID)                                |
+--------+--------+--------+--------+--------+--------+--------+--------+
|       Index Bytes Length (32-bit) |         Index Bytes (raw)         |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field     | Type  | Description                              |
|-----------|-------|------------------------------------------|
| pack_id   | oid   | Pack this index belongs to               |
| idx_bytes | bytes | Raw contents of the .idx file            |

---

#### LOOSE_OBJECT (0x07)

Emitted for loose objects created during fetch (rare).

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Object ID (OID)                              |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                          Size (64-bit)                                |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field  | Type | Description                |
|--------|------|----------------------------|
| obj_id | oid  | Object identifier          |
| size   | u64  | Object size in bytes       |

---

#### BATCH_END (0x08)

Marks the end of a fetch batch. Consumers can checkpoint at this point.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                         Sequence Number (64-bit)                      |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                        Ended Timestamp (64-bit ns)                    |
+--------+--------+--------+--------+--------+--------+--------+--------+
|       Ref Updates (32-bit)        |         Packs (32-bit)            |
+--------+--------+--------+--------+--------+--------+--------+--------+
|        Objects (32-bit)           | Status |
+--------+--------+--------+--------+--------+
```

| Field       | Type | Description                              |
|-------------|------|------------------------------------------|
| seq         | u64  | Batch sequence number (matches start)    |
| ended_ns    | u64  | End time (nanoseconds since Unix epoch)  |
| ref_updates | u32  | Number of REF_UPDATE events in batch     |
| packs       | u32  | Number of PACK_ADD events in batch       |
| objects     | u32  | Number of OBJECT_IN_PACK events          |
| status      | u8   | 0=success, non-zero=error                |

---

#### HEARTBEAT (0x09)

Emitted periodically during idle time to keep connections alive.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|                        Current Timestamp (64-bit ns)                  |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field  | Type | Description                               |
|--------|------|-------------------------------------------|
| now_ns | u64  | Current time (nanoseconds since Unix epoch)|

---

#### ERROR (0x0A)

Emitted when an error occurs during fetch.

```
+--------+--------+--------+--------+--------+--------+--------+--------+
|           Error Code (32-bit)     |  Message Length   |   Message...  |
+--------+--------+--------+--------+--------+--------+--------+--------+
```

| Field   | Type   | Description                |
|---------|--------|----------------------------|
| code    | u32    | Error code (see below)     |
| message | string | Human-readable description |

**Error Codes:**

| Code | Description                    |
|------|--------------------------------|
| 1    | Remote not found               |
| 2    | Failed to create transport     |
| 3    | Failed to get remote refs      |
| 4    | Fetch failed                   |

---

## JSON Protocol

When `--json` is specified, events are emitted as newline-delimited JSON
objects. Each line is a complete JSON object.

### Example Output

```json
{"event":"stream_header","version":1,"hash_algo":"sha1","features":1,"repo_id":"3f4033770a61b3ffc2daa2077ac12e4bfcf9a8a2"}
{"event":"batch_start","seq":1,"remote":"origin","started_ns":1699900000000000000}
{"event":"ref_update","refname":"refs/heads/main","old_oid":"abc123...","new_oid":"def456...","flags":0}
{"event":"pack_add","pack_id":"...","idx_id":"...","count":42,"size_bytes":12345,"path":"pack-abc.pack","source":1}
{"event":"batch_end","seq":1,"ended_ns":1699900001000000000,"ref_updates":1,"packs":1,"objects":0,"status":0}
{"event":"heartbeat","now_ns":1699900031000000000}
```

### JSON Field Mapping

- OIDs are hex-encoded strings
- Timestamps are integers (nanoseconds)
- Byte arrays (like idx_bytes) are base64-encoded
- All other fields match their binary counterparts

---

## Event Ordering

Within a batch, events are emitted in this order:

1. `BATCH_START` (exactly once)
2. `REF_UPDATE` (zero or more, one per changed ref)
3. `PACK_ADD` (zero or more, one per new pack)
4. `OBJECT_IN_PACK` (zero or more, grouped by pack, if enabled)
5. `IDX_BLOB` (zero or more, one per pack, if enabled)
6. `BATCH_END` (exactly once)

Between batches:
- `HEARTBEAT` events may be emitted during idle intervals
- `ERROR` events may appear if fetch operations fail

---

## Consumer Implementation Guide

### Reading Binary Frames

```python
import struct

def read_frame(stream):
    header = stream.read(8)
    if len(header) < 8:
        return None

    length, event_type, flags, reserved = struct.unpack('>IBBH', header)
    payload = stream.read(length)

    return {
        'type': event_type,
        'flags': flags,
        'payload': payload
    }
```

### Checkpointing

Consumers should checkpoint after each `BATCH_END`:

1. Record the `seq` number and `ended_ns` timestamp
2. On restart, ignore batches with `seq` <= last checkpointed
3. Use `repo_id` from `STREAM_HEADER` to detect repository changes

### Handling Errors

- `ERROR` events within a batch indicate partial failure
- Check `status` in `BATCH_END` for overall batch status
- Implement exponential backoff when status indicates network errors

---

## Architecture

### Fetch Loop

```
┌─────────────────────────────────────────────────────────────┐
│                       git replicate                          │
├─────────────────────────────────────────────────────────────┤
│  1. Emit STREAM_HEADER                                       │
│  2. Capture initial ref/pack snapshots                       │
│  3. Loop:                                                    │
│     a. Emit BATCH_START                                      │
│     b. Perform fetch (transport_fetch_refs)                  │
│     c. Capture new ref/pack snapshots                        │
│     d. Diff snapshots, emit REF_UPDATE/PACK_ADD events       │
│     e. Optionally emit OBJECT_IN_PACK/IDX_BLOB               │
│     f. Emit BATCH_END                                        │
│     g. Sleep (emitting HEARTBEAT periodically)               │
└─────────────────────────────────────────────────────────────┘
```

### Pack Detection

Packs are detected by comparing `.idx` files before and after fetch:

1. Before fetch: enumerate all `objects/pack/*.idx`
2. Perform fetch (creates new pack files)
3. After fetch: enumerate again, diff to find new packs
4. Parse new `.idx` files for object count and OIDs

This approach avoids unpacking and works with thin packs.

---

## Source Files

| File                   | Description                              |
|------------------------|------------------------------------------|
| `replicate.h`          | Protocol constants, types, declarations  |
| `replicate.c`          | Frame builders, snapshot/diff logic      |
| `builtin/replicate.c`  | Command implementation, fetch loop       |

---

## Future Work

- [ ] Full ref update integration (currently uses simplified fetch)
- [ ] OBJECT_IN_PACK emission by parsing `.idx` files
- [ ] IDX_BLOB emission for filesystem-less consumers
- [ ] Exponential backoff on network errors
- [ ] Unix domain socket transport (in addition to stdout)
- [ ] Object type emission (requires light pack parsing)
- [ ] Repack detection (`--include-repack-events`)
- [ ] Sequence number persistence across restarts

---

## Changelog

### Version 1 (Initial)

- Binary and JSON wire protocols
- Events: STREAM_HEADER, BATCH_START/END, REF_UPDATE, PACK_ADD,
  OBJECT_IN_PACK, IDX_BLOB, LOOSE_OBJECT, HEARTBEAT, ERROR
- Ref and pack snapshot diffing
- Single-batch and continuous modes
