"""link/borrow_auth.py: the authentication convention of the HTTP profile (docs/reference/borrow-http-auth.md): a golden proof, the exact
form of the header lines, and every way a proof must stop matching."""
import unittest

from link import borrow_auth as A

KEY = bytes(range(32))
NONCE = bytes(range(0xA0, 0xB0))
NODE_ID, HUB_ID = 0x1122334455667788, 0x99AABBCCDDEEFF00
PARAMS = 'node="metalio-1", app="brief", net="auto", max="8192", timeout="10", nonce="a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"'
# the golden vector (the same bytes are in tests/c/borrow_net_test.c, which makes the proof on the device side)
GET_PROOF = "c1bc223b8a9cf0ba72771362709ebb8367d81ff1dc9c32f585753ca7e3c432a0"
POST_PROOF = "23821f607474e15d779da9090cecd3fa3354adff68830ba06392f7eb5e87da70"
GET_LINE = "Proxy-Authorization: EdgeWeave " + PARAMS + ', proof="' + GET_PROOF + '"'


def make(method=1, url="http://example.com/a", rest=b"Accept: */*", body=b"", **kw):
    args = dict(key=KEY, node_id=NODE_ID, hub_id=HUB_ID, params=PARAMS)
    args.update(kw)
    return A.proof(args["key"], args["node_id"], args["hub_id"], args["params"], method, url, rest, body)


class Golden(unittest.TestCase):
    def test_get_proof(self):
        self.assertEqual(make().hex(), GET_PROOF)

    def test_post_proof(self):
        self.assertEqual(make(2, rest=b"Content-Type: text/plain", body=b"hi").hex(), POST_PROOF)

    def test_params_text_is_the_canonical_form(self):
        self.assertEqual(A.params_text("metalio-1", "brief", "auto", 8192, 10, NONCE), PARAMS)

    def test_header_line(self):
        self.assertEqual(A.header_line(PARAMS, bytes.fromhex(GET_PROOF)), GET_LINE)
        self.assertEqual(A.probe_line("metalio-1"), 'Proxy-Authorization: EdgeWeave node="metalio-1"')
        self.assertEqual(A.challenge_line(NONCE), 'Proxy-Authenticate: EdgeWeave nonce="a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"')
        self.assertEqual(A.next_nonce_line(NONCE), 'Proxy-Authentication-Info: nextnonce="a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"')


class Parse(unittest.TestCase):
    def test_round_trip(self):
        p = A.parse_line(GET_LINE.encode())
        self.assertEqual((p["node"], p["app"], p["net"], p["max"], p["timeout"], p["nonce"], p["params"], p["proof"].hex()),
                         ("metalio-1", "brief", "auto", 8192, 10, NONCE, PARAMS, GET_PROOF))

    def test_probe(self):
        self.assertEqual(A.parse_line(A.probe_line("metalio-1").encode()), {"node": "metalio-1"})

    def test_anything_else_is_refused(self):
        bad = [
            GET_LINE.replace("EdgeWeave", "Basic"),
            GET_LINE.replace(", proof=", ",proof="),
            GET_LINE.replace('node="metalio-1", app="brief"', 'app="brief", node="metalio-1"'),       # not the canonical order
            GET_LINE.replace('max="8192"', 'max="08192"'),                                           # not the canonical number
            GET_LINE.replace("a0a1", "A0A1"),                                                      # not lower case hex
            GET_LINE.replace('net="auto"', 'net="always"'),
            GET_LINE.replace('node="metalio-1"', 'node="bad name"'),
            GET_LINE.replace('node="metalio-1"', 'node="metalio-1\n"'),                              # a name ends where the rule says, not one line feed later
            GET_LINE.replace('app="brief"', 'app="brief\n"'),
            GET_LINE.replace('app="brief"', 'app="x" y="z", app="brief"'),
            GET_LINE[:-3] + '0"',                                                                   # a short proof
            GET_LINE + ', extra="1"',
            "Proxy-Authorization: EdgeWeave " + PARAMS,                                            # parameters without a proof
            'Proxy-Authorization: EdgeWeave node="metalio-1", proof="' + GET_PROOF + '"',          # a probe with a proof
            GET_LINE + "\n",                                                                       # nothing after the proof, not even a line feed
            A.probe_line("metalio-1") + "\n",
            A.probe_line("metalio-1") + ' ',
            A.probe_line("metalio-1").replace("node=", " node="),
            "X-Other: 1",
            "",
        ]
        for line in bad:
            with self.assertRaises(A.AuthError, msg=line):
                A.parse_line(line.encode())
        with self.assertRaises(A.AuthError):
            A.parse_line("Proxy-Authorization: EdgeWeave node=\"é\"".encode())

    def test_split_headers(self):
        self.assertEqual(A.split_headers(b""), (None, b""))
        self.assertEqual(A.split_headers(b"A: b"), (b"A: b", b""))
        self.assertEqual(A.split_headers(b"A: b\r\nC: d\r\nE: f"), (b"A: b", b"C: d\r\nE: f"))

    def test_find_nonce(self):
        text = "Content-Type: text/plain\r\n" + A.challenge_line(NONCE) + "\r\nX: y"
        self.assertEqual(A.find_nonce(text, A.CHALLENGE, "nonce"), NONCE)
        self.assertEqual(A.find_nonce(A.next_nonce_line(NONCE).lower(), A.INFO, "nextnonce"), NONCE)
        self.assertIsNone(A.find_nonce("Content-Type: text/plain", A.CHALLENGE, "nonce"))
        self.assertIsNone(A.find_nonce('Proxy-Authenticate: EdgeWeave nonce="abc"', A.CHALLENGE, "nonce"))
        self.assertEqual(A.find_nonce(A.challenge_line(NONCE).encode(), A.CHALLENGE, "nonce"), NONCE)

    def test_params_text_refuses_bad_values(self):
        for args in (("bad name", "brief", "auto", 1, 1, NONCE), ("n", "", "auto", 1, 1, NONCE), ("n", "a", "maybe", 1, 1, NONCE),
                     ("n", "a", "auto", 0, 1, NONCE), ("n", "a", "auto", 1, 0, NONCE), ("n", "a", "auto", 1, 256, NONCE), ("n", "a", "auto", 1, 1, b"short"),
                     ("n", 'a"b', "auto", 1, 1, NONCE)):
            with self.assertRaises(A.AuthError, msg=args):
                A.params_text(*args)


class ProofCoversTheRequest(unittest.TestCase):
    def test_every_part_matters(self):
        base = make()
        other_params = PARAMS.replace('app="brief"', 'app="other"')
        variants = {
            "key": make(key=bytes(32)),
            "node id": make(node_id=NODE_ID + 1),
            "hub id": make(hub_id=HUB_ID + 1),
            "params": make(params=other_params),
            "method": make(method=2),
            "url": make(url="http://example.com/b"),
            "other headers": make(rest=b"Accept: text/html"),
            "body": make(body=b"x"),
        }
        for name, v in variants.items():
            self.assertNotEqual(v, base, name)
        self.assertEqual(len(set(variants.values())), len(variants))

    def test_no_ambiguity_between_neighbouring_fields(self):
        # moving a byte from the url to the headers (or the other way) changes the proof: the lengths and the digests are in the message
        self.assertNotEqual(make(url="http://example.com/a", rest=b"b"), make(url="http://example.com/ab", rest=b""))
        self.assertNotEqual(make(rest=b"ab", body=b""), make(rest=b"a", body=b"b"))


if __name__ == "__main__":
    unittest.main()
