#!/bin/sh
set -eu

CPM=${1:?usage: test.sh CPM}
TEST_ROOT=$(mktemp -d /tmp/core7-cpm-test.XXXXXX)
STAGE="$TEST_ROOT/stage"
REPO="$TEST_ROOT/repo"
ROOT="$TEST_ROOT/root"
trap 'rm -rf "$TEST_ROOT"' EXIT HUP INT TERM

mkdir -p "$STAGE/bin" "$REPO" "$ROOT"
printf '#!/bin/sh\necho cpm-test\n' > "$STAGE/bin/cpm-test"
chmod 0755 "$STAGE/bin/cpm-test"
ln -s cpm-test "$STAGE/bin/cpm-link"

"$CPM" pack cpm-test 0.1 "$STAGE" "$REPO/cpm-test.cpm"
test -s "$REPO/cpm-test.cpm"
"$CPM" --root "$ROOT" install "$REPO/cpm-test.cpm"
test -x "$ROOT/bin/cpm-test"
test -x "$ROOT/bin/cpm-link"
test "$("$ROOT/bin/cpm-test")" = cpm-test
test "$("$ROOT/bin/cpm-link")" = cpm-test
"$CPM" --root "$ROOT" verify cpm-test
printf 'tamper\n' >> "$ROOT/bin/cpm-test"
if "$CPM" --root "$ROOT" verify cpm-test >/dev/null 2>&1; then
	printf 'cpm: tamper verification unexpectedly passed\n' >&2
	exit 1
fi
test "$("$CPM" --root "$ROOT" list)" = cpm-test
"$CPM" --root "$ROOT" remove cpm-test
test ! -e "$ROOT/bin/cpm-test"
test ! -e "$ROOT/var/db/cpm/installed/cpm-test.list"

printf 'cpm: all tests passed\n'
