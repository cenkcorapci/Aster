#!/usr/bin/env bash
# Copies the filled-in values of KEYS_NEEDED.md to GitHub Actions secrets.
# Never prints a value. Empty ones are left alone.
#
# Usage: ./scripts/set-publish-secrets.sh        (needs `gh auth login`)
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

file=KEYS_NEEDED.md
[[ -f "$file" ]] || { echo "error: $file not found; see docs/publishing.md" >&2; exit 1; }
git check-ignore -q "$file" || { echo "error: $file is not gitignored" >&2; exit 1; }
chmod 600 "$file"

for name in PYPI_API_TOKEN CARGO_REGISTRY_TOKEN NPM_TOKEN MAVEN_CENTRAL_USERNAME \
            MAVEN_CENTRAL_PASSWORD MAVEN_GPG_PASSPHRASE MAVEN_GPG_KEY_FILE; do
  value="$(sed -n "s/^${name}=//p" "$file" | head -1 | tr -d '\r')"
  if [[ -z "$value" ]]; then
    echo "skip  $name (empty)"
  elif [[ "$name" == MAVEN_GPG_KEY_FILE ]]; then
    value="${value/#\~/$HOME}"
    grep -q "BEGIN PGP PRIVATE KEY BLOCK" "$value" || { echo "error: $value is not an armored private key" >&2; exit 1; }
    gh secret set MAVEN_GPG_KEY < "$value" >/dev/null
    echo "set   MAVEN_GPG_KEY"
  else
    printf '%s' "$value" | gh secret set "$name" >/dev/null
    echo "set   $name"
  fi
done
