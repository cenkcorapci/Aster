# Publishing the client libraries

There are two ways: by a workflow, or [by hand](#by-hand) from one computer.

## By workflow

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

## By hand

With `[skip ci]` in the message of the tagged commit, the tag starts no workflow.
Releases since 1.9.0 were published this way. Test first: nothing below does.

Keep the secrets in environment variables, not in arguments, which show in process
lists. Start in the root of a clean checkout of the tag, with `VERSION=X.Y.Z` exported.

| Registry | Commands |
| --- | --- |
| PyPI | `pipx run build clients/python`, then `pipx run twine upload clients/python/dist/*` with `TWINE_USERNAME=__token__` and the token as `TWINE_PASSWORD` |
| crates.io | `cargo publish` in `clients/rust`, with `CARGO_REGISTRY_TOKEN` |
| npm | In `clients/javascript`: `npm install --no-package-lock`, `npm run build`, then `npm publish --access public --userconfig FILE`. `FILE` is outside the repository and has the line `//registry.npmjs.org/:_authToken=${NODE_AUTH_TOKEN}` |
| Maven Central | `mvn -B -f clients/pom.xml deploy -Prelease -Drevision="$VERSION" -DexcludeArtifacts=aster-client-parent,aster-client-scala-parent`, with the four `MAVEN_` variables, Java 17 and the settings below. `MAVEN_GPG_KEY` holds the key itself |
| Go | `git tag "clients/go/v$VERSION" "v$VERSION^{}"`, then `git push origin "clients/go/v$VERSION"` |

Maven takes the login from a settings file, given with `-s FILE`:

```xml
<settings><servers><server>
  <id>central</id>
  <username>${env.MAVEN_CENTRAL_USERNAME}</username>
  <password>${env.MAVEN_CENTRAL_PASSWORD}</password>
</server></servers></settings>
```

The container image is built for each architecture and joined under one tag:

```bash
IMAGE_NAME=ghcr.io/cenkcorapci/aster
for arch in amd64 arm64; do
  IMAGE="${IMAGE_NAME}:${VERSION}-${arch}" ./scripts/docker-build.sh "$arch"
  docker push "${IMAGE_NAME}:${VERSION}-${arch}"
done
for tag in "$VERSION" latest; do
  docker buildx imagetools create -t "${IMAGE_NAME}:${tag}" \
    "${IMAGE_NAME}:${VERSION}-amd64" "${IMAGE_NAME}:${VERSION}-arm64"
done
```

Leave `latest` out for a pre-release. Afterwards install each package from its registry
and run it against the image.

## Published versions are permanent

No registry lets a version be replaced,
and most do not let it be deleted. Fix mistakes with a new patch release.
