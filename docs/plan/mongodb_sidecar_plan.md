# MongoDB Native Sidecar Plan

[Back to README](../../README.md)

> **Status.** M0 to M3 are done (2026-12-16), except for publishing 0.1.0
> (§10). Written for the
> separate `eta-packages` repository and the Eta 0.4 SDK. This plan covers
> a MongoDB client for Eta, shipped as the native sidecar package
> `eta-mongodb` with the module `db.mongodb`. An implementer should be able
> to carry it out end to end without any other planning document.
>
> **Main design decision.** Documents cross between Eta and the sidecar as
> Eta values, converted directly to and from BSON in C++. An earlier
> version of this plan passed them as JSON text. §5.2 says why that was
> dropped.
>
> **Releases.** There is one first release, 0.1.0, after M3: connect, CRUD,
> cursors, aggregation, indexes, raw commands, bulk writes, transactions,
> cancellation and column reads. Nothing is published before that.
>
> **Known problems.** §11 gives each one its cause, the chosen solution and
> where it lands. Two of those still open are best fixed in Eta itself. 0.1.0 does not
> wait for those fixes.

---

## 1) Goals and non-goals

### Goals

1. Give Eta programs a MongoDB client as `(import db.mongodb)`. It
   covers connecting, CRUD, queries with cursors, aggregation, indexes
   raw commands, bulk writes and multi-document transactions.
2. Ship it as a **sidecar native package**, like `eta-duckdb` and
   `eta-http`. It needs no change to Eta, though it benefits from the Eta
   fixes proposed in §11.2.
3. Load lazily. The manifest declares its primitives, so a program
   that never calls MongoDB never loads the sidecar.
4. Represent documents the way `std.json` already does: objects as
   hash maps, arrays as vectors and strings as strings. A program that
   reads JSON over `net.http` and a program that reads MongoDB see the
   same shapes.
5. Keep BSON types that have no Eta equivalent (ObjectId, Date,
   Decimal128, Binary, Timestamp, Regex) **lossless** across a round
   trip, as small tagged values. Doubles stay doubles and integers stay
   integers. Integer width is kept when a read asks for it (§6.3).
6. Make handles safe to use from actors. A client handle can be passed
   to any actor VM in the process and used there concurrently.
7. Provide a column-shaped read, `mongo:find-columns`, for
   analysis work. It returns the same shape as `duckdb:query-columns`, so
   the results feed `std.stats`, `std.linalg` and `std.chart` directly.

### Non-goals (v1)

1. **No** client-side field-level encryption or Queryable Encryption.
   Both need `libmongocrypt` and a key-management setup.
2. **No** GridFS. Large binary blobs belong in object storage; see
   `s3_sidecar_plan.md`.
3. **No** change streams in v1. They are listed in M4.
4. **No** ODM or schema layer. Documents are plain data.
5. **No** Kerberos/GSSAPI or LDAP (PLAIN) authentication in v1.
   SCRAM-SHA-256, SCRAM-SHA-1 and X.509 cover Atlas and self-hosted
   deployments. AWS IAM authentication (`MONGODB-AWS`) is in M4.
6. **No** auto-import from the prelude.

---

## 2) Where this slots in the codebase

The package follows the `eta-duckdb` layout, as a sibling under `db/`.
Paths starting `src/`, `tests/`, `examples/` or `libs/` are inside
`db/mongodb/`.

| Concern | Path | Action |
| --- | --- | --- |
| Package manifest | `db/mongodb/eta.toml` | NEW |
| Package CMake driver | `db/mongodb/CMakeLists.txt` | NEW |
| Upstream fetch helper | `db/mongodb/cmake/FetchMongoC.cmake` | NEW |
| Sidecar staging helper | `db/mongodb/cmake/StageMongoSidecar.cmake` | NEW |
| Extension entry | `src/eta/mongodb/mongodb_extension.cpp` | NEW |
| Metadata (ids, versions) | `src/eta/mongodb/mongodb_metadata.h` | NEW |
| Primitive bindings | `src/eta/mongodb/mongodb_primitives.{h,cpp}` | NEW |
| Client/cursor registry (and sessions in M3) | `src/eta/mongodb/mongodb_registry.{h,cpp}` | NEW |
| BSON ⇄ Eta value codec | `src/eta/mongodb/mongodb_bson.{h,cpp}`, `mongodb_value_builder.h` | NEW |
| Option names and checks | `src/eta/mongodb/mongodb_options.{h,cpp}` | NEW |
| Error categories, redaction, logging | `src/eta/mongodb/mongodb_error.{h,cpp}` | NEW |
| Eta module | `src/db/mongodb.eta` | NEW |
| Built sidecars (not committed) | `libs/{amd64,arm64}/` | BUILD OUTPUT |
| Eta tests | `tests/eta/mongodb_*.test.eta` + `run_mongodb_eta_smoke.cmake` | NEW |
| C++ unit tests | `tests/unit/mongodb_extension_tests.cpp` (M0), `mongodb_bson_tests.cpp`, `mongodb_registry_tests.cpp` | NEW |
| Example | `examples/mongodb-trades.eta` | NEW |
| Package README | `db/mongodb/README.md` | NEW |
| Reference | `docs/mongodb.md` | NEW |
| Top-level build | `CMakeLists.txt`: `ETA_PACKAGES_MONGODB` option | EDIT |
| Release script | `scripts/release-package.cmake`: `mongodb` → `db/mongodb` | EDIT |
| Repository README | package table, build options, layout | EDIT |

This package changes nothing in the Eta repository; the fixes in §11.2 are
separate work there. The package builds against the
installed Eta SDK, through `find_package(Eta)` and
`cmake/EtaVersion.cmake`, as the other packages do.

---

## 3) Dependency: the MongoDB C driver

### 3.1 Choice

| Option | Verdict |
| --- | --- |
| **mongo-c-driver** (`libmongoc` + `libbson`), Apache-2.0 | **Chosen.** This is MongoDB's official driver and is maintained by MongoDB Inc. Its plain C ABI avoids C++ ABI coupling between MSVC, libstdc++ and libc++. `libbson` provides the BSON iterators and append functions the codec (§5.2) is written on. It uses native TLS on every platform (§3.3). |
| mongo-cxx-driver | Rejected. It is a C++ layer *on top of* the C driver, which means more ABI surface and nothing we need. |
| Speaking the wire protocol ourselves (OP_MSG over nng/sockets) | Rejected. SCRAM, TLS, server discovery and monitoring (SDAM), retryable writes and sessions are a large surface that we would then have to keep correct. |

### 3.2 Pin and release cadence

Checked on 2026-12-15 against
`https://github.com/mongodb/mongo-c-driver/releases`:

| Setting | Value |
| --- | --- |
| `ETA_MONGOC_VERSION` | `2.6.1`, released 2026-12-09 |
| `ETA_MONGOC_GIT_TAG` | `2.6.1` |
| Source | `https://github.com/mongodb/mongo-c-driver.git` |
| License | Apache-2.0. Releases must carry its `COPYING` and `THIRD_PARTY_NOTICES`. |

The 2.x line had five releases between 2026-11-03 and 2026-12-09 (2.5.8
to 2.6.1), so it is actively maintained. A CVE in the driver means a
sidecar rebuild with a new pin, and the release checklist (§9) includes
that step. If 2.6.1 is no longer current when M0 starts, use the latest
2.x and update this table.

### 3.3 Build configuration (`FetchMongoC.cmake`)

```cmake
include(FetchContent)

set(ENABLE_TESTS               OFF CACHE BOOL   "" FORCE)
set(ENABLE_EXAMPLES            OFF CACHE BOOL   "" FORCE)
set(ENABLE_MAN_PAGES           OFF CACHE BOOL   "" FORCE)
set(ENABLE_HTML_DOCS           OFF CACHE BOOL   "" FORCE)
set(ENABLE_UNINSTALL           OFF CACHE BOOL   "" FORCE)
set(ENABLE_STATIC              ON  CACHE STRING "" FORCE)  # link into eta_mongodb
set(ENABLE_SHARED              OFF CACHE BOOL   "" FORCE)
set(ENABLE_SASL                OFF CACHE STRING "" FORCE)  # no Kerberos in v1
set(ENABLE_CLIENT_SIDE_ENCRYPTION OFF CACHE STRING "" FORCE)
set(ENABLE_MONGODB_AWS_AUTH    OFF CACHE STRING "" FORCE)  # M4
set(ENABLE_SNAPPY              OFF CACHE STRING "" FORCE)
set(ENABLE_ZSTD                OFF CACHE STRING "" FORCE)
set(ENABLE_ZLIB                OFF CACHE STRING "" FORCE)
set(USE_BUNDLED_UTF8PROC       ON  CACHE BOOL   "" FORCE)  # SCRAM-SHA-256, non-ASCII passwords
if(NOT WIN32)
  set(ENABLE_PIC ON CACHE BOOL "" FORCE)                   # static, inside a shared library
endif()
set(ENABLE_SRV                 ON  CACHE STRING "" FORCE)  # mongodb+srv:// (Atlas)
if(WIN32)
  set(ENABLE_SSL WINDOWS CACHE STRING "" FORCE)            # SChannel
elseif(APPLE)
  set(ENABLE_SSL DARWIN  CACHE STRING "" FORCE)            # until the first macOS release (§11.1)
else()
  set(ENABLE_SSL OPENSSL CACHE STRING "" FORCE)
endif()

FetchContent_Declare(mongo_c_driver
  GIT_REPOSITORY https://github.com/mongodb/mongo-c-driver.git
  GIT_TAG        ${ETA_MONGOC_GIT_TAG}
  GIT_SHALLOW    TRUE
  EXCLUDE_FROM_ALL
  SYSTEM)
FetchContent_MakeAvailable(mongo_c_driver)
```

The sidecar links `mongoc::static`, so a release ships it as one file, as
`eta-http` does with libcurl. The driver is always built from the pinned
sources, as DuckDB is, so every build has the same driver.

SASLprep uses `utf8proc`, bundled with the driver, so ICU is not needed.

**M0 results (2026-12-16, Eta 0.4.2):**

| Question | Result |
| --- | --- |
| Builds through `FetchContent` from a shallow clone? | Yes, with MSVC 14.52 on Windows, and Clang 19 and GCC 13.4 on Ubuntu 22.04 |
| Does `mongodb+srv://` do DNS lookups? | Yes, on both. A unit test checks it |
| Anything extra to ship? | No. Windows uses only system DLLs and the VC++ runtime. Linux uses the system's `libssl.so.3`, `libcrypto.so.3` and `libresolv` |
| Sidecar size | 0.7 MB on Windows, 1.5 MB on Linux. It will grow as M1 uses more of the driver |

Found and handled on the way:

1. The driver adds its own CTest tests unless `BUILD_TESTING` is off.
   `FetchMongoC.cmake` turns it off for the driver only.
2. By default a Linux sidecar records the build machine's SDK folder as its
   library search path. The build removes it.
3. The Linux sidecar exported about 900 driver symbols. The build now keeps
   them private.

TLS and SCRAM are built in, but no connection has been made yet. That is M1.

---

## 4) Concurrency and handle model

1. **One `mongoc_client_pool_t` per `mongo:connect`.** The pool is
   thread-safe. Each primitive call pops a `mongoc_client_t`, runs
   the operation and pushes the client back. Clients are not
   thread-safe, so one is never used by two calls at once.
2. **Handles are numeric ids** in a process-wide registry guarded by
   a mutex, as `eta-duckdb` does. Numbers can be sent between actors,
   so a supervisor can open one pool and hand it to a worker pool
   (`std.actor`, `pool:*`). Ids are never reused within a process, so
   a stale id fails cleanly with `mongo:closed`. The registry mutex is
   held only to look an id up, never across a network call.
3. **Cursors** (and in M3, sessions) have their own registries. A
   cursor holds its client (popped from the pool) until the cursor is
   exhausted or closed, because getMore must go to the same server.
4. **A cursor belongs to the Eta runtime that opened it, not to a
   thread.** Eta's default actor scheduler is a thread pool, so an OS
   thread does not identify an actor. Each runtime that binds the sidecar
   gets a unique serial number, stored in its bound primitives, and a
   cursor records its owner's number. Use from another actor raises
   `mongo:wrong-actor`. Do not compare heap pointers: an address can be
   reused after an actor exits. Sessions follow the same rule.
5. **Pool exhaustion must not hang.** `maxPoolSize` bounds how many
   cursors can be open at once, and by default a pop waits forever for a
   free client: one actor holding that many open cursors would deadlock on
   its next call. The registry therefore counts the clients in use itself.
   It waits up to `waitQueueTimeoutMS` (30 s if the URI does not set it) and
   then raises `mongo:pool-exhausted`. The driver's own pool is created one
   larger than the user's `maxPoolSize`. The spare client is reserved for
   cancelling (item 9), which must work when every other client is busy.
6. **Closing.** `mongo:close!` marks the id closed and closes the client's
   cursors. Calls already running in other actors hold a reference to the
   pool (or cursor), and the last one to finish destroys it. At process
   exit the sidecar does **not** destroy pools or call `mongoc_cleanup()`:
   joining the driver's monitoring threads while a DLL is unloading can
   hang on Windows. The operating system reclaims everything.
7. **Entrypoint is per-runtime.** The SDK calls the entrypoint once
   for each runtime (main VM and every actor VM). `mongoc_init()` runs
   once per process behind a `std::once_flag`. Registration copies
   `eta-duckdb`'s `bind_to` pattern, including its
   `copies_callables_on_register` handling, so each call allocates on
   the heap of the runtime that made it.
8. **Blocking.** Calls block the calling actor, as DuckDB calls do. The
   scheduler hands a stalled thread's place to a new one, so other actors
   keep running. Every operation honours the timeouts in the URI and
   options (`serverSelectionTimeoutMS`, `socketTimeoutMS`, `maxTimeMS`).
   These are the upper bound on any wait.
9. **Cancelling (M3).** `(mongo:cancel-token client)` returns a numeric
   token, which can be sent between actors. Any operation accepts it as the
   option `'(cancel . token)`, and any actor can call
   `(mongo:cancel! token)`.
   - An operation with a token runs in a server session, its own or the one
     it was given, and the token records that session's id.
   - `mongo:cancel!` marks the token and sends `killSessions` for that
     session, on the spare client, to each data-bearing server the client
     knows. It repeats this until the operation returns or 5 s pass, in case
     the request overtakes the operation.
   - The waiting call then fails on the server. Because the token is marked,
     the error is reported as `mongo:cancelled`. An operation that had
     already succeeded still returns its result.
   - A cancelled token stays cancelled: later operations that use it fail at
     once. Tokens are freed when the client closes.
   - Limits: a user can kill their own sessions without extra privileges,
     but Atlas Free and Flex clusters do not support `killSessions`. There,
     and when the server cannot be reached, the timeouts in item 8 apply.
     Cancelling a write does not undo what it has already changed, unless it
     runs in a transaction.

---

## 5) Native sidecar: C++ surface

### 5.1 Manifest (`eta.toml`)

```toml
[package]
name = "eta-mongodb"
version = "0.1.0"
license = "Apache-2.0"
description = "MongoDB client for Eta (db.mongodb), backed by the MongoDB C driver."

[compatibility]
eta = ">=0.4.0, <0.5"

[native]
kind = "sidecar"
abi = "eta-native-v1"
id = "eta.mongodb.sidecar"
entry = "eta_register_mongodb_extension_v1"
# Declared primitives make the sidecar load on first call. Must match
# what the library registers (checked by a unit test, §7.1 U7).
primitives = [
  "%mongo-version/0",
  "%mongo-connect/2",
  "%mongo-close!/1",
  "%mongo-ping/1",
  "%mongo-list-databases/1",
  "%mongo-list-collections/2",
  "%mongo-command/4",
  "%mongo-insert/5",
  "%mongo-find/5",
  "%mongo-aggregate/5",
  "%mongo-cursor-next/2",
  "%mongo-cursor-close!/1",
  "%mongo-update/6",
  "%mongo-delete/5",
  "%mongo-count/5",
  "%mongo-distinct/6",
  "%mongo-index-create/5",
  "%mongo-index-drop/4",
  "%mongo-collection-drop/3",
  "%mongo-last-error/1",
  "%mongo-oid-new/0",
  "%mongo-oid-parse/1",
  "%mongo-oid->string/1",
  "%mongo-oid-timestamp/1",
  "%mongo-decimal-parse/1",
  "%mongo-decimal->string/1",
]
# M3 adds: %mongo-bulk-write/5, %mongo-find-columns/6,
# %mongo-session-start/2, %mongo-session-end!/1, %mongo-txn-start!/2,
# %mongo-txn-commit!/1, %mongo-txn-retry!/1, %mongo-cancel-token/1,
# %mongo-cancel!/1.

[[native.targets]]
triple = "x86_64-pc-windows-msvc"
artifact = "libs/amd64/eta_mongodb.dll"
sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
url = "https://github.com/lewismj/eta-packages/releases/download/mongodb-v0.1.0/eta_mongodb-x86_64-pc-windows-msvc.dll"

[[native.targets]]
triple = "x86_64-unknown-linux-gnu"
artifact = "libs/amd64/libeta_mongodb.so"
sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
url = "https://github.com/lewismj/eta-packages/releases/download/mongodb-v0.1.0/libeta_mongodb-x86_64-unknown-linux-gnu.so"

# aarch64-linux, x86_64/aarch64-darwin: as eta-duckdb, placeholder
# SHAs until those platforms are built.
```

### 5.2 Passing documents between Eta and the sidecar

Documents cross the boundary as **Eta values**. `mongodb_bson` converts
them directly, with no text in between:

- **Eta → BSON.** Walks hash maps, alists, vectors, lists, scalars and
  tagged values (§6.3) and appends to a `bson_t`.
- **BSON → Eta.** Walks a `bson_iter_t` and builds hash maps (or alists in
  `ordered` mode), vectors, scalars and tagged values with the SDK's
  factory functions (`eta/runtime/factory.h`, `hash_table_ops.h`).

**Why not JSON text.** The earlier version of this plan encoded with
`std.json` and parsed with libbson. Tests on Eta 0.4.1 ruled it out:

| Test | Result | Consequence |
| --- | --- | --- |
| `(json:write-string 2.0)` | `2` | A double would be stored as an integer, with no error |
| Read `{"z":1,"a":2}`, write it back | `a` before `z` | Key order is lost, so `ordered` reads would need a `std.json` change |
| int64 maximum through `json:read-string` and back | exact | No problem here |

The direct codec fixes both without touching `std.json`. It is also
expected to be faster, since nothing is formatted or parsed as text. It
costs an estimated 300–500 lines of C++.

Rules for the codec:

1. **Root everything while building, by construction.** Any heap allocation
   can trigger a collection, and a half-built hash map or vector held only
   in C++ is not visible to the collector. The codec allocates only through
   one small class, `ValueBuilder`, which owns a
   `heap.make_external_root_frame()` and roots every value it returns,
   strings included. `mongodb_bson.cpp` never calls the factory functions
   directly, and a CTest check searches the file to enforce that. The roots
   are released after each document is added to the rooted batch, so a large
   batch does not build up a large root list.
2. **Limit nesting.** Reject values nested deeper than 100 levels, the
   server's own limit. This also stops a cyclic Eta value from recursing
   forever; list walks need their own cycle check.
3. **Encode before any I/O.** Every argument is converted to BSON before a
   client is popped. A bad value therefore never leaves a half-finished
   operation, and no Eta value is used during a network call.
4. **Name the path in errors**, for example
   `mongo:insert: mongo:invalid-value: fills[3].px: cannot store a procedure`.
5. **Strings must be valid UTF-8**, which the codec checks with
   `bson_utf8_validate`. Keys containing a NUL byte are rejected.

`%mongo-cursor-next` returns a **whole batch** as a vector of up to `n`
documents, to keep the number of calls into the sidecar low.

### 5.3 Primitive surface

`client`, `cursor` and `session` are integer ids. `db`, `coll` and
`field` are strings. `filter`, `update`, `docs`, `pipeline` and `opts` are
Eta values (§6.3). `'()` as a filter or as options means "none", except
that updates and deletes refuse `'()` as a filter: it is also what an empty
list or a failed lookup gives, and it would match every document. Write
`(hash-map)` there. The sidecar converts and checks option names (§6.5).

| Primitive | Description |
| --- | --- |
| `%mongo-version` | Driver version string (`mongoc_get_version()`). |
| `%mongo-connect uri opts` | Parse `uri` (`mongodb://` or `mongodb+srv://`), apply pool options (TLS CA file, app name, `maxPoolSize`) and create the pool. Returns a client id. **Does not** contact the server. |
| `%mongo-close! client` | Close the client and its cursors (§4, item 6). |
| `%mongo-ping client` | `{ping: 1}` on `admin`. Returns `#t` or raises. Use it to fail fast. |
| `%mongo-list-databases client` | Vector of database names. `listDatabases` through `%mongo-command` gives the details. |
| `%mongo-list-collections client db` | Vector of collection names. |
| `%mongo-command client db cmd opts` | `runCommand`; returns the reply document. |
| `%mongo-insert client db coll docs opts` | `docs` is a vector. Uses `insert_one` when it has one element and `insert_many` otherwise. The codec adds a new ObjectId `_id` as the first field of any document without one. Returns the vector of `_id`s. |
| `%mongo-find client db coll filter opts` | Opts carry projection, sort, skip, limit, batchSize, maxTimeMS, hint, collation and `ordered`. Returns a cursor id. |
| `%mongo-aggregate client db coll pipeline opts` | Returns a cursor id. |
| `%mongo-cursor-next cursor n` | Vector of the next ≤ `n` documents, or `#f` when exhausted. `n` = 0 means the cursor's batch size. Returning `#f` closes the cursor. |
| `%mongo-cursor-close! cursor` | Close a cursor early. A no-op if it is already closed. |
| `%mongo-update client db coll filter update opts` | Opts carry `many`, `upsert`, `arrayFilters` and `replace`. An update document or a pipeline is accepted. When `replace` is set, the call uses `replace_one`. Returns `matched`, `modified` and `upsertedId`. |
| `%mongo-delete client db coll filter opts` | Opts carry `many`. Returns the number deleted. |
| `%mongo-count client db coll filter opts` | `count_documents`, or `estimated_document_count` when opts has `estimated`. |
| `%mongo-distinct client db coll field filter opts` | Vector of values. |
| `%mongo-index-create client db coll keys opts` | `keys` must keep key order (§6.4). Returns the index name. |
| `%mongo-index-drop client db coll name` | Drop one index. `"*"` is refused. |
| `%mongo-collection-drop client db coll` | Drop a collection. Missing collections are not an error. |
| `%mongo-last-error client-or-#f` | Last error text, or `#f`. |
| `%mongo-oid-new`, `%mongo-oid-parse text`, `%mongo-oid->string bytes`, `%mongo-oid-timestamp bytes` | Make an ObjectId, convert it between 24 hex digits and 12 bytes, and read its time. No client needed. |
| `%mongo-decimal-parse text`, `%mongo-decimal->string bytes` | Convert a Decimal128 between text and its 16 bytes. No client needed. |

Added in M3:

| Primitive | Description |
| --- | --- |
| `%mongo-bulk-write client db coll ops opts` | Ordered or unordered bulk of `insertOne`, `updateOne`, `updateMany`, `replaceOne`, `deleteOne` and `deleteMany` ops. Returns per-kind counts and `upsertedIds`. |
| `%mongo-session-start client opts` | Start a session (causal consistency on by default). Returns a session id. |
| `%mongo-session-end! session` | End the session and close its cursors. Aborts any open transaction, so there is no separate abort. |
| `%mongo-txn-start! session opts` | Start a transaction (read and write concern, commit time limit, and how long to keep trying). There is no read preference: MongoDB allows only the primary. |
| `%mongo-txn-commit! session` | Commit. Retries `UnknownTransactionCommitResult` until the time is up. |
| `%mongo-txn-retry! session` | After a conflict: abort, wait briefly and return `#t`, or raise the conflict's error once the time is up. Eta code cannot raise an error again with its tag, so the sidecar does. |
| `%mongo-find-columns client db coll filter paths opts` | One `(name type values)` per path (§6.6). |
| `%mongo-cancel-token client` | Create a cancel token (§4, item 9). Returns its id. |
| `%mongo-cancel! token` | Cancel the operations using the token. |

Sidecar-only options (`many`, `replace`, `estimated`, `ordered` and
`exactTypes` on reads and, from M3, `session` and `cancel`) are taken
out of `opts` before the rest is encoded, so they never reach the
server. A session id is looked up and applied with
`mongoc_client_session_append`, and the operation then runs on the
session's own client, not on one popped from the pool.

### 5.4 Errors

Every failure raises a runtime error whose message starts with a
stable prefix, `mongo:<operation>:` (as `duckdb:` errors do), followed
by the category and the driver's `bson_error_t` message. The category, taken
from `domain`/`code`, is also the error's tag, so a program can write
`(catch 'mongo:duplicate-key …)`, and `(catch 'runtime.error …)` still catches
every kind. All errors are raised in C++: an Eta-side `raise` would lose the
message when nothing catches it.

| Category | Source |
| --- | --- |
| `mongo:connection` | Server selection timeout, DNS/SRV failure, TLS handshake |
| `mongo:auth` | Authentication failed (18), or not authorized (13) |
| `mongo:duplicate-key` | Server code 11000/11001 |
| `mongo:write-conflict` | Code 112, or the `TransientTransactionError` label |
| `mongo:timeout` | `MaxTimeMSExpired` (50) or a socket timeout |
| `mongo:invalid-value` | The codec (§5.2) could not convert an argument. The message names the argument and the path. |
| `mongo:ambiguous-order` | A hash map with more than one key where order matters (§6.4) |
| `mongo:closed` | Use of a closed or unknown client, cursor or session id |
| `mongo:wrong-actor` | A cursor or session used from an actor other than the one that opened it (§4, item 4) |
| `mongo:pool-exhausted` | No free client within `waitQueueTimeoutMS` (§4, item 5) |
| `mongo:cancelled` | The operation's cancel token was cancelled (M3; §4, item 9) |
| `mongo:server` | Any other server error. `code` and `codeName` are kept in the message. |

Write errors on bulk and many-inserts report the index of the failing
operation. Retryable reads and writes are on by default (the driver's
default). The sidecar does not add its own retries.

### 5.5 Logging and secrets

1. Driver logging goes through `mongoc_log_set_handler` to the same
   channel `eta-lightgbm` uses. The default is `warning`. The
   `ETA_MONGODB_LOG` variable or a connect option sets the level.
2. Passwords in URIs are **never** logged or put into error messages.
   `%mongo-connect` errors print the URI with the userinfo removed
   (`mongodb://***@host`) and without options. The registry keeps only the
   pool. It does not keep the URI string. A URI with more than one `@` is
   refused: the driver takes the text after the first one for a host name, so
   the end of a password with an unescaped `@` would show up in later
   connection errors. U5 found this.
3. Programs read the URI from the environment themselves, with
   `(os:getenv "ETA_MONGODB_URI")`, as the docs and the example show.

---

## 6) Eta side: `db.mongodb`

### 6.1 Public API

```scheme
(module db.mongodb
  (export
    ;; connection
    mongo:version mongo:connect mongo:close! mongo:ping mongo:with-client
    mongo:list-databases mongo:list-collections mongo:command
    ;; collections (a plain record: client + db + name)
    mongo:collection mongo:collection?
    ;; CRUD
    mongo:insert-one! mongo:insert-many!
    mongo:find mongo:find-one
    mongo:update-one! mongo:update-many! mongo:replace-one!
    mongo:delete-one! mongo:delete-many!
    mongo:count mongo:estimated-count mongo:distinct
    mongo:aggregate mongo:aggregate-cursor
    ;; cursors
    mongo:cursor mongo:cursor-next mongo:cursor-close!
    mongo:cursor-for-each mongo:cursor->list
    ;; indexes, collections
    mongo:create-index! mongo:drop-index! mongo:drop-collection!
    ;; M3
    mongo:bulk-write! mongo:find-columns
    mongo:with-session mongo:with-transaction
    mongo:cancel-token mongo:cancel!
    ;; BSON types
    mongo:oid mongo:oid? mongo:oid->string mongo:oid-timestamp
    mongo:date mongo:date? mongo:date->epoch-ms
    mongo:int64 mongo:int64? mongo:int64->integer
    mongo:decimal mongo:decimal? mongo:decimal->string
    mongo:binary mongo:binary? mongo:timestamp mongo:regex
    mongo:last-error))
```

### 6.2 Quick start

```scheme
(import db.mongodb)

(define client (mongo:connect (or (getenv "ETA_MONGODB_URI")
                                  "mongodb://localhost:27017")))
(define trades (mongo:collection client "desk" "trades"))

(mongo:insert-many! trades
  (list (hash-map "sym" "ES" "qty" 2  "px" 5021.25)
        (hash-map "sym" "NQ" "qty" -1 "px" 17880.5)))

(mongo:find trades (hash-map "qty" (hash-map "$gt" 0))
            '((sort . (("px" . -1))) (limit . 10)))
;; => (#hashmap{"_id" #(mongo:oid #u8(102 80 …)) "sym" "ES" "qty" 2 "px" 5021.25})

(mongo:aggregate trades
  (vector (hash-map "$group" (hash-map "_id" "$sym"
                                       "n" (hash-map "$sum" 1)))))

(mongo:close! client)
```

`mongo:find` returns every matching document as a list. For a large
result set, use `mongo:cursor` or `mongo:cursor-for-each`, which pull
batches of `batch-size` documents (default 1000).

### 6.3 Value mapping (normative)

| BSON | Eta (read) | Eta (write) accepts |
| --- | --- | --- |
| document | hash map (string keys) | hash map, or **alist** (keeps order, §6.4); string or symbol keys |
| array | vector | vector, or a non-empty proper list that is not an alist |
| string | string | string, symbol (written as string) |
| int32 / int64 | exact integer (see `exact-types` below) | exact integer: int32 if it fits, int64 otherwise |
| double | flonum | flonum, always as a double (`2.0` stays a double) |
| bool | `#t` / `#f` | `#t` / `#f` |
| null | `'()` | `'()` (same as `std.json`) |
| ObjectId | `#(mongo:oid <12-byte bytevector>)` | same; `(mongo:oid "hex")` makes one |
| Date | `#(mongo:date epoch-ms)` | same; `(mongo:date (time:now-ms))` is the current time |
| int64 that fits int32 | exact integer, or `#(mongo:int64 n)` with `exact-types` | `#(mongo:int64 n)` |
| Decimal128 | `#(mongo:decimal <16-byte bytevector>)` (exact) | same; `(mongo:decimal "1.10")` makes one |
| Binary | `#(mongo:binary subtype bytevector)` | same; a bare bytevector means subtype 0 |
| Timestamp | `#(mongo:timestamp t i)` | same |
| Regex | `#(mongo:regex pattern flags)` | same |
| MinKey / MaxKey / undefined / DBPointer / code / symbol | `#(mongo:other "<canonical extended JSON>")` | same (round-trips unchanged) |

**Tagged values are plain vectors** whose first element is one of the
`mongo:` symbols above. Programs should use the constructors, predicates
and accessors (§6.1) rather than the vector layout. The alternatives were
tested on Eta 0.4.1:

| Representation | `equal?` by content | Sent between actors | Built from C++ |
| --- | --- | --- | --- |
| Tagged vector | yes | yes | yes |
| `term` (compound term) | **no** | **no** (`%actor-send` rejects it) | yes |
| `define-record-type` | yes | not tested | awkward: a record is a vector with a generated tag that the sidecar would have to learn |

Tagged vectors also work as hash-map keys, so an ObjectId can index a map.

**ObjectIds and decimals hold bytes, not text.** Eta never frees a string
(§11.2, X1), and every document has a different `_id`. Text ids would
therefore leak at least 145 bytes per document read. Bytevectors are
collected normally. The cost is that a printed ObjectId is not readable, so
programs show it with `mongo:oid->string`, which does make a string.
Bytevectors inside tagged vectors were checked on Eta 0.4.1 for `equal?`,
for use as map keys and for sending between actors.

Consequences to document:

1. **A tag never collides with data read from MongoDB**, because reads
   never produce symbols in any other position. On write, a vector that
   starts with one of these symbols is always taken as a tagged value. If
   it is malformed, it raises `mongo:invalid-value` rather than being
   stored as an array.
2. **Integer width is kept only on request.** By default an int64 that fits
   in int32 reads as a plain integer, and writing it back stores an int32.
   MongoDB compares the two as equal, but `$type` queries, schema validation
   and typed clients can tell them apart. Two ways to avoid the change:
   - Change fields with `mongo:update-one!` and `$set`. The server leaves
     every other field as it was. The docs recommend this first.
   - To read a whole document and write it back, read it with
     `'(exact-types . #t)`. Small int64s then come back as
     `#(mongo:int64 n)`, and the round trip is exact. It is not the default
     because arithmetic on such a field needs `mongo:int64->integer`.
3. **Alist or array?** A non-empty proper list whose elements are all
   pairs with a string or symbol `car` is a document. So
   `(("ES" 1) ("NQ" 2))` is a document, not an array of lists. Use
   vectors for arrays to avoid the question.
4. **`'()` is null, not an empty array or document.** Write `#()` or
   `(hash-map)` for those. The exception is a top-level filter or options
   argument, where `'()` means "none".
5. **Field names beginning with `$`** are passed through as they are, in
   both directions. Extended JSON wrappers such as `{"$oid": …}` are not
   interpreted.

### 6.4 Key order

BSON documents are ordered, and order matters for sort specs, index
keys and commands (`{a: 1, b: -1}` is not the same index as
`{b: -1, a: 1}`). Eta hash maps are unordered. Therefore:

1. Every write-side argument accepts an **alist**, which is encoded in
   its own order. The docs use alists for `sort`, `hint`, index `keys` and
   commands, and the sidecar **rejects a hash map with more than one
   key** for those arguments, raising `mongo:ambiguous-order`. The same goes
   for `$sort` at any depth, and for `sortBy` in a pipeline. Elsewhere a
   hash map's keys are written in sorted order, so equal maps always give
   equal documents. MongoDB compares embedded documents in order, so without
   this an equality filter on one could miss.
2. The read side returns hash maps by default. The option
   `'(ordered . #t)` on `find`, `aggregate` and `cursor` makes the codec
   build **alists** in server order instead. An empty document is still
   an empty hash map in this mode, since `'()` would read as null.

### 6.5 Options

Options are alists with symbol keys. The sidecar converts them from
Eta naming to the driver's camelCase (`'batch-size` ↔ `batchSize`,
`'max-time-ms` ↔ `maxTimeMS`). Only option names are converted, never
keys inside an option's value. Unknown option keys raise an error rather
than being passed through silently, which catches typos such as `'limt`.

### 6.6 Column reads for analysis (M3)

```scheme
(mongo:find-columns trades (hash-map) '("sym" "px" "qty"))
;; => (("sym" string #("ES" "NQ"))
;;     ("px"  double #(5021.25 17880.5))
;;     ("qty" int    #(2 -1)))
```

This has the same shape as `duckdb:query-columns`. Missing fields
are `#f`. Dotted paths (`"fill.px"`, `"fills.0.px"`) are allowed. A column's
type is the narrowest that holds all of it: `int`, `double`, `date` (epoch
milliseconds), or `string` for anything else and for mixtures. The sidecar reads
the cursor itself, with a projection pushed down to the server.

---

## 7) Test plan

### 7.1 C++ unit tests (no server needed)

| # | Test | Pass condition |
| --- | --- | --- |
| U1 | BSON → Eta (`ordered`, `exact-types`) → BSON for every type in §6.3 | byte-identical |
| U2 | Eta → BSON of `2.0`, `2`, 2³¹, the int64 limits and `(mongo:int64 2)` | double, int32, int64, int64, int64 |
| U3 | Decode 1 000 generated documents (fixed seed) with a collection forced at every allocation (`heap.set_gc_torture(true)`), plus the source check for direct factory calls | each result equals a decode without forced collections; no direct calls |
| U4 | Invalid input: a procedure, a cyclic list, invalid UTF-8, a malformed tagged vector, nesting over 100 | `mongo:invalid-value` naming the path; no crash |
| U5 | URI redaction | the password never appears in any error text produced by a failed connect |
| U6 | Registry: ids never reused; closed ids; close while another thread is in a call | `mongo:closed` after close; the running call finishes; the pool is freed once |
| U7 | Declared vs registered primitives | the set in `eta.toml` equals the set the entrypoint registers |

### 7.2 Eta tests against a live server

The tests run when `ETA_MONGODB_TEST_URI` is set. Otherwise they are
skipped, and CTest reports them as skipped rather than passed. CI starts no
MongoDB server, so it skips them. They are run by hand on Windows and Linux
before each release, against an installed MongoDB set up as a single-node
replica set, which the transaction tests need. Each run uses its own database name (`eta_test_<pid>_<time>`) and
drops it afterwards.

| # | Test | Pass condition |
| --- | --- | --- |
| E1 | connect, ping, close; using the client after close | ping `#t`; then `mongo:closed` |
| E2 | insert-one / find-one round trip of every type in §6.3, including a `2.0` field | `equal?` to the original; `$type` on the server reports `double` |
| E3 | insert-many 10 000 docs; cursor with batch-size 500 | 10 000 docs in 20 batches; cursor closed at the end |
| E4 | update-one/many, upsert, replace, delete-one/many | reported counts match the documents actually changed |
| E5 | unique index + duplicate insert | `mongo:duplicate-key` raised |
| E6 | sort by an alist with two keys; hash map with two keys for sort | correct order; `mongo:ambiguous-order` |
| E7 | aggregate `$group`/`$sort` | expected groups |
| E8 | bulk-write mixed ordered, with one failing op | earlier ops applied; error names the failing index |
| E9 | transaction commit and abort | committed writes visible; aborted writes not |
| E10 | two actors share one client id, 1 000 inserts each | 2 000 documents; no crash; one pool |
| E11 | cursor used from a second actor; more open cursors than `maxPoolSize` | `mongo:wrong-actor`; `mongo:pool-exhausted`, not a hang |
| E12 | find-columns on mixed int/double field | type `double`, values exact |
| E13 | `maxTimeMS` 1 on a slow `$where`/sleep | `mongo:timeout` |
| E14 | cancel a 60 s aggregation from another actor, with every ordinary pool client in use; then reuse the token and the client | `mongo:cancelled` within 2 s; the token fails at once; the client still works |
| E15 | an int64 `5` read with `exact-types` and written back with replace-one; then without it | `$type` is `long`; then `int` |

### 7.3 Performance (recorded, not gated in v1)

| # | Measurement |
| --- | --- |
| P1 | Read 100 000 small documents: time in the driver and time building Eta values |
| P2 | `find-columns` for 1 000 000 docs × 3 numeric fields, against `duckdb:query-columns` over the same data in Parquet |
| P3 | Process memory while reading 1 000 000 and then 5 000 000 documents that differ only in `_id` and a decimal field |

**Results** (2026-12-16, Windows, MongoDB 9.0.9 on the same machine, best of
three):

| # | Result |
| --- | --- |
| P1 | 100 000 documents of 4 fields: 262 ms as a list. The driver and one column take 68 ms, so most of the time goes into building Eta values |
| P2 | `find-columns` 1 017 ms; DuckDB over the same data in Parquet 50 ms |
| P3 | 1 000 000 documents: peak 975 MB. 5 000 000: peak 997 MB. It levels off, at the point where Eta's heap limit, which misses the contents of maps (§11.2, X4), starts a collection |

---

## 8) Documentation deliverables

1. `db/mongodb/README.md`, in the same shape as the DuckDB README: a
   table of opening, CRUD, cursors, types and errors.
2. `docs/mongodb.md`, the reference. It covers the §6.3 value mapping and
   §6.4 key order prominently, because those are the parts that surprise
   people.
3. `README.md`: a row in the package table, the `ETA_PACKAGES_MONGODB`
   build option and the layout entry.
4. `examples/mongodb-trades.eta`: insert fills and aggregate P&L by
   symbol. It also reads a column into `std.stats`. The live test runs it.
   It draws no chart: `std.chart` needs a UI to show it in.
5. `docs/mongodb.md` also has a short "Large reads" section: project only
   the fields you need, prefer codes and numbers to long unique text, set
   `ETA_HEAP_SOFT_LIMIT` to bound uncollected garbage, and the status of the
   Eta fixes in §11.2.

---

## 9) Build and packaging touchpoints

1. `db/mongodb/CMakeLists.txt`: copy it from `eta-duckdb` (the Eta SDK
   lookup, module library, exported symbols and unit-test target), enable
   C as well as C++, swap the upstream for §3.3, and stage into
   `libs/<arch>/`.
2. Top-level `CMakeLists.txt`: `option(ETA_PACKAGES_MONGODB … ON)` and its
   `add_subdirectory`.
3. `scripts/release-package.cmake`: map `mongodb` to `db/mongodb`, and add
   it to the usage and error messages.
4. `.github/workflows/ci.yml`: no change. It builds the package and runs the
   tests that need no server.
5. Release with `scripts/release-package.*` on Windows and Linux, then tag
   `mongodb-v0.1.0` and upload `dist/`, as README.md describes. The
   script records the SHA-256s. Also upload the driver's `COPYING` and
   `THIRD_PARTY_NOTICES`.
6. Release checklist: one line, "check mongo-c-driver advisories;
   bump pin if any".
7. `eta.toml` says `license = "Apache-2.0"`, matching `LICENSE.txt`. The
   other four manifests in the repository say MIT (§11.1, problem 6).

---

## 10) Phased delivery

### M0: Scaffolding (done 2026-12-16; results in §3.3)

1. Confirm the pin (§3.2) and the two build questions in §3.3.
2. Copy the `eta-duckdb` skeleton. Add `eta.toml` with placeholder
   SHAs, an entrypoint that registers `%mongo-version` only, and the
   `(module db.mongodb …)` stub. Declare each primitive in `eta.toml` as
   it is implemented.
3. Build against the fetched driver on Windows and Linux.

Gate: `(import db.mongodb)` then `(mongo:version)` loads the sidecar
lazily and prints the driver version. U7 passes.

### M1: Codec, connect, CRUD, cursors

1. The codec first (§5.2), with U1–U4. Everything else depends on it, and
   it needs no server.
2. Registry (§4), errors (§5.4), redaction (§5.5), with U5 and U6.
3. Primitives for connect, close, ping, insert, find, cursor-next,
   cursor-close, update, delete, count, collection-drop, command,
   last-error and the ObjectId and decimal conversions. (The tests need the last few to clean up after themselves.)
4. Wrapper: tagged values (§6.3), key order (§6.4), options (§6.5), CRUD
   and cursor API.
5. Tests E1–E4, E10, E11 and E15.

Gate: U1–U7, E1–E4, E10, E11 and E15 green on Windows and Linux, with E10
run 20 times.

**Results (2026-12-16, Eta 0.4.2):**

| Check | Windows (MSVC, MongoDB 9.0.9) | Linux (Clang 19 and GCC 13) |
| --- | --- | --- |
| U1–U7 | pass | pass, also with address and undefined-behaviour sanitizers |
| E1–E4, E10, E11, E15 | pass, also with Eta's collector forced often (`ETA_GC_TORTURE=500`) | pass, the same |
| E10, 20 runs | 20 of 20 | 20 of 20 |
| Sidecar size | 1.4 MB | 2.2 MB |

Known limit: an actor that ends with a cursor open keeps that cursor's
connection until the client is closed. `mongo:find` and
`mongo:cursor-for-each` always close theirs, unless the actor is killed
while they run.

### M2: Aggregation, indexes

1. Aggregate, distinct, index create/drop, list-databases and
   list-collections. Tests E5, E6, E7 and E13.
2. Performance runs P1 and P3, with the numbers recorded in §7.3. P3 must
   level off; if it keeps growing, something in the codec still makes a
   string per document.

Gate: E5, E6, E7 and E13 green on Windows and Linux, and P3 levels off.

### M3: Bulk writes, transactions, cancellation, columns; release 0.1.0

1. Bulk write. Test E8.
2. Session and transaction primitives. `mongo:with-transaction`
   retries the whole body on `TransientTransactionError`, up to a
   bounded time (120 s by default, as the drivers spec says). Test E9.
3. Cancel tokens (§4, item 9), which reuse the session code. Test E14.
4. `mongo:find-columns` (§6.6). Test E12 and performance run P2.
5. README, reference and example (§8). Packaging (§9). Correct the licence
   field in the other manifests (§11.1, problem 6).

Gate: every test in §7 green on Windows and Linux. A project that depends on
the `mongodb-v0.1.0` tag builds and runs the example on both.

**Results of M2 and M3 (2026-12-16, Eta 0.4.2, MongoDB 9.0.9):**

| Check | Windows (MSVC) | Linux (Clang 19, GCC 13) |
| --- | --- | --- |
| Unit and smoke tests | pass | pass, unit tests also with sanitizers |
| E1-E15 (22 live tests) | pass | pass, also with `ETA_GC_TORTURE=500` |
| E10, 20 runs | 20 of 20 (M1) | 20 of 20 |

Left: commit, tag `mongodb-v0.1.0`, upload `dist/`, and then build a project
that depends on the tag, on both platforms.

### M4 (optional, later)

1. Change streams (`mongo:watch`) delivered to an actor mailbox.
2. `MONGODB-AWS` authentication, which shares the credential chain
   with `net.s3`.
3. `find-columns` in C++, if P2 calls for it.

---

## 11) Known problems and proposed solutions

Measurements are from Eta 0.4.1 on Windows x64, 2026-12-15. Causes in Eta
were found by reading the source in the `eta` repository. Problems
1, 2, 3 and 5 in §11.1 are solved as of M1, and X2 in
§11.2 is fixed in Eta. The rest are proposals.

### 11.1 Solved in this package

| # | Problem | Solution | Where | Proved by |
| --- | --- | --- | --- | --- |
| 1 | An int64 that fits int32 is stored as int32 after a read and write | `exact-types` reads; recommend `$set` updates (§6.3) | M1 | U1, E15 |
| 2 | Each document read leaks its `_id` text, because Eta never frees strings | Hold ObjectIds and decimals as bytes (§6.3). Text fields still need X1 | M1 | P3 |
| 3 | A missed GC root in the codec corrupts data, rarely and silently | All allocation goes through `ValueBuilder`, checked by forced collections (§5.2) | M1 | U3 |
| 4 | A running operation can't be cancelled; `pool:cancel!` only drops queued jobs | Cancel tokens built on `killSessions` (§4, item 9) | M3 | E14 |
| 5 | Open cursors can use up the pool and block forever | The registry counts clients, with a timed wait (§4, item 5) | M1 | E11 |
| 6 | Four manifests (`eta-duckdb`, `eta-lightgbm`, `eta-http`, `hello_world`) say MIT, but `LICENSE.txt` and the README say Apache 2.0 | Set all of them to `Apache-2.0`. Published tags keep the old text; each package is corrected from its next release | M3 | review |
| 7 | macOS: Secure Transport is deprecated by Apple and has no TLS 1.3 | Build macOS with OpenSSL (below) | first macOS release | TLS connection test on macOS |

**macOS TLS.** No package ships a macOS build today, so nothing is blocked.
Before the first one, replace `ENABLE_SSL DARWIN` with a static OpenSSL 3
built from pinned sources by a shared `cmake/FetchOpenSSL.cmake`. `eta-http`
needs the same thing: it uses Secure Transport with curl 8.13.0, and curl
removed that backend in 8.15.0. A static OpenSSL does not read the macOS
Keychain, so the sidecar defaults `tlsCAFile` to `/etc/ssl/cert.pem`, the
root list macOS provides, unless the URI or options name another. Check in
that release that the file is still there. An OpenSSL advisory then also
means a sidecar rebuild.

### 11.2 Better solved in Eta

These affect every Eta program, not only this package. X1 and X4 are
proposals for the `eta` repository, in that order.

| # | Problem | Proposed for | Needed by 0.1.0? |
| --- | --- | --- | --- |
| X2 | A finished actor's memory is not freed | **Fixed** in `eta` (`6e3f0f32`), after 0.4.2 | No |
| X3 | `json:write-string` writes `2.0` as `2` | Dropped: intended in Eta, and the same number in JSON | No, the codec avoids JSON |
| X1 | Strings are never freed | 0.5.0 | No, but large text reads need it |
| X4 | The heap limit does not count the contents of vectors and maps | 0.5.0 | No |

X1 and X4 change classes that sidecars compile in from the SDK headers
(`InternTable`, `Heap`). They must wait for a minor release, which every
package is rebuilt for anyway.

**X2. Free an actor's runtime when it exits.**

- *Measured.* Actors that each made 1 000 000 strings and finished, run one
  after another with a 1.5 s pause, peaked at 480 MB for one, 1.5 GB for
  four and 3.0 GB for eight.
- *Cause.* `ActorSystem` keeps the `ActorProcess` record of an exited actor
  in `processes_` until shutdown. The record's `entry` function holds the
  `SpawnedActorState`, which owns the actor's heap, string table and VM.
- *Solution.* Keep the small record, so that pids, monitors and exit reasons
  work as now, but release `entry` once the actor has exited **and** its
  last slice has returned. An actor killed through a link may still be
  running, so the worker that ran the slice does the release, after
  `entry(pid)` returns. An actor that is not running is released by whoever
  ends it. Move `entry` out under the lock and destroy it after unlocking,
  because destroying a VM can take time and may run other cleanup code.
- *Test.* The measurement above stays flat from one actor to eight, in both
  scheduler modes, including actors killed while running.
- *Why first.* It is small, and it gives a working answer for large text
  reads before X1: read each batch in its own actor and send back only the
  results.

**X3. Keep doubles as doubles in JSON.**

- *Cause.* `json::serialize` (`eta/util/json.h`) uses `format_double`, which
  drops the decimal point from whole numbers.
- *Solution.* Append `.0` when the text has no `.`, `e` or `E`, as
  `format_flonum` already does. NaN and infinities are still rejected.
- *Effect.* `(json:write-string 2.0)` gives `2.0`. It is the same number to
  any JSON reader, but the text changes, so it needs a release note. The
  language server and debugger share this function and need a test run.

**X1. Collect unused strings.**

- *Measured.* Making 5 and 10 million distinct short strings peaked at 786
  and 1 476 MB, about 145 bytes each. Making 10, 40 and 80 million vectors
  levelled off at about 990 MB, so ordinary objects are collected.
- *Cause.* Every string is an entry in `InternTable`, which has no way to
  remove one. The collector does not track strings at all.
- *Solution.* Mark and sweep the table:
  1. Split entries into *pinned* and *collectable*. `make_string` creates
     collectable entries. `intern` and `make_symbol` pin, and pin an
     existing entry too, so symbols and bytecode constants are never
     collected.
  2. The marking pass records each string id it meets.
  3. Sweep unmarked collectable entries **only at a VM safe point with no
     native function on the stack**, never from inside an allocation.
     Existing C++ code holds strings without rooting them, which was always
     safe until now. This rule keeps it safe without auditing every builtin.
  4. Count the bytes in collectable strings and start a collection when they
     pass a limit. Today a program that only makes strings never triggers
     one.
- *Main risk.* Native code that keeps a string *between* calls. Those places
  must register a root, and need an audit. Ids are never reused, so a missed
  one fails as "missing string" rather than showing another string's text.
- *Test.* A sweep at every safe point across the whole Eta test suite, and
  the measurement above levels off.
- *Rejected.* Making strings ordinary heap objects. It changes the value tag
  and `eq?` on strings, and breaks every function that takes a string.

**X4. Count what objects really use.**

- *Measured.* With the default 150 MB limit, the vector test above held
  about 990 MB.
- *Cause.* `Heap::allocate` adds `sizeof(T)`, which leaves out the elements
  of vectors, hash maps and bytevectors.
- *Solution.* Add each object's payload size when it is allocated, and store
  the total in the entry's `size`, which `deallocate` already subtracts.
  Objects that grow in place report the change.
- *Effect.* Collections run more often at the same limit, so measure the
  benchmarks and probably raise the default. Until then, a program that
  reads large results can set `ETA_HEAP_SOFT_LIMIT` lower.

### 11.3 Still to confirm

1. **Driver licences (M3).** The driver is Apache-2.0, and the static build
   includes the bundled `utf8proc`. §9 item 5 covers shipping the notices.
   Check that nothing else is linked in.
2. **Cancelling on replica sets and sharded clusters (M3).** E14 covers a
   single-node replica set. Try it by hand on a three-node set, with a read
   sent to a secondary, before the release.

---

## 12) Acceptance checklist

For the first release, 0.1.0:

- [ ] §3.2 records the driver version actually pinned and its date.
- [ ] `db/mongodb/` matches §2.
- [ ] Every primitive in §5.3 is registered and declared (U7).
- [ ] `db.mongodb` exports every symbol in §6.1.
- [ ] U1–U7 pass with no server.
- [ ] E1–E15 pass against a replica set, run by hand
      on Linux and Windows.
- [ ] No password appears in any log or error (U5, plus a manual check
      with `ETA_MONGODB_LOG=debug`).
- [ ] P1, P2 and P3 are recorded, and P3 levels off.
- [ ] Every manifest in the repository names the right licence.
- [ ] X1 and X4 are filed against the `eta` repository.
- [ ] The package README, `docs/mongodb.md`, the repository README and
      the example are written.
- [ ] The release has real SHA-256s for Windows x64 and Linux x64, and the
      driver's licence notices.
