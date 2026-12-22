# Security policy

## Reporting a vulnerability

Please do not open a public issue for a security problem. Report it privately: on GitHub use **Security > Report a vulnerability** of this repository, or ask a maintainer for a private channel in an issue that does not describe the problem.
Include what you found, how to reproduce it, which version or commit you used and the impact you expect. Please give us a reasonable time to fix a problem before you publish it.

## What the SDK covers

- The capability contract and its checker decide what a Hub accepts from a node. The checker is strict about known fields; unknown fields are tolerated only from a peer that declares a newer `contract_version`, and are dropped, never interpreted.
- The scene validator rejects a malformed scene as a whole; the renderer and validator are pure functions.
- The app runtime (`runtime/`) runs Lua in a sandbox that opens only the base, table, string, math and coroutine libraries. A turn that takes too long is ended in
  two layers ([how](docs/design/app-turn-limits.md)): a meter that counts the work of the whole Lua state ends the callback and keeps the rest of the app, and what the meter should miss is ended from outside, with the process on
  a Hub and with the power key on a device. An app gets no finalizer (`__gc`).
- A node with a key serves a peer only after that peer has proved the key. A node without a key (`node_config.key == NULL`, for a Hub on the same machine) has a peer that proved nothing: it is
  not told about, and not given, the methods that write or switch firmware or belong to Debug Mode. A simulation or a test that needs them says so (`node_config.trust_unproven_hub`,
  `--trust-unproven-hub` of the Linux node); a device does not.
- Authentication and encryption of the transport are BorrowLink's (`deps/borrowlink`); the firmware updates are Molt's (`deps/molt`). See their security notes.

## Supported versions

There is no release yet. Fixes go to the main branch.
