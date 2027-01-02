# Quack wire protocol

Quack is a deliberately tiny line-oriented JSON protocol over TCP for
sqlxtc.  It is named in homage to DuckDB but is **not** interoperable
with it.  The intent: easy to parse from any language, easy to debug
with `nc` and `cat`.

Each message is a single JSON object terminated by `\n`.  Messages are
not nested.  Servers must close the connection on framing errors that
they cannot recover from.

## Connection bringup

When a client connects, the server immediately sends:

    {"hello":"sqlxtc","version":"0.1","quack":1}\n

The client may pipeline before reading the banner.

## Client to server

Exactly one of these JSON keys is recognised per line:

    {"q":"SELECT 1+1"}
    {"q":"SELECT * FROM t","limit":1000}
    {"q":"INSERT INTO t(id,name) VALUES(?1,?2)","params":[7,"ann"]}
    {"ping":1}
    {"quit":1}

* `q`        SQL string.  Several statements separated by `;` form a
             batch: each runs in order, the final statement's rows are
             streamed (earlier ones run for their side effects), and
             `done.n` reports its row count or `changes()` for DML/DDL.
             `params` may accompany only a single statement (a batch
             with `params` is rejected -- the simple vs extended split).
* `limit`    Optional row cap; defaults to no limit.  Server-side limit
             applied after the SQL `LIMIT` clause if any.
* `params`   Optional array bound to the statement's `?1..?N` markers,
             in order.  Each element is one of:
               - an integer            -> bound as INTEGER
               - a number with `.`/`e`  -> bound as REAL (e.g. `3.5`, `-2e2`)
               - a string              -> bound as TEXT (JSON escapes
                                          decoded; `\uXXXX` as UTF-8)
               - null                  -> bound as NULL
               - `{"hex":"deadbeef"}`   -> bound as BLOB (hex bytes)
               - `{"b64":"aGk="}`       -> bound as BLOB (base64 bytes)
             A `?N` past the end of the array is NULL (as in SQLite, an
             unbound parameter is NULL).
* `ping`     Heartbeat; replies with `pong`.
* `quit`     Graceful shutdown; the server closes the socket without
             a reply.

Unrecognised top-level keys produce `{"err":"unknown message"}\n`.  A
key the server ignores may hold any JSON value, nested at most 64 deep.

## Server to client

For a `q` message the server emits, in order:

    {"cols":["c0","c1",...]}\n     # always present if rows follow
    {"row":[v0,v1,...]}\n          # zero or more
    {"row":[v0,v1,...]}\n
    {"done":N}\n                   # row count (or affected count for DML)

If the SQL produces no result set (DDL, DML without RETURNING) the
server omits `cols`/`row` and emits only:

    {"done":N}\n

On error the server emits:

    {"err":"<message>"}\n

and does not emit a `done`.

Pings reply:

    {"pong":1}\n

## JSON value mapping

SQLite type     -> JSON value
INTEGER         -> number (int64)
FLOAT           -> number (double; +-Inf rendered as 1e999 / -1e999, NaN as null)
TEXT            -> string (UTF-8; control chars escaped as `\uXXXX`)
BLOB            -> string (base64 encoded; the `cols` description says
                  nothing about that, you have to know)
NULL            -> null

## Limits

* Max line length on input: 1 MiB by default (configurable).
* Max columns per row: 1024.
* Max rows per response: bounded by `limit` if given, otherwise by the
  client's read rate (we backpressure the server's write buffer).
* Max depth of an expression: 200.  Each operator counts one level, so a
  chain of AND, OR, `+`, or `||` may have 199 of them; a BETWEEN and an IN
  (SELECT) count 20 for what is in their operand.  A statement over it
  fails with the error `expression nested too deeply`.  A long list of
  values belongs in an IN list, which is one level however long it is.
* Max nesting of SELECTs: 192 KiB of stack, which is about nine levels of
  subqueries, derived tables, and views read through views.  A statement
  over it fails with the error `statement nested too deeply`.
* Max expression nodes one statement compiles, its subqueries and views
  included: 2,000,000.  The operand of BETWEEN and of IN (SELECT) is
  compiled twice, so each level of them in an operand doubles the count.
  A statement over it fails with the error `statement too complex`.

## Errors

On a JSON parse failure the server emits

    {"err":"json: <reason>"}\n

and continues reading.  The connection is not closed.

On a SQL error the server emits

    {"err":"sql: <reason>"}\n

The connection is not closed; the next `q` is processed.

On exceeding `--max-iops` the server emits

    {"err":"OVER_LIMIT"}\n

On exceeding `--max-memory` the server emits

    {"err":"OOM"}\n

and closes the connection.

## Why JSON?

A real production wire protocol would be binary, length-prefixed, and
versioned.  We use newline JSON for two reasons: (1) it is trivial to
test from `nc` and python; (2) the example is about xtc, not about the
n-th wire protocol.  See `the design notes` for why a real
server would put the wire protocol on the application side of the
boundary.
