---
title: tlsfront (a TLS front end)
parent: Examples
nav_order: 29
permalink: /examples/tlsfront/
lede: >-
  Several tenants on one TLS port by SNI, an operators' tenant that asks for a client certificate, ALPN, channel binding, session resumption across two instances with key rotation, and one port that serves plaintext or TLS.
---

1. TOC
{:toc}

---

Source:
[`examples/29_tlsfront/`](https://codeberg.org/gregburd/libxtc-examples/src/branch/main/29_tlsfront)
(one program, about 1,150 lines of C).

## What it is

`tlsfront` is the TLS layer of a front end that several services sit
behind: a hosting front end, an API gateway, a database proxy.  It runs
the servers and the clients that exercise them in one process over
loopback, one scenario at a time, and checks what each side saw.  It
needs the `openssl` command, which it uses to make a test CA and its
certificates at start-up (none is committed), and a libxtc built with
TLS.  `make check` runs it and compares its output with a recorded copy.

## What it shows

| scenario | the calls |
|---|---|
| a certificate per tenant, chosen from the ClientHello | `xtc_tls_ctx_set_sni_cb`, `xtc_tls_set_hostname`, `xtc_tls_get_peer_common_name` |
| a tenant that asks for a client certificate and names the caller from it | `XTC_TLS_VERIFY_REQUEST`, `xtc_tls_has_peer_cert`, `xtc_tls_get_peer_subject_dn`, `_issuer_dn`, `_serial`, `xtc_tls_get_verify_error` |
| two protocols on one port | `alpn_protos`, `xtc_tls_get_alpn_selected` |
| RFC 5929 channel binding, the input SCRAM-SHA-256-PLUS needs | `xtc_tls_get_server_cert_hash` |
| a client that never finishes its handshake | `xtc_tls_handshake_deadline` |
| an access log that has only the connection's fd | `xtc_tls_by_fd`, `xtc_tls_get_version`, `_cipher`, `_cipher_bits` |
| resumption across two instances, then two key rotations | `session_tickets`, `xtc_tls_ctx_set_ticket_keys`, `xtc_tls_session_get`, `_set`, `_reused` |
| one port for plaintext or TLS | `xtc_tls_create_transport`, `xtc_tls_handshake`, `xtc_tls_wants_read` |

Each connection is an `xtc_proc`, so every TLS wait parks only that
connection's fiber.  The SNI callback runs on that fiber too, so it finds
the connection it is choosing for in the proc's dictionary.

## Design choices and alternatives

The ticket keys go on every server context, because the SNI swap moves a
handshake onto the tenant's context, which issues and decrypts its
ticket.  A rotation loads the new key first and the outgoing key second,
so tickets already in clients' hands keep resuming until the next
rotation drops the old key.  The two-key form needs the OpenSSL backend;
elsewhere the program prints that resumption was skipped.

The plaintext-or-TLS port looks at the first byte (`0x16` is a TLS
handshake record) instead of a STARTTLS command, which would cost a round
trip and can be stripped by anyone in the path.  A server-side session
cache instead of tickets would resume only on the instance that holds
the cache.  The example's README has the full list.
