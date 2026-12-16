# db.mongodb

MongoDB client for Eta, backed by the official
[MongoDB C driver](https://github.com/mongodb/mongo-c-driver) `2.6.1` in a
native sidecar.

**Not released yet.** The first release will be 0.1.0.

The [reference](../../docs/mongodb.md) covers how values are stored, the options
of each function, transactions and large reads. There is an
[example](examples/mongodb-trades.eta).

```scheme
(import db.mongodb)

(define client (mongo:connect "mongodb://localhost:27017"))
(define trades (mongo:collection client "desk" "trades"))

(mongo:insert-many! trades
  (list (hash-map "sym" "ES" "qty" 2  "px" 5021.25)
        (hash-map "sym" "NQ" "qty" -1 "px" 17880.5)))

(mongo:find trades (hash-map "qty" (hash-map "$gt" 0))
            '((sort . (("px" . -1))) (limit . 10)))

(mongo:update-one! trades (hash-map "sym" "ES")
                   (hash-map "$inc" (hash-map "qty" 1)))

(mongo:aggregate trades
  (list (hash-map "$group" (hash-map "_id" "$sym" "qty" (hash-map "$sum" "$qty")))
        (hash-map "$sort" '(("qty" . -1) ("_id" . 1)))))

(mongo:close! client)
```

## Functions

`opts` is always an optional alist with symbol keys, such as
`'((limit . 10))`. A name the operation does not know is an error. The
[reference](../../docs/mongodb.md#options) lists them.

| Connections | |
| --- | --- |
| `(mongo:connect uri opts)` | Open a client for a `mongodb://` or `mongodb+srv://` URI. Does not contact the server |
| `(mongo:ping client)` | `#t`, or an error when the server can't be reached |
| `(mongo:close! client)` | Close the client and its cursors |
| `(mongo:with-client uri proc opts)` | Connect, call `proc`, and always close |
| `(mongo:command client db command opts)` | Run any database command |
| `(mongo:list-databases client)`, `(mongo:list-collections client db)` | Their names, as a list |
| `(mongo:last-error client)` | Text of the last error, or `#f` |
| `(mongo:version)` | Version of the C driver |

| Collections and documents | |
| --- | --- |
| `(mongo:collection client db name)` | Name a collection |
| `(mongo:insert-one! coll doc opts)` | Returns the `_id` |
| `(mongo:insert-many! coll docs opts)` | Returns a vector of `_id`s |
| `(mongo:find coll filter opts)` | All matches, as a list |
| `(mongo:find-one coll filter opts)` | The first match, or `#f` |
| `(mongo:count coll filter opts)`, `(mongo:estimated-count coll opts)` | Exact, or fast |
| `(mongo:update-one! coll filter update opts)`, `mongo:update-many!` | Returns `"matched"`, `"modified"` and `"upsertedId"` |
| `(mongo:replace-one! coll filter doc opts)` | The same |
| `(mongo:delete-one! coll filter opts)`, `mongo:delete-many!` | Returns the number deleted |
| `(mongo:bulk-write! coll operations opts)` | Many writes together, such as `(insert-one doc)` or `(update-one filter update)`. Returns the counts |
| `(mongo:distinct coll field filter opts)` | The different values of a field, as a list |
| `(mongo:aggregate coll stages opts)` | Run a pipeline; its documents as a list |
| `(mongo:find-columns coll filter names opts)` | Fields as columns: a list of `(name type values)`. Fast for numbers |
| `(mongo:create-index! coll keys opts)` | Returns the index's name |
| `(mongo:drop-index! coll name)` | Delete an index |
| `(mongo:drop-collection! coll)` | Delete the collection |

When reading, the filter `'()` matches everything. Updates and deletes refuse
it, because an empty list can be an accident: write `(hash-map)` to change or
delete every document.

| Cursors, for large results | |
| --- | --- |
| `(mongo:cursor coll filter opts)` | Open a cursor |
| `(mongo:aggregate-cursor coll stages opts)` | Open a cursor on a pipeline's result |
| `(mongo:cursor-next cursor n)` | A vector of the next documents, or `#f` at the end |
| `(mongo:cursor-for-each proc cursor)` | Call `proc` with each document, then close |
| `(mongo:cursor->list cursor)` | The rest as a list, then close |
| `(mongo:cursor-close! cursor)` | Close it early |

A cursor uses one of the client's connections (`max-pool-size`, 100 by
default) until it ends or is closed.

| Transactions and cancelling | |
| --- | --- |
| `(mongo:with-transaction client proc opts)` | Call `proc` with a session, and commit when it returns. Runs it again after a conflict |
| `(mongo:with-session client proc opts)` | The same without a transaction |
| `(mongo:cancel-token client)` | A token for the option `cancel` |
| `(mongo:cancel! token)` | Stop the operations that have the token, from any actor |

Only operations given the option `(session . s)` are part of a transaction.

## Documents and types

A document is a hash map with string keys. An **alist** works too and keeps
its order, which MongoDB needs for sorting, index keys, `hint` and commands. A hash map with
more than one key is an error there.

| BSON | Eta |
| --- | --- |
| document, array | hash map, vector |
| string, bool, double, null | string, `#t`/`#f`, flonum, `'()` |
| int32, int64 | integer |
| ObjectId | `(mongo:oid "66e0…")`, or `(mongo:oid)` for a new one; `mongo:oid->string`, `mongo:oid-timestamp` |
| date | `(mongo:date epoch-ms)`, `mongo:date->epoch-ms` |
| Decimal128 | `(mongo:decimal "1.10")`, `mongo:decimal->string` |
| binary | `(mongo:binary bytes subtype)` |
| timestamp, regex | `(mongo:timestamp seconds increment)`, `(mongo:regex "^es" "i")` |

- Write `#()` for an empty array and `(hash-map)` for an empty document:
  `'()` is null.
- An int64 that fits in 32 bits is stored as an int32 when you write back a
  document you read. To keep its type, change single fields with
  `mongo:update-one!`, or read with `'((exact-types . #t))`.

## Errors

Each error is tagged with its kind, so you can catch just one:

```scheme
(catch 'mongo:duplicate-key
  (mongo:insert-one! trades (hash-map "_id" 1)))
```

| Tag | Meaning |
| --- | --- |
| `mongo:connection` | The server can't be found or reached |
| `mongo:auth` | Login refused, or not allowed to do this |
| `mongo:duplicate-key` | A unique index already has this key |
| `mongo:write-conflict` | Another write got there first; try again |
| `mongo:timeout` | `max-time-ms` or the socket timeout passed |
| `mongo:invalid-value` | A bad argument. The message says where, such as `document 1.fills[3].px` |
| `mongo:ambiguous-order` | A hash map where the order of keys matters |
| `mongo:closed` | The client, cursor or session is closed |
| `mongo:wrong-actor` | A cursor or session used by an actor that did not open it |
| `mongo:cancelled` | The operation's cancel token was cancelled |
| `mongo:pool-exhausted` | Every connection stayed busy for `wait-queue-timeout-ms` |
| `mongo:server` | Any other error from the server |

`(catch 'runtime.error …)` catches all of them. Passwords are kept out of
messages and logs. In a URI, write special characters in a password
percent-encoded: `@` is `%40`.

The driver logs warnings to stderr. Set `ETA_MONGODB_LOG` to `error`, `info`
or `debug` for less or more.

## Actors

Clients and collections can be sent to other actors, which then share one pool
of connections. A cursor or session belongs to the actor that opened it. If an
actor ends with one open, its connection stays in use until the client is closed.

## Building

From the repository root, as for the other packages (see the
[README](../../README.md#building)), or on its own:

```powershell
cmake -S db/mongodb -B build-mongodb -DCMAKE_PREFIX_PATH=<eta install> -DCMAKE_BUILD_TYPE=Release
cmake --build build-mongodb --config Release
ctest --test-dir build-mongodb -C Release --output-on-failure
```

The driver is fetched and linked statically. TLS is Secure Channel on Windows
and the system's OpenSSL 3 on Linux, which needs its headers to build
(`libssl-dev`).

The tests that need a server run when `ETA_MONGODB_TEST_URI` is set, and are
reported as skipped otherwise. They use a database of their own and drop it:

```powershell
$env:ETA_MONGODB_TEST_URI = "mongodb://127.0.0.1:27017/?replicaSet=rs0"
```

## Licence

Apache 2.0. The MongoDB C driver is also Apache 2.0.
