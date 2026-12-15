#!/usr/bin/env bash
# Copyright 2026 p7cq <707c71@gmail.com>
# SPDX-License-Identifier: Apache-2.0

# End-to-end tests for the pkcs11 key backend, on ephemeral SoftHSM2 tokens.
# Covers the single-token layout (both init paths: generate on a fresh
# token, adopt on a second store over the same token), the split-token
# layout (root key on its own token with its own PIN) and the hybrid
# layout (pkcs11 root, internal signing). Skips (exit 77) if SoftHSM2 is
# not installed.
# Usage: e2e-hsm.sh <path-to-yca-binary>
# shellcheck disable=SC2015  # `cmd && ok || bad` is the assert idiom; ok/bad never fail
set -u

# Prevent a cascade-fail due to inherited environment variables.
unset CA_HSM_PIN CA_HSM_ROOT_PIN

BIN="$(realpath "${1:?usage: e2e-hsm.sh <yca-binary>}")"

MODULE=""
for m in /usr/lib/softhsm/libsofthsm2.so /usr/lib/pkcs11/libsofthsm2.so \
  /usr/lib/x86_64-linux-gnu/softhsm/libsofthsm2.so \
  /opt/homebrew/lib/softhsm/libsofthsm2.so \
  /usr/lib64/softhsm/libsofthsm2.so \
  /usr/local/lib/softhsm/libsofthsm2.so; do
  [ -f "$m" ] && MODULE="$m" && break
done
if ! command -v softhsm2-util >/dev/null 2>&1 || [ -z "$MODULE" ]; then
  echo "e2e-hsm: SKIPPED (softhsm2 not installed)"
  exit 77
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
CFG="$WORK/yca.toml"
PKI="$WORK/pki"
PKI2="$WORK/pki2"
cd "$WORK" || exit 1
LOG="$WORK/yca.log"

# Ephemeral token: config + token dir live under $WORK.
export SOFTHSM2_CONF="$WORK/softhsm2.conf"
mkdir -p "$WORK/tokens"
cat >"$SOFTHSM2_CONF" <<EOF
directories.tokendir = $WORK/tokens
objectstore.backend = file
EOF
PIN=1234
softhsm2-util --init-token --free --label yca-hsm \
  --pin "$PIN" --so-pin 87654321 >/dev/null

# Botan signs X.509 through the hash-on-token mechanisms (CKM_ECDSA_SHAxxx),
# which SoftHSM offers only since 2.7.0 - see docs/softhsm.md. On the 2.6.1
# still shipped by Debian, init would fail at the first signature (PKCS11
# error 112) despite key generation working. Probe when pkcs11-tool is
# around; without it, proceed and let the suite speak.
if command -v pkcs11-tool >/dev/null 2>&1 &&
  ! pkcs11-tool --module "$MODULE" -M 2>/dev/null | grep -q "ECDSA-SHA"; then
  echo "e2e-hsm: SKIPPED (SoftHSM < 2.7.0: no CKM_ECDSA_SHAxxx mechanisms)"
  exit 77
fi

# Each layout gets its own file rather than a sed over a base one: with the
# sections, "cn" and "key_backend" are spelled the same in [root] and
# [ca.*], so a line-anchored substitution could not tell them apart.
# $1 name prefix, $2 root slug prefix, $3 CA slug prefix, $4 [root] extra
# lines, $5 [ca.tls] extra lines, $6 [pkcs11] extra lines.
gen_cfg() {
  cat <<EOF
[pki]
org_name = "Example"
country_code = "CA"
repository_host = "pki.example.ca"

[pkcs11]
module = "$MODULE"
$6

[root]
$4
cn = "$1 Root E1"
key_algorithm = "ecdsa-p384"
valid_days = 8192
slug_prefix = "$2"

[ca.tls]
$5
profiles = ["server", "client"]
cn = "$1 CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "$3"
policies = { server = ["1.3.6.1.4.1.32473.1.1"], client = ["1.3.6.1.4.1.32473.1.2"] }

[ca.tls.ee]
key_algorithm = "ecdsa-p256"
valid_days = 397
EOF
}

# Single-token layout: both CA keys on one token, via the shared default.
gen_cfg ETS ets-root-e ca-e 'key_backend = "pkcs11"' 'key_backend = "pkcs11"' \
  'token_label = "yca-hsm"' >"$CFG"

PASS=0
FAIL=0
ok() {
  PASS=$((PASS + 1))
  echo "  ok  : $1"
}
bad() {
  FAIL=$((FAIL + 1))
  echo "  FAIL: $1"
}
w() { "$BIN" --config "$CFG" --store "$PKI" "$@"; }
# Token-held CA keys must reach the certificate as an uncompressed SEC1
# point (some verifiers, e.g. mbedTLS, reject 0x02/0x03): for P-384 the
# SPKI ends with BIT STRING 03 62 00 04 || X || Y (100 bytes).
spki_uncompressed() {
  [ "$(openssl x509 -in "$1" -noout -pubkey 2>/dev/null |
    openssl pkey -pubin -outform DER 2>/dev/null |
    tail -c 100 | od -An -tx1 -N4 | tr -d ' \n')" = "03620004" ]
}

export CA_HSM_PIN="$PIN"

# --- init requires the PIN, not a passphrase ---
(env -u CA_HSM_PIN "$BIN" --config "$CFG" --store "$PKI" init >/dev/null 2>&1) &&
  bad "init without CA_HSM_PIN accepted" || ok "init without CA_HSM_PIN rejected"
OUT="$(w init 2>&1)" && ok "init (generate path) exits 0" || bad "init exit code"
printf '%s' "$OUT" | awk 'NR == 4{ print $1 }' | grep -qE '[[:xdigit:]]+' &&
  bad "passphrase generated in pkcs11 mode" || ok "no passphrase generated (init)"
grep -q "generating keypair 'ets-root-e1' on the token" "$LOG" &&
  ok "root key generated on token" || bad "root key not generated on token"

# --- keys live on the token, not in the store ---
[ "$(sqlite3 "$PKI/ca-store.db" 'SELECT COUNT(*) FROM keys')" = "0" ] &&
  ok "store keys table is empty" || bad "keys present in SQLite store"
if command -v pkcs11-tool >/dev/null 2>&1; then
  LISTING="$(pkcs11-tool --module "$MODULE" --login --pin "$PIN" \
    --list-objects --type privkey 2>/dev/null)"
  printf '%s' "$LISTING" | grep -q "ets-root-e1" &&
    ok "token holds root privkey" || bad "root privkey missing on token"
  printf '%s' "$LISTING" | grep -q "ca-e1" &&
    ok "token holds signing privkey" || bad "signing privkey missing on token"
fi
spki_uncompressed "$PKI/ca/ets-root-e1.pem" &&
  ok "root SPKI point uncompressed" || bad "root SPKI point not uncompressed"
spki_uncompressed "$PKI/ca/ca-e1.pem" &&
  ok "signing CA SPKI point uncompressed" ||
  bad "signing CA SPKI point not uncompressed"

# --- issuance + chain (signature made by the token) ---
w create server --cn server.ca >/dev/null 2>&1 && ok "create server" || bad "create server"
openssl verify -CAfile "$PKI/ca/ets-root-e1.pem" \
  -untrusted "$PKI/ca/ca-e1.pem" "$PKI/ee/server/server.ca.crt" >/dev/null 2>&1 &&
  ok "EE chain verifies to root" || bad "chain verify failed"

# --- the module path is an applied setting, moved with config apply ---
ln -s "$MODULE" "$WORK/moved-module.so"
sed "s|module = \"$MODULE\"|module = \"$WORK/moved-module.so\"|" "$CFG" \
  >"$WORK/moved.toml"
wm() { "$BIN" --config "$WORK/moved.toml" --store "$PKI" "$@"; }
wm config diff 2>/dev/null | grep -q '\[pkcs11\] module: .* -> .*moved-module.so$' &&
  ok "a module path change is pending" || bad "module path change not reported"
wm config apply >/dev/null 2>&1 && ok "module path applied" ||
  bad "module path apply"
wm create server --cn moved.ca >/dev/null 2>&1 &&
  ok "issuance through the applied module path" || bad "issuance after the move"
# The store's path is the one in use, whatever the file says.
rm "$WORK/moved-module.so"
w create server --cn stale.ca >/dev/null 2>&1 &&
  bad "issuance used the file's module path" ||
  ok "issuance uses the applied module path, not the file's"
w config apply >/dev/null 2>&1 && w create server --cn back.ca >/dev/null 2>&1 &&
  ok "module path applied back" || bad "module path apply back"

# --- wrong PIN rejected (no retry loop; softhsm has no lockout) ---
(
  export CA_HSM_PIN=9999
  w create server --cn wp.ca >/dev/null 2>&1
) &&
  bad "wrong PIN accepted" || ok "wrong PIN rejected"

# --- revoke: CRL signed by the token key ---
w revoke server --cn server.ca --reason keyCompromise >/dev/null 2>&1 &&
  ok "revoke server" || bad "revoke server"
openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -CAfile "$PKI/ca/ca-e1.pem" -noout >/dev/null 2>&1 &&
  ok "signing CRL is signed/valid" || bad "CRL verify failed"

# --- adopt path: a second store over the same token reuses the keys ---
"$BIN" --config "$CFG" --store "$PKI2" init >/dev/null 2>&1 &&
  ok "init (adopt path) exits 0" || bad "adopt init failed"
grep -q "using existing token keypair 'ets-root-e1'" "$LOG" &&
  ok "existing root keypair adopted" || bad "adopt not logged"
openssl x509 -in "$PKI/ca/ets-root-e1.pem" -pubkey -noout >"$WORK/pub1" 2>/dev/null
openssl x509 -in "$PKI2/ca/ets-root-e1.pem" -pubkey -noout >"$WORK/pub2" 2>/dev/null
diff -q "$WORK/pub1" "$WORK/pub2" >/dev/null &&
  ok "adopted root has the same public key" || bad "adopted key differs"

# --- config guard: pkcs11_* without the backend ---
grep -v '^key_backend' "$CFG" >"$WORK/half.toml"
"$BIN" --config "$WORK/half.toml" --store "$WORK/pki3" init >/dev/null 2>&1 &&
  bad "pkcs11_* without backend accepted" || ok "pkcs11_* without backend rejected"

# =========================================================================
# Split-token layout: the root key on its own token with its own PIN.
# =========================================================================
RPIN=5678
softhsm2-util --init-token --free --label yca-split-root \
  --pin "$RPIN" --so-pin 87654321 >/dev/null

CFG2="$WORK/split.toml"
gen_cfg SR sr-root-e sr-ca-e \
  'key_backend = "pkcs11"
token_label = "yca-split-root"' \
  'key_backend = "pkcs11"' 'token_label = "yca-hsm"' >"$CFG2"
SPKI="$WORK/pki-split"
w2() { "$BIN" --config "$CFG2" --store "$SPKI" "$@"; }

# The root PIN falls back to CA_HSM_PIN, which is wrong for the root token.
(
  unset CA_HSM_ROOT_PIN
  "$BIN" --config "$CFG2" --store "$WORK/pki-splitx" init >/dev/null 2>&1
) &&
  bad "split init with fallback PIN accepted" ||
  ok "split init needs the root token PIN (fallback is the signing PIN)"

export CA_HSM_ROOT_PIN="$RPIN"
w2 init >/dev/null 2>&1 && ok "split init exits 0" || bad "split init"
grep -q "generating keypair 'sr-root-e1' on the token" "$LOG" &&
  ok "split root key generated" || bad "split root key not generated"
spki_uncompressed "$SPKI/ca/sr-root-e1.pem" &&
  ok "split root SPKI point uncompressed" ||
  bad "split root SPKI point not uncompressed"
spki_uncompressed "$SPKI/ca/sr-ca-e1.pem" &&
  ok "split signing CA SPKI point uncompressed" ||
  bad "split signing CA SPKI point not uncompressed"
if command -v pkcs11-tool >/dev/null 2>&1; then
  ROOT_LST="$(pkcs11-tool --module "$MODULE" --token-label yca-split-root \
    --login --pin "$RPIN" --list-objects --type privkey 2>/dev/null)"
  SIGN_LST="$(pkcs11-tool --module "$MODULE" --token-label yca-hsm \
    --login --pin "$PIN" --list-objects --type privkey 2>/dev/null)"
  printf '%s' "$ROOT_LST" | grep -q "sr-root-e1" &&
    ok "root token holds the root key" || bad "root key not on the root token"
  printf '%s' "$ROOT_LST" | grep -q "sr-ca-e1" &&
    bad "signing key leaked onto the root token" ||
    ok "signing key not on the root token"
  printf '%s' "$SIGN_LST" | grep -q "sr-ca-e1" &&
    ok "signing token holds the signing key" ||
    bad "signing key not on the signing token"
fi

# Adopt path: a second split store over the same two tokens reuses the keys.
"$BIN" --config "$CFG2" --store "$WORK/pki-split2" init >/dev/null 2>&1 &&
  ok "split init (adopt path) exits 0" || bad "split adopt init"
grep -q "using existing token keypair 'sr-root-e1'" "$LOG" &&
  ok "split root keypair adopted" || bad "split adopt not logged"

# Daily issuance must not touch the root token: a wrong root PIN is
# irrelevant to create and to the signing CRL scope.
(
  export CA_HSM_ROOT_PIN=9999
  w2 create server --cn split.ca >/dev/null 2>&1
) &&
  ok "create with only the signing token" || bad "create touched the root token"
openssl verify -CAfile "$SPKI/ca/sr-root-e1.pem" \
  -untrusted "$SPKI/ca/sr-ca-e1.pem" "$SPKI/ee/server/split.ca.crt" >/dev/null 2>&1 &&
  ok "split EE chain verifies" || bad "split chain verify failed"
(
  export CA_HSM_ROOT_PIN=9999
  w2 refresh crl signing >/dev/null 2>&1
) &&
  ok "signing CRL refresh with only the signing token" ||
  bad "signing refresh touched the root token"

# Root ceremonies must not touch the signing token.
(
  export CA_HSM_PIN=9999
  w2 refresh crl root >/dev/null 2>&1
) &&
  ok "root CRL refresh with only the root token" ||
  bad "root refresh touched the signing token"

# The rotation ceremony needs both tokens.
(
  export CA_HSM_ROOT_PIN=9999
  w2 renew signing-ca --new-cn "SR CA E2" \
    >/dev/null 2>&1
) &&
  bad "renew accepted a wrong root PIN" || ok "renew needs the root token"
w2 renew signing-ca --new-cn "SR CA E2" >/dev/null 2>&1 &&
  ok "renew with both tokens" || bad "renew with both tokens"
(
  export CA_HSM_PIN=9999
  w2 revoke ca --cn "SR CA E1" --reason cACompromise \
    >/dev/null 2>&1
) &&
  ok "revoke ca with only the root token" ||
  bad "revoke ca touched the signing token"

# A rotation may move the CA to another token: the file names where the next
# generation's key goes, each existing generation keeps its own.
softhsm2-util --init-token --free --label yca-next \
  --pin "$PIN" --so-pin 87654321 >/dev/null
CFG2N="$WORK/split-next.toml"
sed 's/token_label = "yca-hsm"/token_label = "yca-next"/' "$CFG2" >"$CFG2N"
w2n() { "$BIN" --config "$CFG2N" --store "$SPKI" "$@"; }
w2 create server --cn gen2.split.ca >/dev/null 2>&1 &&
  ok "leaf under generation 2" || bad "leaf under generation 2"
w2n renew signing-ca --new-cn "SR CA E3" >/dev/null 2>&1 &&
  ok "renew onto another token" || bad "renew onto another token"
if command -v pkcs11-tool >/dev/null 2>&1; then
  pkcs11-tool --module "$MODULE" --token-label yca-next --login --pin "$PIN" \
    --list-objects --type privkey 2>/dev/null | grep -q "sr-ca-e3" &&
    ok "generation 3 key on the new token" || bad "generation 3 key misplaced"
  pkcs11-tool --module "$MODULE" --token-label yca-hsm --login --pin "$PIN" \
    --list-objects --type privkey 2>/dev/null | grep -q "sr-ca-e3" &&
    bad "generation 3 key on the old token" ||
    ok "old token holds no generation 3 key"
fi
w2n create server --cn gen3.split.ca >/dev/null 2>&1 &&
  openssl verify -CAfile "$SPKI/ca/sr-root-e1.pem" \
    -untrusted "$SPKI/ca/sr-ca-e3.pem" "$SPKI/ee/server/gen3.split.ca.crt" \
    >/dev/null 2>&1 &&
  ok "issuance with the key on the new token" || bad "issuance after the move"
w2n revoke server --cn gen2.split.ca >/dev/null 2>&1 &&
  ok "generation 2 still signs its CRL from the old token" ||
  bad "revoke under the moved CA"
w2n refresh crl signing >/dev/null 2>&1 &&
  ok "signing CRL refresh across both tokens" || bad "refresh across tokens"
unset CA_HSM_ROOT_PIN

# =========================================================================
# Hybrid layout: pkcs11 root (token in the safe), internal signing key.
# =========================================================================
HPIN=9012
HPASS="hy-pass-0000"
softhsm2-util --init-token --free --label yca-hy-root \
  --pin "$HPIN" --so-pin 87654321 >/dev/null

CFG3="$WORK/hybrid.toml"
gen_cfg HY hy-root-e hy-ca-e \
  'key_backend = "pkcs11"
token_label = "yca-hy-root"' \
  '' '' >"$CFG3"
HPKI="$WORK/pki-hy"
w3() { "$BIN" --config "$CFG3" --store "$HPKI" "$@"; }

# The internal signing key wants a passphrase: one is generated when unset.
OUT="$(env -u CA_HSM_PIN -u CA_STORE_PASSPHRASE CA_HSM_ROOT_PIN="$HPIN" \
  "$BIN" --config "$CFG3" --store "$WORK/pki-hy-gen" init 2>&1)" &&
  ok "hybrid init (generated passphrase) exits 0" || bad "hybrid gen init"
printf '%s' "$OUT" | awk 'NR == 4{ print $1 }' | grep -E '[[:xdigit:]]+' &&
  ok "hybrid generates a passphrase" || bad "no passphrase generated (hybrid)"

export CA_STORE_PASSPHRASE="$HPASS"
(
  unset CA_HSM_PIN
  export CA_HSM_ROOT_PIN="$HPIN"
  w3 init >/dev/null 2>&1
) &&
  ok "hybrid init exits 0 (no signing PIN needed)" || bad "hybrid init"
grep -q "generating keypair 'hy-root-e1' on the token" "$LOG" &&
  ok "hybrid root key generated on token" || bad "hybrid root key not on token"
spki_uncompressed "$HPKI/ca/hy-root-e1.pem" &&
  ok "hybrid root SPKI point uncompressed" ||
  bad "hybrid root SPKI point not uncompressed"
[ "$(sqlite3 "$HPKI/ca-store.db" 'SELECT COUNT(*) FROM keys')" = "1" ] &&
  ok "store holds exactly the signing key" || bad "unexpected store keys count"
if command -v pkcs11-tool >/dev/null 2>&1; then
  HY_LST="$(pkcs11-tool --module "$MODULE" --token-label yca-hy-root \
    --login --pin "$HPIN" --list-objects --type privkey 2>/dev/null)"
  printf '%s' "$HY_LST" | grep -q "hy-root-e1" &&
    ok "hybrid token holds the root key" || bad "root key missing on token"
  printf '%s' "$HY_LST" | grep -q "hy-ca-e1" &&
    bad "signing key leaked onto the token" || ok "signing key stays software"
fi

# Issuance and the signing CRL scope run on the passphrase alone.
(
  unset CA_HSM_PIN CA_HSM_ROOT_PIN
  w3 create server --cn hy.ca >/dev/null 2>&1
) &&
  ok "create with no token PIN" || bad "create wanted a PIN"
openssl verify -CAfile "$HPKI/ca/hy-root-e1.pem" \
  -untrusted "$HPKI/ca/hy-ca-e1.pem" "$HPKI/ee/server/hy.ca.crt" >/dev/null 2>&1 &&
  ok "hybrid EE chain verifies" || bad "hybrid chain verify failed"
(
  export CA_STORE_PASSPHRASE=wrong
  w3 create server --cn hw.ca \
    >/dev/null 2>&1
) &&
  bad "wrong passphrase accepted" || ok "wrong passphrase rejected"
(
  unset CA_HSM_PIN CA_HSM_ROOT_PIN
  w3 refresh crl signing >/dev/null 2>&1
) &&
  ok "signing CRL refresh on the passphrase alone" || bad "signing refresh"

# Root ceremonies want the root PIN (and only it for the root CRL).
(
  unset CA_HSM_PIN CA_HSM_ROOT_PIN
  w3 refresh crl root >/dev/null 2>&1
) &&
  bad "root refresh without a PIN accepted" || ok "root refresh needs the PIN"
(
  unset CA_HSM_PIN CA_STORE_PASSPHRASE
  export CA_HSM_ROOT_PIN="$HPIN"
  w3 refresh crl root >/dev/null 2>&1
) &&
  ok "root CRL refresh with only the root PIN" || bad "root refresh"
(
  unset CA_HSM_PIN CA_HSM_ROOT_PIN
  w3 renew signing-ca --new-cn "HY CA E2" >/dev/null 2>&1
) &&
  bad "renew without the root PIN accepted" || ok "renew needs the root PIN"
(CA_HSM_ROOT_PIN="$HPIN" w3 renew signing-ca --new-cn "HY CA E2" \
  >/dev/null 2>&1) &&
  ok "renew with PIN + passphrase" || bad "hybrid renew"
[ "$(sqlite3 "$HPKI/ca-store.db" 'SELECT COUNT(*) FROM keys')" = "2" ] &&
  ok "new signing key persisted in the store" || bad "renewed key not stored"

# With the root token gone (in the safe), daily operation is unaffected
# and root ceremonies fail cleanly.
softhsm2-util --delete-token --token yca-hy-root >/dev/null 2>&1
(
  unset CA_HSM_PIN CA_HSM_ROOT_PIN
  w3 create server --cn hy2.ca >/dev/null 2>&1
) &&
  ok "create with the root token removed" || bad "create needs the root token"
(CA_HSM_ROOT_PIN="$HPIN" w3 refresh crl root >/dev/null 2>&1) &&
  bad "root refresh without the token accepted" ||
  ok "root refresh fails without the token"
unset CA_STORE_PASSPHRASE

echo
echo "e2e-hsm: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
