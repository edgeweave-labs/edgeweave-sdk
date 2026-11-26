# Borrowing a network: how a request proves who sent it

A device without a network of its own can borrow its host's: it sends an HTTP request over a [BorrowLink](https://github.com/edgeweave-labs/borrowlink) session
with the **HTTP profile** (BorrowLink `docs/PROTOCOL.md` section 9) and the host makes the request for it. BorrowLink's profile only carries the request
and the response; it has no authentication (on GATT the bond is the authenticator, on a byte stream there is nothing). A Hub that accepts these sessions on a
network listener would otherwise be an open proxy to everything the Hub can reach, so EdgeWeave adds a proof of its own. This page is the one definition of that
proof. The device side is `firmware/ew_system/borrow_net.c` (portable C), the reference is `link/borrow_auth.py`, and `tests/test_link_borrow_auth.py` and
`tests/c/borrow_net_test.c` check both against the same golden vector; the Hub side (what it does with a valid request) is in the platform's `docs/reference/borrow-http.md`.

It is the same key as the [LAN authentication](https://github.com/edgeweave-labs/edgeweave/blob/main/docs/reference/auth.md) of the Message profile (one key per device, 32
random bytes): a device that can join the Hub can borrow, and a key that leaks is one device's.

## The exchange

1. The device opens an HTTP session and sends a request whose first header line is `Proxy-Authorization: EdgeWeave node="<name>"`: no nonce, no proof. The
   smallest possible request does for this: `OPTIONS http://edgeweave.invalid/` (`PROBE_URL`); nothing is fetched.
2. The Hub answers `407` with `Proxy-Authenticate: EdgeWeave nonce="<32 hex>"` and an empty body. The nonce is 16 random bytes made by the Hub, valid once and for a short time.
3. The device opens a new session and sends the real request. Its first header line is

   ```
   Proxy-Authorization: EdgeWeave node="<name>", app="<app id>", net="auto", max="<bytes>", timeout="<seconds>", nonce="<32 hex>", proof="<64 hex>"
   ```

   The other headers follow, then the body. `app` is the app that asked (the device's system layer knows it), `net` is that app's permission class `net` as the device
   reports it (the device only sends a request its gate allowed, so it is `auto`; the Hub accepts nothing else), `max` and `timeout` are the largest response body and the
   longest wait the app asked for (the Hub clamps them to its own ceilings).
4. The Hub checks the proof, makes the request, and answers with the upstream status, a short list of headers and the body. Every answer except a refusal carries
   `Proxy-Authentication-Info: nextnonce="<32 hex>"`: the device's next request in the same window can use it directly (steps 1 and 2 are skipped), the way HTTP digest
   authentication does it. A nonce that is stale or already used gets a new `407`; the device retries once.

All header lines are separated by CRLF, the order and spelling of the parameters is exactly the one above (the receiver refuses any other form, so there is no
second way to read a line). `node` and `app` use letters, digits, dot, dash and underscore only.

## The proof

```
proof = HMAC-SHA256(K, "edgeweave-http-v1"
                       || id_n (8 bytes, big-endian) || id_h (8 bytes, big-endian)
                       || len(params) (2 bytes) || params
                       || method (1 byte: BorrowLink's code) || len(url) (2 bytes) || url
                       || SHA-256(rest) (32 bytes) || SHA-256(body) (32 bytes))
```

- `K` is the device's key. `id_n` and `id_h` are the `node_id` of the device and of the Hub from HELLO and ACCEPT of this session.
- `params` is the text of the first line after `Proxy-Authorization: EdgeWeave ` up to, not including, `, proof="..."` (that is, `node` through `nonce`, as sent).
- `rest` is every header after the first line, byte for byte as sent (without the CRLF that ends the first line); empty when there is none. `body` is the request body.
- The `url` is the one in the request head.

What it gives: nobody without `K` can make a request (a stranger on the network gets `407` and nothing else); the proof is bound to the Hub's nonce, so a recorded
request cannot be sent again (the nonce is gone after one use); it is bound to both node ids, so a proof for one Hub or one device does not work for another; and it covers
the method, the URL, the other headers and the body, so a request cannot be changed in transit. An unknown node name, a wrong proof or a node id that is not the one
the name stands for ends the session with `RESET: SECURITY_ERROR` (the same answer the Message profile gives).

## What it does not do

- The device does not authenticate the Hub on this path (the Message profile's handshake does, in both directions). Over BLE the bond between the two is the trust; on a
  network listener a fake Hub could answer a request. Nothing it can send back reveals a key.
- The response is not protected: a reader of the link sees what the host fetched. On BLE the link is encrypted; on a LAN there is no TLS (the same limit as the Message
  profile), and the host sees every URL, header and body of the requests it makes for the device (BorrowLink PROTOCOL.md 5.1).
- A key is in the device's flash in clear text (as for the Message profile).

## Golden vector

Key `00 01 02 ... 1f`, `id_n` = `0x1122334455667788`, `id_h` = `0x99aabbccddeeff00`, nonce `a0 a1 ... af`, a GET of `http://example.com/a` with the single header
`Accept: */*` and no body, for the app `brief` on the device `metalio-1`, `max` 8192 and `timeout` 10:

```
params = node="metalio-1", app="brief", net="auto", max="8192", timeout="10", nonce="a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
proof  = c1bc223b8a9cf0ba72771362709ebb8367d81ff1dc9c32f585753ca7e3c432a0
```

The same with `POST`, the single header `Content-Type: text/plain` and the body `hi` gives `23821f607474e15d779da9090cecd3fa3354adff68830ba06392f7eb5e87da70`.
