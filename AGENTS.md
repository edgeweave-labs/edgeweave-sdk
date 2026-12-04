# Rules for AI agents working in this repository

This is the EdgeWeave SDK (contract, `link/`, `runtime/`, `scene/`, `firmware/node_core`, shared ESP-IDF components, the generic device system layer). Read [README.md](README.md) first and [CONTRIBUTING.md](CONTRIBUTING.md) for the human version of these rules.

- **One thing, one owner.** Capability kinds, methods, data points and topics are defined only in `contract/capabilities.toml`; everywhere else reads the generated files (`make gen` writes them to `build/gen/`). Do not copy numbers.
- **Never import or build against a downstream repository** (platform, board packs, products). Board data and board layers live in `edgeweave-board-<id>`; the Hub, CLI and simulator live in `edgeweave`. `tests/test_sdk_boundary.py` enforces this for Python.
- **The wire format** is changed only in `deps/borrowlink`'s upstream repository; update and rescue logic only in `deps/molt`.
- **Contract evolution.** New fields are optional. A reader accepts unknown fields only from a peer whose declared `contract_version` is newer (one log line per node and field); tests and CI use the strict checker. See `docs/capability-contract.md`.
- **The renderer and the validator are pure functions** with no global state; a device and the simulator compile the same C.
- **A scene that fails validation is rejected as a whole.** No trimming, no clamping.
- Python 3 standard library only (plus Pillow where a tool needs it). Tests run with `python3 -m unittest` (no pytest): `make test`.
- Put temporary files in a temporary directory and let tests remove what they create. Commit with a no-reply identity, never add generated attribution lines, do not push unless asked.
- Never write a private word anywhere in the repository, not even split into pieces. Content has no allow-list in `make check-clean`; the only exception is a registered third-party protocol fixed address (`[[allowed_address]]` in tools/check_clean.toml: the exact address, the files, and the reason).
