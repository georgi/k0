#!/bin/sh
# Runs every test. ok/: stdout must match .out. err/: diagnostics must match .err. trap/: stderr must match .err, exit 3.
cd "$(dirname "$0")/.." || exit 1
K0=./build/k0
pass=0; fail=0
T=$(mktemp -d)
check() { # name expected actual
  if cmp -s "$2" "$3"; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL $1"; diff "$2" "$3" | head -20; fi
}
for f in tests/ok/*.k0; do
  $K0 run "$f" one two > "$T/out" 2> "$T/err"; rc=$?
  cat "$T/err" >> "$T/out"
  if [ -f "${f%.k0}.rc" ] || [ "$rc" -ne 0 ]; then echo "rc=$rc" >> "$T/out"; fi
  check "$f" "${f%.k0}.out" "$T/out"
done
for f in tests/err/*.k0; do
  $K0 check "$f" 2> "$T/err"; rc=$?
  [ $rc -eq 1 ] || echo "exit=$rc" >> "$T/err"
  check "$f" "${f%.k0}.err" "$T/err"
done
for f in tests/trap/*.k0; do
  $K0 run "$f" > /dev/null 2> "$T/err"; rc=$?
  [ $rc -eq 3 ] || echo "exit=$rc" >> "$T/err"
  check "$f" "${f%.k0}.err" "$T/err"
done
mkdir "$T/*"
printf 'fn main() { print(7) }\n' > "$T/*/file\".k0"
if $K0 build "$T/*/file\".k0" --release -o "$T/program" 2> "$T/err"; then
  "$T/program" > "$T/out" || echo "exit=$?" >> "$T/out"
else
  cat "$T/err" > "$T/out"
fi
echo 7 > "$T/want"
check 'build flags after source and escaped filename' "$T/want" "$T/out"
$K0 build -o > /dev/null 2> "$T/err"
rc=$?
if [ "$rc" -eq 2 ] && head -1 "$T/err" | grep -q '^usage:'; then
  pass=$((pass+1))
else
  echo 'FAIL build -o without output path'; fail=$((fail+1))
fi
$K0 check "$T/missing\".k0" 2> "$T/err"
printf '{"code":"E000","msg":"cannot_read","file":"%s/missing\\".k0"}\n' "$T" > "$T/want"
check 'escaped cannot_read diagnostic' "$T/want" "$T/err"
rm -rf "$T"
echo "pass=$pass fail=$fail"
[ $fail -eq 0 ]
