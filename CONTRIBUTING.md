# Contributing to the EdgeWeave SDK

Thank you for helping. This repository is the shared foundation of the platform, the board packs and the device products, so a change here reaches all of them: keep it generic.

## Get the code and build

```sh
git clone --recurse-submodules https://github.com/edgeweave-labs/edgeweave-sdk.git
cd edgeweave-sdk
make
make test
```

You need `git`, `gcc`, `make` and Python 3.11+ (`/usr/bin/python3`; `make PY=python3` when yours is elsewhere). The SDK's tests use `unittest` (no pytest).

## Rules

- **One thing, one owner.** Capability definitions only in `contract/capabilities.toml`; the BorrowLink wire format only upstream (`deps/borrowlink`); update and rescue logic only in Molt (`deps/molt`).
- **The SDK never imports or builds against a downstream repository** (the platform, a board pack, a product). `tests/test_sdk_boundary.py` enforces the Python side. A board-specific or product-specific constant is a parameter, not a `#define` in a shared file.
- **A scene that fails validation is rejected as a whole.** Add the validation rule and the rendering of a new element kind together.
- **Contract changes keep the evolution rule**: a new field is optional; a removed or retyped field is a new `contract_version` (see `docs/capability-contract.md`).
- **Fixes are generic.** No hard-coded device id, board or app.
- `make check-clean` rejects private network addresses, secret formats, words of the maintainers' private deny lists (kept outside the repository; `EDGEWEAVE_CLEAN_DENY`), non-no-reply commit authors and non-public submodule urls. Content has no allow-list; the only exception is a registered third-party protocol fixed address (`[[allowed_address]]` in tools/check_clean.toml: the exact address, the files, and the reason). Rewrite other text in a general way.
- Write documents and code comments in English. Commit with a GitHub no-reply address and never add generated attribution lines.

## Documentation

The root holds only `README.md`, `README.zh-TW.md`, `CONTRIBUTING.md`, `SECURITY.md`, `AGENTS.md`, `LICENSE`, `THIRD-PARTY-NOTICES.txt`, `Makefile`, `.gitignore`, `.gitmodules`. Documents live under `docs/`. Every relative link must resolve (`make check-docs`).

Third-party code or data needs a compatible license, its license text next to it, and an entry in `THIRD-PARTY-NOTICES.txt`.

By contributing you agree that your contribution is licensed under Apache-2.0.
