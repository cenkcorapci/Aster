# Publishing the client libraries

Pushing a release tag `vX.Y.Z` runs
[`publish-clients.yml`](../.github/workflows/publish-clients.yml). It checks that
every package carries the tag's version, tests all clients against that
version's server, and then uploads each one. Registries are independent: one
that fails does not stop the others.

| Registry | Secrets |
| --- | --- |
| PyPI | `PYPI_API_TOKEN` |
| crates.io | `CARGO_REGISTRY_TOKEN` |
| npm | `NPM_TOKEN` |
| Maven Central | `MAVEN_CENTRAL_USERNAME`, `MAVEN_CENTRAL_PASSWORD`, `MAVEN_GPG_KEY`, `MAVEN_GPG_PASSPHRASE` |
| Go | none; the workflow pushes the tag `clients/go/vX.Y.Z` |

**npm token.** Use a granular token with read and write access and "Bypass
two-factor authentication" ticked. Without it npm asks for a one-time password
and the upload fails.

A registry without its secrets is skipped with a warning, and one that already
has the version is left alone. So after adding a secret, run the workflow again
from the Actions tab with the existing tag.

**Names.** Maven Central accepts the group `dev.asterdb` once a DNS TXT record on
`asterdb.dev` proves ownership. The npm scope is the user or organization `asterdb`.

**Setting the secrets.** Keep `NAME=value` lines in `KEYS_NEEDED.md` in the
repository root, with the names from the table above. The file is gitignored. For the signing key, give the path of
the armored private key as `MAVEN_GPG_KEY_FILE=`. Then:

```bash
./scripts/set-publish-secrets.sh
```

The public half of the signing key must be on a key server, for example
`keyserver.ubuntu.com`, or Maven Central rejects the upload.

**Published versions are permanent.** No registry lets a version be replaced,
and most do not let it be deleted. Fix mistakes with a new patch release.
