# MongoDB

Reference for `db.mongodb`, the module of the
[`eta-mongodb`](../db/mongodb) package. Its
[README](../db/mongodb/README.md) lists every function. This page covers what
most often surprises people, and the options.

Example: [`mongodb-trades.eta`](../db/mongodb/examples/mongodb-trades.eta)
books fills in transactions and analyses them.

## How values are stored

| BSON | Read as | Write |
| --- | --- | --- |
| document | hash map with string keys | hash map, or alist to keep the order; string or symbol keys |
| array | vector | vector, or a list that is not an alist |
| string | string | string or symbol |
| int32, int64 | integer | integer: int32 if it fits, otherwise int64 |
| double | flonum | flonum; `2.0` stays a double |
| bool | `#t`, `#f` | the same |
| null | `'()` | `'()` |
| ObjectId | `mongo:oid` value | `(mongo:oid "66e0…")`, or `(mongo:oid)` for a new one |
| date | `mongo:date` value | `(mongo:date epoch-ms)` |
| Decimal128 | `mongo:decimal` value | `(mongo:decimal "1.10")` |
| binary | `mongo:binary` value | `(mongo:binary bytes subtype)`, or a bytevector |
| timestamp, regex | `mongo:timestamp`, `mongo:regex` | the same |
| others, such as MinKey | `#(mongo:other "<extended JSON>")` | the same |

These types compare with `equal?`, can be hash-map keys and can be sent to
other actors.

1. **`'()` is null.** Write `#()` for an empty array and `(hash-map)` for an
   empty document.
2. **Integers can lose their width.** An int64 that fits in 32 bits reads as a
   plain integer, and is stored as an int32 if you write it back. MongoDB treats
   the two as equal, but `$type` and schema checks do not. Change single fields
   with `mongo:update-one!`, or read with `'((exact-types . #t))`, which gives
   `(mongo:int64 n)` for those.
3. **A list of pairs is a document.** `'(("ES" 1) ("NQ" 2))` is a document and
   not an array of lists. Use vectors for arrays.
4. **In updates and deletes the filter `'()` is refused**, because it would match
   every document. Write `(hash-map)` if you mean that. In reads `'()` matches
   all.

## Order of keys

MongoDB documents are ordered and Eta's hash maps are not. Where the order
matters, use an alist:

```scheme
(mongo:find trades '() '((sort . (("sym" . 1) ("px" . -1)))))
(mongo:create-index! trades '(("sym" . 1) ("time" . -1)))
(mongo:command client "desk" '(("count" . "trades") ("limit" . 10)))
(mongo:aggregate trades (list (hash-map "$sort" '(("sym" . 1) ("px" . -1)))))
```

A hash map with more than one key there raises `mongo:ambiguous-order`. Anywhere
else its keys are stored in sorted order, so equal hash maps always give equal
documents. To read documents as alists in stored order, pass
`'((ordered . #t))`.

## Options

Options are an alist with symbol keys, as the last argument. An unknown name is
an error that lists the known ones. Every operation on documents also takes
`session` and `cancel`, described below.

| Operation | Options |
| --- | --- |
| `mongo:connect` | `app-name`, `max-pool-size` (100), `wait-queue-timeout-ms` (30000), `server-selection-timeout-ms` (30000), `connect-timeout-ms`, `socket-timeout-ms` (300000), `tls-ca-file`, `log-level` |
| `mongo:find`, `mongo:find-one`, `mongo:cursor` | `projection`, `sort`, `skip`, `limit`, `batch-size`, `max-time-ms`, `hint`, `collation`, `comment`, `let`, `allow-disk-use`, `read-concern`, `ordered`, `exact-types` |
| `mongo:find-columns` | as `mongo:find`, without `projection`, `ordered` and `exact-types` |
| `mongo:aggregate` | `batch-size`, `max-time-ms`, `allow-disk-use`, `hint`, `collation`, `comment`, `let`, `read-concern`, `write-concern`, `bypass-document-validation`, `ordered`, `exact-types` |
| `mongo:insert-one!`, `mongo:insert-many!` | `ordered`, `bypass-document-validation`, `comment`, `write-concern` |
| `mongo:update-one!`, `mongo:update-many!`, `mongo:replace-one!` | `upsert`, `array-filters`, `hint`, `collation`, `comment`, `let`, `bypass-document-validation`, `write-concern` |
| `mongo:delete-one!`, `mongo:delete-many!` | `hint`, `collation`, `comment`, `let`, `write-concern` |
| `mongo:bulk-write!` | `ordered`, `comment`, `let`, `write-concern` |
| `mongo:count` | `skip`, `limit`, `max-time-ms`, `hint`, `collation`, `comment`, `read-concern` |
| `mongo:distinct` | `max-time-ms`, `collation`, `comment`, `read-concern`, `exact-types` |
| `mongo:create-index!` | `name`, `unique`, `sparse`, `hidden`, `expire-after-seconds`, `partial-filter-expression`, `collation`, `weights`, `default-language`, `wildcard-projection` |
| `mongo:with-session` | `causal-consistency` (`#t`), `snapshot` |
| `mongo:with-transaction` | `timeout-ms` (120000), `max-commit-time-ms`, `read-concern`, `write-concern` |

The `read-concern` and `write-concern` of an operation are documents, such as
`(hash-map "w" "majority")`.

## Transactions

```scheme
(mongo:with-transaction client
  (lambda (session)
    (let ((in (list (cons 'session session))))
      (mongo:insert-one! fills (hash-map "sym" "ES" "qty" 2) in)
      (mongo:update-one! positions (hash-map "_id" "ES")
                         (hash-map "$inc" (hash-map "qty" 2)) in))))
```

- **Pass `session` to every operation.** One without it is not part of the
  transaction, and stays even if the transaction is undone.
- It commits when the procedure returns. An error, or leaving it in another way,
  undoes everything.
- **The procedure can run more than once.** When another write gets there first,
  it starts again, for up to `timeout-ms`. Do nothing in it that must not happen
  twice, such as sending an order.
- If the connection is lost during the commit and the time runs out, the error
  says that it is not known whether the transaction was committed.
- Transactions need a replica set. One node is enough.

## Cancelling

```scheme
(define token (mongo:cancel-token client))
;; in one actor
(mongo:aggregate trades stages (list (cons 'cancel token)))
;; in another
(mongo:cancel! token)
```

The operation raises `mongo:cancelled`. The token stays cancelled, so make a new
one for the next operation. An operation that is still waiting for a free
connection fails once it has one. What a write has already changed stays, unless
it was in a transaction. Atlas Free and Flex clusters do not support cancelling;
set `max-time-ms` there.

## Columns

```scheme
(mongo:find-columns trades '() '("sym" "px" "qty"))
;; => (("sym" string #("ES" "NQ"))
;;     ("px"  double #(5021.25 17880.5))
;;     ("qty" int    #(2 -1)))
```

This has the shape of `duckdb:query-columns`, and is much faster than
`mongo:find` for numbers. A name can be a path, such as `"fill.px"`, or
`"fills.0.px"` for an array's first element.

A column's type is the narrowest that holds all of it:

- `int`, or `double` when there are doubles among the integers. Integers above
  2^53 are then rounded.
- `date`, as epoch milliseconds.
- `string` for everything else: text as it is, ObjectIds and decimals as they
  print, booleans as `"true"` and `"false"`, arrays and documents as JSON, and
  mixtures of types as text.

A missing field or a null is `#f`. Decimals come as text so that they stay exact.
To calculate with them, convert them on the server with `$toDouble`.

## Large reads

- Use `mongo:cursor-for-each` instead of `mongo:find`. It holds one batch at a
  time (`batch-size`, 1000 by default).
- Name only the fields you need in `projection`, or use `mongo:find-columns`.
- **Eta never frees a string**, so reading much text that is different each time
  makes the process grow. ObjectIds, dates, numbers and decimals are not stored
  as strings and do not do this. Prefer codes to long text. With an Eta that
  has the fix for finished actors (after 0.4.2), you can read each batch in its
  own actor and send back only the results.
- `ETA_HEAP_SOFT_LIMIT` limits how much garbage builds up between collections.

## Connections

- A cursor uses one of the client's connections until it is read to the end or
  closed. So does a session, together with everything done in it. When all are
  in use, the next operation waits `wait-queue-timeout-ms` and raises
  `mongo:pool-exhausted`.
- Clients, collections and cancel tokens can be sent to other actors. Cursors
  and sessions can be used only by the actor that opened them.
- An actor that is killed, or ends without closing its cursor or session, keeps
  that connection until the client is closed.
- Keep passwords out of source files: read the URI from the environment, with
  `(os:getenv "ETA_MONGODB_URI")`. In a URI, write `@` in a password as `%40`.
