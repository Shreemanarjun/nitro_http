#!/usr/bin/env bash
#
# Sets the package version everywhere it is stated: pubspec.yaml, the default
# user agent, and packages/nitro_http_dartnative (its version and its exact
# nitro_http pin). test/raw_mapping_test.dart fails when they, or the first
# CHANGELOG.md heading of either package, disagree.
#
#   tool/set-version.sh 0.0.8
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

version="${1:?usage: tool/set-version.sh <version>}"
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+([-+][0-9A-Za-z.-]+)?$ ]] ||
  { echo "not a version: $version" >&2; exit 2; }

sed -i.bak -E "s/^version: .*/version: $version/" pubspec.yaml
sed -i.bak -E "s#'nitro_http/[^']*'#'nitro_http/$version'#" lib/src/internal/raw_mapping.dart
dn=packages/nitro_http_dartnative
sed -i.bak -E "s/^version: .*/version: $version/; s/^  nitro_http: .*/  nitro_http: $version/" $dn/pubspec.yaml
sed -i.bak -E "s/\(.* → \`nitro_http\` [^)]*\)/($version → \`nitro_http\` $version)/" $dn/README.md
rm -f pubspec.yaml.bak lib/src/internal/raw_mapping.dart.bak $dn/pubspec.yaml.bak $dn/README.md.bak

echo "version $version: pubspec.yaml, lib/src/internal/raw_mapping.dart, $dn"
for changelog in CHANGELOG.md $dn/CHANGELOG.md; do
  grep -q "^## $version\$" $changelog ||
    echo "$changelog has no '## $version' heading yet — add one before releasing."
done
