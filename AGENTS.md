# Notes for agents working on this repository

## Choosing the version of a release

Bump the smallest part that fits. When in doubt between two, take the smaller.

- **PATCH** (`1.5.0` → `1.5.1`): the default. Fixes, performance and memory
  work, docs, and ordinary features, including new options, endpoints or client
  methods for something the server already does.
  Example: 1.6.0 let the clients configure and manage collections. That should
  have been 1.5.1.
- **MINOR** (`1.6.0` → `1.7.0`): only for a big release that brings a group of
  major new capabilities, or when the maintainer asks for one.
- **MAJOR**: only for breaking changes, and only when the maintainer asks.

Collect related changes in one release rather than publishing several in a row.
Published versions are permanent: never move a tag or reuse a number. See
[docs/versioning.md](docs/versioning.md) for the release steps.

## Working on the repository

- Commit directly to `main`; no feature branches.
- Never commit or print secrets. `KEYS_NEEDED.md` is ignored by git and holds
  real keys.
- Run `./scripts/format.sh` and `./scripts/lint.sh` before every commit.
- A feature is done when the server, every client, the docs and the changelog
  have it.
