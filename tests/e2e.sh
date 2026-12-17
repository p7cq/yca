#!/usr/bin/env bash
# Copyright 2026 p7cq <707c71@gmail.com>
# SPDX-License-Identifier: Apache-2.0

# End-to-end tests for the yca CA CLI.
# Usage: e2e.sh <path-to-yca-binary>
# shellcheck disable=SC2015  # `cmd && ok || bad` is the assert idiom; ok/bad never fail
set -u

BIN="$(realpath "${1:?usage: e2e.sh <yca-binary>}")"
# The suite exercises the passphrase-generation path on init; an inherited
# passphrase from the caller's environment would skip it and cascade-fail.
unset CA_STORE_PASSPHRASE
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
CFG="$WORK/yca.toml"
PKI="$WORK/pki"
# Diagnostics go to the log file (yca.log next to the store dir); errors
# are mirrored to stderr. Log assertions grep $WORK/yca.log.
cd "$WORK" || exit 1
LOG="$WORK/yca.log"

cat >"$CFG" <<'EOF'
[pki]
org_name = "Example"
country_code = "CA"
repository_host = "pki.example.ca"

[root]
cn = "ETS Root E1"
key_algorithm = "ecdsa-p384"
valid_days = 8192
slug_prefix = "ets-root-e"

[ca.tls]
profiles = ["server", "client"]
cn = "CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "ca-e"
policies = { server = ["1.3.6.1.4.1.32473.1.1"], client = ["1.3.6.1.4.1.32473.1.2"] }

[ca.tls.ee]
key_algorithm = "ecdsa-p256"
valid_days = 397
EOF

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
# openssl date ("Jul  2 16:42:14 2026 GMT") -> epoch seconds; GNU date takes
# -d, BSD (macOS) needs -j -f <format>.
epoch() {
  date -u -d "$1" +%s 2>/dev/null ||
    date -j -u -f "%b %e %H:%M:%S %Y %Z" "$1" +%s
}

# --- before init ---
w >/dev/null 2>&1 && ok "bare yca shows help (exit 0)" || bad "bare yca failed"
w create server --cn x.ca >/dev/null 2>&1 &&
  bad "command works before init" || ok "command before init rejected"
ERR="$(w config diff 2>&1 >/dev/null)"
printf '%s' "$ERR" | grep -q "not initialized" &&
  ok "before-init error shown on stderr" || bad "before-init error silent"
w --version | grep -Eq '^yca version [0-9]+\.[0-9]+\.[0-9]+$' &&
  ok "--version prints semver" || bad "--version output"
[ ! -e "$PKI" ] && ok "read cmd does not create the store dir" ||
  bad "store dir conjured by read cmd"

# --- init ---
OUT="$(w init 2>&1)" && ok "init exits 0" || bad "init exit code"
PHRASE="$(printf '%s\n' "$OUT" | awk 'NR==4{ print $1 }' | grep -E '[[:xdigit:]]+')"
[ -n "$PHRASE" ] && ok "passphrase generated once" || bad "no passphrase shown"
export CA_STORE_PASSPHRASE="$PHRASE"
[ -f "$PKI/ca-store.db" ] && ok "store ca-store.db created" || bad "store missing"
for f in ets-root-e1.pem ets-root-e1.crt ets-root-e1.crl \
  ca-e1.pem ca-e1.crt ca-e1.crl; do
  [ -f "$PKI/ca/$f" ] && ok "ca/$f written" || bad "ca/$f missing"
done

# --- permissions: 700 dirs, 400 artifacts, 600 store ---
# shellcheck disable=SC2012  # ls is portable here (GNU/BSD); names are controlled slugs
perm() { ls -ld "$1" | cut -c1-10; }
[ "$(perm "$PKI")" = "drwx------" ] && ok "store dir is 700" || bad "store dir perms: $(perm "$PKI")"
[ "$(perm "$PKI/ca")" = "drwx------" ] && ok "ca dir is 700" || bad "ca dir perms: $(perm "$PKI/ca")"
[ "$(perm "$PKI/ca-store.db")" = "-rw-------" ] && ok "store is 600" || bad "store perms: $(perm "$PKI/ca-store.db")"
[ "$(perm "$PKI/ca/ca-e1.pem")" = "-r--------" ] && ok "ca pem is 400" || bad "ca pem perms: $(perm "$PKI/ca/ca-e1.pem")"
[ "$(perm "$PKI/ca/ca-e1.crl")" = "-r--------" ] && ok "crl is 400" || bad "crl perms: $(perm "$PKI/ca/ca-e1.crl")"

# --- re-init + passphrase ---
w init >/dev/null 2>&1 && bad "re-init accepted" || ok "re-init rejected (already initialized)"
(
  export CA_STORE_PASSPHRASE=wrong
  w create server --cn wp.ca >/dev/null 2>&1
) &&
  bad "wrong passphrase accepted" || ok "wrong passphrase rejected"

# --- create server + chain ---
w create server --cn server.ca >/dev/null 2>&1 && ok "create server" || bad "create server (bad)"
{ [ -f "$PKI/ee/server/server.ca.crt" ] && [ -f "$PKI/ee/server/server.ca.key" ]; } &&
  ok "ee cert+key delivered" || bad "ee artifacts missing"
[ "$(perm "$PKI/ee")" = "drwx------" ] && ok "ee dir is 700" || bad "ee dir perms: $(perm "$PKI/ee")"
[ "$(perm "$PKI/ee/server")" = "drwx------" ] && ok "ee/server dir is 700" || bad "ee/server dir perms: $(perm "$PKI/ee/server")"
[ "$(perm "$PKI/ee/server/server.ca.key")" = "-r--------" ] && ok "ee key is 400" || bad "ee key perms: $(perm "$PKI/ee/server/server.ca.key")"
[ "$(perm "$PKI/ee/server/server.ca.crt")" = "-r--------" ] && ok "ee crt is 400" || bad "ee crt perms: $(perm "$PKI/ee/server/server.ca.crt")"
openssl verify -CAfile "$PKI/ca/ets-root-e1.pem" \
  -untrusted "$PKI/ca/ca-e1.pem" "$PKI/ee/server/server.ca.crt" >/dev/null 2>&1 &&
  ok "EE chain verifies to root" || bad "chain verify failed"
w get server --cn server.ca 2>/dev/null |
  openssl x509 -noout -ext subjectAltName 2>/dev/null | grep -q "DNS:server.ca" &&
  ok "server auto DNS:CN SAN" || bad "auto SAN missing"

# --- subject DN encoding order: C, O, CN, from the anchor to the leaf ---
# The order is the certificate's, not a rendering choice: a directoryName
# name constraint is compared position by position and must be a prefix of
# the name, so a CN-first DN could never sit inside a C, O subtree.
# -nameopt oneline prints the encoding order; rfc2253 reverses it, which is
# what makes this easy to read backwards, so both directions are asserted here.
for f in "$PKI/ca/ets-root-e1.pem" "$PKI/ca/ca-e1.pem" "$PKI/ee/server/server.ca.crt"; do
  openssl x509 -in "$f" -noout -subject -nameopt oneline 2>/dev/null |
    grep -q "^subject=C = CA, O = Example, CN = " &&
    ok "subject encoded C, O, CN: $(basename "$f")" ||
    bad "subject order in $(basename "$f")"
done
openssl x509 -in "$PKI/ee/server/server.ca.crt" -noout -subject -nameopt rfc2253 2>/dev/null |
  grep -q "^subject=CN=server.ca,O=Example,C=CA$" &&
  ok "rfc2253 renders the same DN reversed" || bad "rfc2253 rendering"
# The issuer field is the issuer's subject verbatim, so the orders agree.
openssl x509 -in "$PKI/ee/server/server.ca.crt" -noout -issuer -nameopt oneline 2>/dev/null |
  grep -q "^issuer=C = CA, O = Example, CN = CA E1$" &&
  ok "issuer field copies the CA's subject DN" || bad "issuer DN"

# --- client SAN rule ---
w create client --cn "No SAN" >/dev/null 2>&1 &&
  bad "client without --san accepted" || ok "client without --san rejected"
w create client --cn "Client" --san=email:p@example.ca >/dev/null 2>&1 &&
  ok "create client with SAN" || bad "create client failed"

# --- the CN names files and log lines: no '/', no control characters ---
CA_CRT_SUM="$(cksum <"$PKI/ca/ca-e1.crt")"
w create client --cn '../ca/ca-e1' --san=dns:t.example.ca >/dev/null 2>&1 &&
  bad "CN with a path separator accepted" || ok "CN with a path separator rejected"
[ "$(cksum <"$PKI/ca/ca-e1.crt")" = "$CA_CRT_SUM" ] && [ ! -e "$PKI/ca/ca-e1.key" ] &&
  ok "CA artifacts untouched by a traversing CN" || bad "CA artifacts overwritten"
w create client --cn "$(printf 'bob\nFORGED by cn')" --san=dns:t.example.ca >/dev/null 2>&1 &&
  bad "CN with a newline accepted" || ok "CN with a newline rejected"
grep -q '^FORGED by cn' "$LOG" &&
  bad "log line forged through the CN" || ok "a newline in the CN starts no log line"

# --- uri SAN: both profiles, one per certificate ---
w create client --cn workload --san=uri:https://example.ca/app \
  >/dev/null 2>&1 && ok "create client with uri SAN only" || bad "client uri SAN"
w get client --cn workload 2>/dev/null |
  openssl x509 -noout -ext subjectAltName 2>/dev/null |
  grep -q "URI:https://example.ca/app" &&
  ok "uri SAN present in the certificate" || bad "uri SAN missing"
w create server --cn svc.example.ca --san=uri:https://example.ca/svc \
  >/dev/null 2>&1 && ok "create server with uri SAN" || bad "server uri SAN"
w create client --cn badsid3 --san=uri:example.ca/wl >/dev/null 2>&1 &&
  bad "relative uri SAN accepted" || ok "relative uri SAN rejected"
w create client --cn twouris --san=uri:https://example.ca/a \
  --san=uri:https://example.ca/b >/dev/null 2>&1 &&
  bad "two uri SANs accepted" || ok "two uri SANs rejected"
# A SPIFFE ID is issued by the svid profile alone, whatever the case of the
# scheme: a validator may read "SPIFFE:" as one.
SIDERR="$(w create client --cn sid --san=uri:spiffe://example.ca/ns/prod/sa/web 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$SIDERR" | grep -q "'svid' profile" &&
  ok "a SPIFFE ID under client is refused, naming svid" ||
  bad "client SPIFFE ID: $SIDERR"
w create server --cn sid.example.ca --san=uri:spiffe://example.ca/svc >/dev/null 2>&1 &&
  bad "SPIFFE ID issued under server" || ok "a SPIFFE ID under server is refused"
w create client --cn sid2 --san=uri:SPIFFE://Example.COM/a >/dev/null 2>&1 &&
  bad "uppercase spiffe scheme issued under client" ||
  ok "an uppercase spiffe scheme is still a SPIFFE ID"
# A name the CA cannot encode is refused with its reason.
ENCERR="$(w create client --cn badhost --san=uri:https://ex_ample.ca/app 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$ENCERR" | grep "https://ex_ample.ca/app" |
  grep -q "cannot be encoded" &&
  ok "a uri SAN that cannot be encoded is refused with its reason" ||
  bad "unencodable uri SAN: $ENCERR"
ENCERR="$(w create client --cn badmail --san=email:nodomain 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$ENCERR" | grep -q "cannot be encoded" &&
  ok "an email SAN that cannot be encoded is refused with its reason" ||
  bad "unencodable email SAN: $ENCERR"
# A wildcard over a TLD is refused by the rule for a dns name.
WERR="$(w create server --cn '*.ca' 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$WERR" | grep -q "must be a DNS host name" &&
  ok "a wildcard CN over a TLD is refused" || bad "wildcard CN over a TLD: $WERR"
WERR="$(w create server --cn wtld.example.ca --san='dns:*.ca' 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$WERR" | grep -q "must be an ASCII hostname" &&
  ok "a wildcard SAN over a TLD is refused" || bad "wildcard SAN over a TLD: $WERR"
# A wildcard names a server: no other profile carries one.
WERR="$(w create client --cn wcl --san='dns:*.in.example.ca' 2>&1 >/dev/null)"
[ $? -eq 4 ] && printf '%s' "$WERR" | grep -q "carries no wildcard" &&
  ok "a wildcard under client is refused (exit 4)" ||
  bad "wildcard under client: $WERR"

# --- uniqueness (cn, profile) ---
w create server --cn foo.ca >/dev/null 2>&1 && ok "server foo.ca" || bad "server foo.ca"
FOO_KEY="$(cksum <"$PKI/ee/server/foo.ca.key")"
w create client --cn foo.ca --san=dns:foo.ca >/dev/null 2>&1 &&
  ok "client foo.ca (same CN, other profile)" || bad "client foo.ca"
# Each keeps its own pair: the artifacts are per profile.
[ "$(cksum <"$PKI/ee/server/foo.ca.key")" = "$FOO_KEY" ] &&
  [ -f "$PKI/ee/client/foo.ca.key" ] && [ ! -e "$PKI/ee/foo.ca.key" ] &&
  ok "the same CN under two profiles keeps a key each" ||
  bad "a profile overwrote the key of another"
# ...and per name: these two used to share one file.
w create client --cn "a b" --san=dns:ab1.example.ca >/dev/null 2>&1
w create client --cn "a-b" --san=dns:ab2.example.ca >/dev/null 2>&1
[ -f "$PKI/ee/client/a%20b.key" ] && [ -f "$PKI/ee/client/a-b.key" ] &&
  ok "'a b' and 'a-b' keep a key each" || bad "'a b' and 'a-b' share a file"
w create server --cn foo.ca >/dev/null 2>&1 &&
  bad "duplicate active server foo.ca accepted" ||
  ok "duplicate active server foo.ca rejected"
# A server CN is a DNS name: one spelling in the certificate and the index,
# whatever the request's.
w create server --cn Case.Example.CA >/dev/null 2>&1 &&
  ok "server CN with uppercase letters" || bad "server Case.Example.CA"
w get server --cn case.example.ca 2>/dev/null |
  openssl x509 -noout -subject 2>/dev/null | grep -q "CN=case.example.ca$" &&
  ok "the CN is issued in lowercase, as its dNSName" || bad "server CN case"
w create server --cn case.example.ca >/dev/null 2>&1
[ $? -eq 3 ] && ok "another spelling is the same name (exit 3)" ||
  bad "a second active certificate through another spelling"
w get server --cn CASE.EXAMPLE.CA >/dev/null 2>&1 &&
  ok "get finds it under any spelling" || bad "get by another spelling"
# One active certificate per name as RFC 5280 compares it, without case or
# insignificant spaces. The certificate keeps the CN as requested.
w create client --cn "Bob Smith" --san=dns:bob.example.ca >/dev/null 2>&1 &&
  ok "client 'Bob Smith'" || bad "client 'Bob Smith'"
w create client --cn "bob  smith" --san=dns:bob.example.ca >/dev/null 2>&1
[ $? -eq 3 ] && ok "another spelling of a free-form CN is the same subject (exit 3)" ||
  bad "a second active certificate through another spelling of a client CN"
w get client --cn "BOB SMITH" 2>/dev/null |
  openssl x509 -noout -subject 2>/dev/null | grep -q "CN=Bob Smith$" &&
  ok "get finds it under any spelling, with the CN as issued" ||
  bad "get client by another spelling"
w list --cn "bob smith" 2>/dev/null | grep -q "Bob Smith" &&
  ok "list --cn finds it under any spelling" || bad "list --cn by another spelling"
# A CN is at most 64 characters (RFC 5280 ub-common-name).
C64="$(printf '%064d' 0)"
w create client --cn "$C64" --san=dns:c64.example.ca >/dev/null 2>&1 &&
  ok "a 64-character CN is issued" || bad "64-character CN refused"
CNERR="$(w create client --cn "${C64}0" --san=dns:c65.example.ca 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$CNERR" | grep -q "64 characters" &&
  ok "a 65-character CN is refused with its reason" || bad "65-character CN: $CNERR"
LONGHOST="$(printf '%055d' 0).example.ca"
w create server --cn "$LONGHOST" >/dev/null 2>&1 &&
  bad "a host name over 64 characters issued as CN" ||
  ok "a host name over 64 characters is not a CN"
w create server --cn long.example.ca --san=dns:"$LONGHOST" >/dev/null 2>&1 &&
  w get server --cn long.example.ca 2>/dev/null |
  openssl x509 -noout -ext subjectAltName 2>/dev/null | grep -q "DNS:$LONGHOST" &&
  ok "the longer host name is issued as a SAN under a shorter CN" ||
  bad "long host name as a SAN"

# --- get disambiguation ---
w get server --cn foo.ca 2>/dev/null |
  openssl x509 -noout -ext extendedKeyUsage 2>/dev/null | grep -q "Server" &&
  ok "get server -> serverAuth" || bad "get server EKU"
w get client --cn foo.ca 2>/dev/null |
  openssl x509 -noout -ext extendedKeyUsage 2>/dev/null | grep -q "Client" &&
  ok "get client -> clientAuth" || bad "get client EKU"
w get ca --cn root-ca --encoding der 2>/dev/null |
  openssl x509 -inform DER -noout -subject 2>/dev/null | grep -q "ETS Root E1" &&
  ok "get ca der (root-ca alias)" || bad "get ca der"
(
  unset CA_STORE_PASSPHRASE
  w get ca --cn signing-ca >/dev/null 2>&1
) &&
  ok "get needs no passphrase" || bad "get required passphrase"

# --- get --chain ---
# The walk must reproduce what a caller would concatenate by hand, and stop
# below the root: relying parties already hold the anchor.
w get server --cn foo.ca --chain >"$WORK/chain.pem" 2>/dev/null
{
  w get server --cn foo.ca 2>/dev/null
  w get ca --cn signing-ca 2>/dev/null
} >"$WORK/chain-manual.pem"
cmp -s "$WORK/chain.pem" "$WORK/chain-manual.pem" &&
  ok "get --chain == leaf + signing CA" || bad "get --chain differs from manual concatenation"
[ "$(grep -c 'BEGIN CERTIFICATE' "$WORK/chain.pem")" = 2 ] &&
  ok "get --chain stops below the root" || bad "get --chain certificate count"
openssl verify -CAfile <(w get ca --cn root-ca 2>/dev/null) \
  -untrusted "$WORK/chain.pem" "$WORK/chain.pem" >/dev/null 2>&1 &&
  ok "get --chain verifies against the root" || bad "get --chain does not verify"
[ "$(w get ca --cn signing-ca --chain 2>/dev/null | grep -c 'BEGIN CERTIFICATE')" = 1 ] &&
  ok "get ca --chain omits the root" || bad "get ca --chain included the root"
[ "$(w get ca --cn root-ca --chain 2>/dev/null | grep -c 'BEGIN CERTIFICATE')" = 1 ] &&
  ok "get root --chain is the root alone" || bad "get root --chain count"
w get server --cn foo.ca --chain --encoding der >/dev/null 2>&1 &&
  bad "--chain accepted with der" || ok "--chain rejected with der"
w get crl --cn root-ca --chain >/dev/null 2>&1 &&
  bad "--chain accepted for crl" || ok "--chain rejected for crl"

# --- revoke ---
w revoke server --cn foo.ca --reason keyCompromise >/dev/null 2>&1 &&
  ok "revoke server foo.ca" || bad "revoke server foo.ca"
w get server --cn foo.ca >/dev/null 2>&1 &&
  bad "revoked server still active" || ok "revoked server no longer active"
w get client --cn foo.ca >/dev/null 2>&1 &&
  ok "client foo.ca still active after server revoke" || bad "client foo.ca lost"
w create server --cn foo.ca >/dev/null 2>&1 &&
  ok "re-issue server foo.ca after revoke" || bad "re-issue blocked"
openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -CAfile "$PKI/ca/ca-e1.pem" -noout >/dev/null 2>&1 &&
  ok "signing CRL is signed/valid" || bad "CRL verify failed"
[ "$(openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -noout -text 2>/dev/null |
  grep -c 'Serial Number')" -ge 1 ] &&
  ok "CRL lists a revoked serial" || bad "CRL has no entries"

# --- crl exports + CRL-only pointer extensions ---
w get crl --cn signing-ca 2>/dev/null | openssl crl -noout -issuer 2>/dev/null |
  grep -q "CA E1" && ok "get crl signing-ca" || bad "get crl signing-ca"
w get crl --cn root-ca 2>/dev/null | openssl crl -noout -issuer 2>/dev/null |
  grep -q "ETS Root E1" && ok "get crl root-ca" || bad "get crl root-ca"
# Revocation is CRL-only: no certificate advertises an OCSP URI; AIA keeps
# caIssuers and the CDP points at the issuer's CRL.
SIGN_TEXT="$(w get ca --cn signing-ca 2>/dev/null | openssl x509 -noout -text 2>/dev/null)"
printf '%s' "$SIGN_TEXT" | grep -q "OCSP - URI" &&
  bad "signing CA advertises OCSP" || ok "signing CA carries no OCSP pointer"
printf '%s' "$SIGN_TEXT" | grep -q "CA Issuers - URI:.*ets-root-e1.crt" &&
  ok "signing CA caIssuers points at the root" || bad "signing CA caIssuers"
printf '%s' "$SIGN_TEXT" | grep -q "ets-root-e1.crl" &&
  ok "signing CA CDP points at the root CRL" || bad "signing CA CDP"
EE_TEXT="$(w get server --cn foo.ca 2>/dev/null | openssl x509 -noout -text 2>/dev/null)"
printf '%s' "$EE_TEXT" | grep -q "OCSP - URI" &&
  bad "EE advertises OCSP" || ok "EE carries no OCSP pointer"
printf '%s' "$EE_TEXT" | grep -q "CA Issuers - URI:.*ca-e1.crt" &&
  ok "EE caIssuers points at the signing CA" || bad "EE caIssuers"
printf '%s' "$EE_TEXT" | grep -q "ca-e1.crl" &&
  ok "EE CDP points at the signing CRL" || bad "EE CDP"

# --- refresh crl: same entries, crlNumber+1, fresh nextUpdate ---
# crlnum emits "0x01"-style hex; bash arithmetic evaluates it natively.
crlnum() { openssl crl -inform DER -in "$1" -noout -crlnumber 2>/dev/null | cut -d= -f2; }
SN_BEFORE="$(crlnum "$PKI/ca/ca-e1.crl")"
RN_BEFORE="$(crlnum "$PKI/ca/ets-root-e1.crl")"
NU_BEFORE="$(openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -noout -nextupdate | cut -d= -f2)"
w refresh crl >/dev/null 2>&1 && ok "refresh crl" || bad "refresh crl"
[ "$(($(crlnum "$PKI/ca/ca-e1.crl")))" -gt "$((SN_BEFORE))" ] &&
  ok "signing crlNumber incremented" || bad "signing crlNumber"
[ "$(($(crlnum "$PKI/ca/ets-root-e1.crl")))" -gt "$((RN_BEFORE))" ] &&
  ok "root crlNumber incremented" || bad "root crlNumber"
[ "$(openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -noout -text 2>/dev/null |
  grep -c 'Serial Number')" -ge 1 ] &&
  ok "revoked entries survive the refresh" || bad "refresh lost CRL entries"
openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -CAfile "$PKI/ca/ca-e1.pem" -noout >/dev/null 2>&1 &&
  ok "refreshed signing CRL verifies" || bad "refreshed signing CRL invalid"
openssl crl -inform DER -in "$PKI/ca/ets-root-e1.crl" -CAfile "$PKI/ca/ets-root-e1.pem" -noout >/dev/null 2>&1 &&
  ok "refreshed root CRL verifies" || bad "refreshed root CRL invalid"
NU_AFTER="$(openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -noout -nextupdate | cut -d= -f2)"
[ "$(epoch "$NU_AFTER")" -ge "$(epoch "$NU_BEFORE")" ] &&
  ok "nextUpdate refreshed" || bad "nextUpdate went backwards"
"$BIN" --config "$CFG" --store "$WORK/pki-none" refresh crl >/dev/null 2>&1 &&
  bad "refresh before init accepted" || ok "refresh before init rejected"
(unset CA_STORE_PASSPHRASE && w refresh crl >/dev/null 2>&1) &&
  bad "refresh without secret accepted" || ok "refresh without secret rejected"

# --- refresh crl scopes: signing and root run on separate cadences ---
SN_SCOPED="$(crlnum "$PKI/ca/ca-e1.crl")"
RN_SCOPED="$(crlnum "$PKI/ca/ets-root-e1.crl")"
w refresh crl signing >/dev/null 2>&1 &&
  ok "refresh crl signing" || bad "refresh crl signing"
[ "$(($(crlnum "$PKI/ca/ca-e1.crl")))" -gt "$((SN_SCOPED))" ] &&
  [ "$(($(crlnum "$PKI/ca/ets-root-e1.crl")))" -eq "$((RN_SCOPED))" ] &&
  ok "signing scope leaves the root CRL untouched" ||
  bad "signing scope touched the root CRL"
w refresh crl root >/dev/null 2>&1 &&
  ok "refresh crl root" || bad "refresh crl root"
[ "$(($(crlnum "$PKI/ca/ets-root-e1.crl")))" -gt "$((RN_SCOPED))" ] &&
  [ "$(($(crlnum "$PKI/ca/ca-e1.crl")))" -gt "$((SN_SCOPED))" ] &&
  ok "root scope leaves the signing CRL untouched" ||
  bad "root scope touched the signing CRL"
# 183-day root horizon vs 7-day signing horizon (no clamping: both CAs
# have years of life left in this config).
RNU="$(openssl crl -inform DER -in "$PKI/ca/ets-root-e1.crl" -noout -nextupdate | cut -d= -f2)"
SNU="$(openssl crl -inform DER -in "$PKI/ca/ca-e1.crl" -noout -nextupdate | cut -d= -f2)"
NOW="$(date +%s)"
[ "$(epoch "$RNU")" -gt "$((NOW + 180 * 86400))" ] &&
  ok "root CRL carries the 6-month horizon" || bad "root CRL horizon"
[ "$(epoch "$SNU")" -lt "$((NOW + 8 * 86400))" ] &&
  ok "signing CRL keeps the 7-day horizon" || bad "signing CRL horizon"
w refresh crl bogus >/dev/null 2>&1 &&
  bad "bogus refresh scope accepted" || ok "bogus refresh scope rejected"

# --- CRL pruning (RFC 5280 3.3: an entry leaves the CRL only after one
# scheduled CRL issued beyond the certificate's validity carried it) ---
if command -v sqlite3 >/dev/null 2>&1; then
  w create server --cn p1.ca >/dev/null 2>&1
  w create server --cn p2.ca >/dev/null 2>&1
  w revoke server --cn p1.ca --reason superseded >/dev/null 2>&1
  w revoke server --cn p2.ca --reason superseded >/dev/null 2>&1
  DB="$PKI/ca-store.db"
  CRLF="$PKI/ca/ca-e1.crl"
  s2=$(sqlite3 "$DB" "SELECT serial FROM cert_index WHERE cn='p2.ca'")
  entries() {
    openssl crl -inform DER -in "$CRLF" -noout -text 2>/dev/null |
      grep -c 'Serial Number'
  }
  N0=$(entries)
  # p1 "expired" long before the current CRL's thisUpdate: that CRL was its
  # one post-expiry appearance, so the next refresh drops it; p2 stays.
  sqlite3 "$DB" "UPDATE cert_index SET not_after=1 WHERE cn='p1.ca'"
  w refresh crl signing >/dev/null 2>&1
  [ "$(entries)" -eq "$((N0 - 1))" ] &&
    ok "refresh prunes an entry expired before the previous CRL" ||
    bad "pruning missed ($(entries) entries, expected $((N0 - 1)))"
  openssl crl -inform DER -in "$CRLF" -noout -text 2>/dev/null |
    grep -qi "$s2" &&
    ok "unexpired entry survives pruning" || bad "unexpired entry lost"
  # Boundary: expiry exactly at the previous CRL's thisUpdate is kept (the
  # final CRL must be issued strictly beyond the validity period); the next
  # refresh, issued after the expiry, is the final appearance - the one
  # after that drops the entry.
  lu=$(openssl crl -inform DER -in "$CRLF" -noout -lastupdate | cut -d= -f2)
  sqlite3 "$DB" "UPDATE cert_index SET not_after=$(epoch "$lu") \
    WHERE cn='p2.ca'"
  sleep 2 # let the next thisUpdate move strictly past not_after
  w refresh crl signing >/dev/null 2>&1
  openssl crl -inform DER -in "$CRLF" -noout -text 2>/dev/null |
    grep -qi "$s2" &&
    ok "expiry at prev thisUpdate keeps the entry one more CRL" ||
    bad "boundary entry dropped early"
  w refresh crl signing >/dev/null 2>&1
  openssl crl -inform DER -in "$CRLF" -noout -text 2>/dev/null |
    grep -qi "$s2" &&
    bad "post-expiry entry never dropped" ||
    ok "entry dropped on the CRL after its final appearance"
else
  echo "  skip: CRL pruning (sqlite3 CLI not installed)"
fi

# --- config validation ---
sed 's/ecdsa-p384/ecdsa-p999/' "$CFG" >"$WORK/bad.toml"
"$BIN" --config "$WORK/bad.toml" --store "$WORK/pki2" init >/dev/null 2>&1 &&
  bad "invalid config accepted" || ok "invalid config rejected"
# only identifiers of the vocabulary: a curve name is not one
sed 's/key_algorithm = "ecdsa-p256"/key_algorithm = "prime256v1"/' "$CFG" >"$WORK/alias.toml"
"$BIN" --config "$WORK/alias.toml" --store "$WORK/pki2" init >/dev/null 2>&1 &&
  bad "prime256v1 alias accepted" || ok "prime256v1 alias rejected"
# unknown keys: fatal where the file is materialized, a warning elsewhere
awk '{ print } /^\[ca\.tls\]/ { print "unknown = true" }' "$CFG" >"$WORK/unknown.toml"
ERR="$("$BIN" --config "$WORK/unknown.toml" --store "$WORK/pki2" init 2>&1)" &&
  bad "init accepted an unknown key" || ok "init rejects an unknown key"
printf '%s' "$ERR" | grep -q '\[ca.tls\] unknown: unknown key' &&
  ok "init names the unknown key" || bad "init unknown key message"
ERR="$("$BIN" --config "$WORK/unknown.toml" --store "$PKI" create server \
  --cn unknown.ca 2>&1 >/dev/null)" &&
  ok "create runs despite an unknown key" || bad "create blocked by an unknown key"
printf '%s' "$ERR" | grep -q '\[ca.tls\] unknown: unknown key (ignored)' &&
  ok "create warns about an unknown key on stderr" || bad "create unknown key silent"
# After init the store is the source of truth: an invalid or missing file
# stops only the commands that materialize it.
ERR="$("$BIN" --config "$WORK/bad.toml" --store "$PKI" create server \
  --cn bad.ca 2>&1 >/dev/null)" &&
  ok "create runs off the snapshot despite an invalid file" ||
  bad "create blocked by an invalid file"
printf '%s' "$ERR" | grep -q 'key_algorithm.*(ignored)' &&
  ok "create warns about an invalid file" || bad "create invalid file silent"
ERR="$("$BIN" --config "$WORK/bad.toml" --store "$PKI" get ca --cn root-ca 2>&1 >/dev/null)" &&
  ok "get runs despite an invalid file" || bad "get blocked by an invalid file"
printf '%s' "$ERR" | grep -q 'key_algorithm.*(ignored)' &&
  ok "get warns about an invalid file" || bad "get invalid file silent: $ERR"
"$BIN" --config "$WORK/nosuch.toml" --store "$PKI" list --cn root-ca \
  >/dev/null 2>&1 && ok "list runs without a config file" ||
  bad "list blocked by a missing file"
"$BIN" --config "$WORK/nosuch.toml" --store "$PKI" add signing-ca \
  --purpose tls >/dev/null 2>&1 &&
  bad "add accepted a missing file" || ok "add refuses a missing file"

# --- simple_dn: a per-CA preference the profile can veto ---
# The default is the organizational DN, because that is the shape a
# directoryName name constraint can contain; a CA whose profiles all
# tolerate a bare CN may opt out for the leaves it issues.
SCFG="$WORK/simple.toml"
SPKI="$WORK/pki-simple"
sed 's/^valid_days = 397$/&\nsimple_dn = true/' "$CFG" >"$SCFG"
s() { "$BIN" --config "$SCFG" --store "$SPKI" "$@"; }
s init >/dev/null 2>&1 && ok "simple_dn accepted on a TLS-only CA" ||
  bad "simple_dn rejected on a TLS-only CA"
s create server --cn simple.ca >/dev/null 2>&1
openssl x509 -in "$SPKI/ee/server/simple.ca.crt" -noout -subject -nameopt oneline 2>/dev/null |
  grep -q "^subject=CN = simple.ca$" &&
  ok "simple_dn leaf carries the bare CN" || bad "simple_dn leaf DN"
# It governs what the CA issues, never the CA's own certificate: a yca CA
# may itself have to sit inside someone else's directoryName subtree.
openssl x509 -in "$SPKI/ca/ca-e1.pem" -noout -subject -nameopt oneline 2>/dev/null |
  grep -q "^subject=C = CA, O = Example, CN = CA E1$" &&
  ok "simple_dn leaves the CA's own DN organizational" || bad "simple_dn reached the CA DN"
# Applied like every other policy field: the store agrees with the file.
OUT="$(s config diff 2>&1)" && [ -z "$OUT" ] &&
  ok "simple_dn applied as the file says" || bad "simple_dn not applied: '$OUT'"
# The profile sets a floor the knob may not go under: an S/MIME subject is
# organizational by definition, so the CA carrying it refuses the knob
# rather than storing one it would not honor.
sed 's/^profiles = .*/profiles = ["server", "client", "email"]/' "$SCFG" \
  >"$WORK/simple-email.toml"
ERR="$("$BIN" --config "$WORK/simple-email.toml" --store "$WORK/pki-se" init 2>&1)"
printf '%s' "$ERR" | grep -q "simple_dn: the 'email' profile" &&
  ok "simple_dn refused by a profile that needs an organizational subject" ||
  bad "simple_dn accepted beside the email profile"
sed 's/^simple_dn = true$/simple_dn = "yes"/' "$SCFG" >"$WORK/simple-str.toml"
"$BIN" --config "$WORK/simple-str.toml" --store "$WORK/pki-ss" init >/dev/null 2>&1 &&
  bad "non-boolean simple_dn accepted" || ok "non-boolean simple_dn rejected"

# --- unicode: names are DN-only (free-form), slugs/URL fields strict ASCII ---
sed -e 's/org_name = "Example"/org_name = "Компания 株"/' \
  -e 's/cn = "ETS Root E1"/cn = "ETS 株 Root E1"/' \
  "$CFG" >"$WORK/uni.toml"
"$BIN" --config "$WORK/uni.toml" --store "$WORK/pki_uni" init >/dev/null 2>&1 &&
  ok "unicode org+root names accepted (DN UTF8String)" || bad "unicode names rejected"
openssl x509 -in "$WORK/pki_uni/ca/ets-root-e1.pem" -noout -subject -nameopt utf8 2>/dev/null |
  grep -q "Компания" && ok "unicode O= present in DN" || bad "unicode O= missing"
openssl x509 -in "$WORK/pki_uni/ca/ets-root-e1.pem" -noout -subject -nameopt utf8 2>/dev/null |
  grep -q "ETS 株 Root E1" && ok "unicode CN= present, file named by slug" ||
  bad "unicode CN missing"
# get crl resolves the FILE by the configured slug, never by slugifying
# the CN - here they differ (the unicode CN cannot even name a file).
"$BIN" --config "$WORK/uni.toml" --store "$WORK/pki_uni" get crl --cn root-ca 2>/dev/null |
  openssl crl -noout -issuer -nameopt utf8 2>/dev/null |
  grep -q "ETS 株 Root E1" &&
  ok "get crl file named by slug (CN and slug decoupled)" ||
  bad "get crl resolved by slugified CN"
sed 's/slug_prefix = "ets-root-e"/slug_prefix = "ets-株"/' "$CFG" \
  >"$WORK/uni_slug.toml"
"$BIN" --config "$WORK/uni_slug.toml" --store "$WORK/pki_uni2" init >/dev/null 2>&1 &&
  bad "unicode slug prefix accepted" || ok "unicode slug prefix rejected (feeds URLs)"
w create server --cn "srv★.ca" >/dev/null 2>&1 &&
  bad "unicode server CN accepted" || ok "unicode server CN rejected (DNS SAN)"
w create client --cn "Иван Петров" --san=email:ivan@example.ca >/dev/null 2>&1 &&
  ok "unicode client CN accepted (DN-only)" || bad "unicode client CN rejected"

# --- CertificatePolicies: [ca.tls] policies, verbatim ---
w create server --cn pol.example.ca >/dev/null 2>&1
POL_CA="$(openssl x509 -in "$PKI/ca/ca-e1.pem" -noout -ext certificatePolicies 2>/dev/null)"
printf '%s' "$POL_CA" | grep -q "1.3.6.1.4.1.32473.1.1" &&
  printf '%s' "$POL_CA" | grep -q "1.3.6.1.4.1.32473.1.2" &&
  ok "issuing CA carries the union of its profiles' policies" ||
  bad "issuing CA policies"
POL_EE="$(openssl x509 -in "$PKI/ee/server/pol.example.ca.crt" -noout -ext certificatePolicies 2>/dev/null)"
printf '%s' "$POL_EE" | grep -q "1.3.6.1.4.1.32473.1.1" &&
  ! printf '%s' "$POL_EE" | grep -q "1.3.6.1.4.1.32473.1.2" &&
  ok "server leaf carries only the server policy" || bad "server leaf policies"
w get ca --cn root-ca >"$WORK/w-root.pem" 2>/dev/null
w get server --cn pol.example.ca --chain >"$WORK/pol-chain.pem" 2>/dev/null
openssl verify -policy_check -explicit_policy -policy 1.3.6.1.4.1.32473.1.1 \
  -CAfile "$WORK/w-root.pem" -untrusted "$WORK/pol-chain.pem" \
  "$PKI/ee/server/pol.example.ca.crt" >/dev/null 2>&1 &&
  ok "server chain valid under explicit policy .1.1" ||
  bad "server chain fails policy processing"
sed 's/server = \["1.3.6.1.4.1.32473.1.1"\]/server = ["1.2.3.4"]/' "$CFG" >"$WORK/pol-drift.toml"
"$BIN" --config "$WORK/pol-drift.toml" --store "$PKI" config diff 2>/dev/null |
  grep -q 'policies: client=1.3.6.1.4.1.32473.1.2;server=1.3.6.1.4.1.32473.1.1 -> client=1.3.6.1.4.1.32473.1.2;server=1.2.3.4$' &&
  ok "the store holds the policies it was created with" ||
  bad "policies not in the applied policy"
"$BIN" --config "$WORK/pol-drift.toml" --store "$PKI" create server \
  --cn poldrift.example.ca >/dev/null 2>&1
openssl x509 -in "$PKI/ee/server/poldrift.example.ca.crt" -noout -ext certificatePolicies 2>/dev/null |
  grep -q "1.3.6.1.4.1.32473.1.1" && ok "policies locked (edit warned and ignored)" ||
  bad "policies edit reached a certificate"
sed 's/client = \[/email = [/' "$CFG" >"$WORK/pol-bad.toml"
ERR="$("$BIN" --config "$WORK/pol-bad.toml" --store "$WORK/pki-pol-bad" init 2>&1)"
printf '%s' "$ERR" | grep -q "policies.email: not a profile this CA lists" &&
  ok "policies for a profile the CA does not list rejected" ||
  bad "policies for an unlisted profile accepted"

# --- the store is what issuance runs on ---
# a file ahead of the store -> reported, not applied (cert uses DB repository_host)
sed 's/pki.example.ca/pki.drift.ca/' "$CFG" >"$WORK/ro.toml"
ERR="$("$BIN" --config "$WORK/ro.toml" --store "$PKI" create server --cn ro.ca \
  2>&1 >/dev/null)"
printf '%s' "$ERR" | grep -q "differs from the store; see 'yca config diff'" &&
  ok "pending change reported on stderr" || bad "pending change silent: $ERR"
grep -q "differs from the store" "$LOG" &&
  ok "pending change reported in the log" || bad "pending change not logged"
w get server --cn ro.ca 2>/dev/null | openssl x509 -noout -text 2>/dev/null |
  grep -q "pki.example.ca/ca-e1.crt" &&
  ok "readonly drift ignored (DB value used)" || bad "readonly drift applied"
# The EE valid_days changed in the file: reported, and an issuance does not
# apply it (it stays pending just below)
sed 's/^valid_days = 397/valid_days = 90/' "$CFG" >"$WORK/tune.toml"
"$BIN" --config "$WORK/tune.toml" --store "$PKI" create server --cn tuned.ca \
  >/dev/null 2>&1

# --- config diff: the file against the store ---
OUT="$(w config diff 2>&1)" && [ -z "$OUT" ] &&
  ok "config diff: silent and 0 when nothing differs" ||
  bad "config diff after init: '$OUT'"
OUT="$("$BIN" --config "$WORK/tune.toml" --store "$PKI" config diff 2>/dev/null)"
[ $? -eq 5 ] && ok "config diff: 5 with a pending change" ||
  bad "config diff exit status with a pending change"
printf '%s' "$OUT" | grep -q '^  \[ca.tls.ee\] valid_days: 397 -> 90$' &&
  ok "config diff lists the pending change" || bad "config diff listing: '$OUT'"
sed 's/^valid_days = 8192/valid_days = 9000/' "$CFG" >"$WORK/rootfact.toml"
OUT="$("$BIN" --config "$WORK/rootfact.toml" --store "$PKI" config diff 2>/dev/null)"
[ $? -eq 5 ] &&
  printf '%s' "$OUT" | grep -q '\[root\] valid_days: 9000 in yca.toml, 8192 in the root certificate' &&
  ok "config diff: a [root] field must repeat the certificate" ||
  bad "config diff on a [root] edit: '$OUT'"
sed 's/^valid_days = 8112/valid_days = 4000/' "$CFG" >"$WORK/nextgen.toml"
OUT="$("$BIN" --config "$WORK/nextgen.toml" --store "$PKI" config diff 2>/dev/null)" &&
  printf '%s' "$OUT" | grep -q '\[ca.tls\] valid_days: 8112 -> 4000' &&
  ok "config diff: next-generation parameters are listed, status 0" ||
  bad "config diff on a next-generation edit: '$OUT'"
"$BIN" --config "$WORK/bad.toml" --store "$PKI" config diff >/dev/null 2>&1
[ $? -eq 1 ] && ok "config diff: 1 on an invalid file" ||
  bad "config diff exit status on an invalid file"
"$BIN" --config "$WORK/bad.toml" --store "$PKI" refresh crl >/dev/null 2>&1 &&
  ok "refresh crl runs despite an invalid file" ||
  bad "refresh crl blocked by an invalid file"

# --- config apply: the pending policy becomes the applied one ---
OUT="$("$BIN" --config "$WORK/tune.toml" --store "$PKI" config apply 2>/dev/null)" &&
  [ "$OUT" = "[ca.tls.ee] valid_days: 397 -> 90" ] &&
  ok "config apply prints what it applied" || bad "config apply: '$OUT'"
"$BIN" --config "$WORK/tune.toml" --store "$PKI" config diff >/dev/null 2>&1 &&
  ok "config diff: 0 after config apply" || bad "still pending after apply"
"$BIN" --config "$WORK/tune.toml" --store "$PKI" create server \
  --cn applied.example.ca >/dev/null 2>&1
AP_NB="$(epoch "$(openssl x509 -in "$PKI/ee/server/applied.example.ca.crt" -noout -startdate | cut -d= -f2)")"
AP_NA="$(epoch "$(openssl x509 -in "$PKI/ee/server/applied.example.ca.crt" -noout -enddate | cut -d= -f2)")"
[ "$((AP_NA - AP_NB))" -eq "$((90 * 86400))" ] &&
  ok "issuance runs on the applied lifetime" || bad "applied lifetime not used"
# A field fixed in the store stops the whole apply, pending policy included.
sed 's/^valid_days = 8192/valid_days = 9000/' "$CFG" >"$WORK/rootfact.toml"
ERR="$("$BIN" --config "$WORK/rootfact.toml" --store "$PKI" config apply 2>&1 >/dev/null)" &&
  bad "config apply accepted a contradicted [root] field" ||
  ok "config apply refuses a contradicted [root] field"
printf '%s' "$ERR" | grep -q "nothing applied" &&
  "$BIN" --config "$WORK/tune.toml" --store "$PKI" config diff >/dev/null 2>&1 &&
  ok "a refused apply leaves the store as it was" || bad "refused apply: '$ERR'"
# Back to the suite's own file, the longer lifetime marked in the history.
OUT="$(w config apply 2>/dev/null)" &&
  [ "$OUT" = "[ca.tls.ee] valid_days: 90 -> 397 (widens)" ] &&
  ok "config apply restores the suite's policy" || bad "apply back: '$OUT'"
if command -v sqlite3 >/dev/null 2>&1; then
  [ "$(sqlite3 "$PKI/ca-store.db" \
    "SELECT section||' '||key||' '||old||' '||new FROM config_history ORDER BY rowid" |
    tr '\n' ';')" = "ca.tls.ee valid_days 397 90;ca.tls.ee valid_days 90 397 (widens);" ] &&
    ok "config_history records each applied change" || bad "config_history rows"
else
  echo "  skip: config_history (sqlite3 CLI not installed)"
fi

# A profile given to a CA after its ceremony: blocked until a generation
# carries its EKU and policy, then applied and issued.
ECFG="$WORK/eku.toml"
EKU="$WORK/pki_eku"
sed 's/profiles = \["server", "client"\]/profiles = ["server"]/; s/, client = \[[^]]*\]//' \
  "$CFG" >"$ECFG"
e1() { "$BIN" --config "$ECFG" --store "$EKU" "$@"; }
e2() { "$BIN" --config "$CFG" --store "$EKU" "$@"; }
e1 init >/dev/null 2>&1 && ok "profile suite: init with server only" ||
  bad "profile suite: init"
OUT="$(e2 config diff 2>/dev/null)"
printf '%s' "$OUT" | grep -q 'carries no extended key usage for the client profile' &&
  printf '%s' "$OUT" | grep -q 'does not assert the client policy 1.3.6.1.4.1.32473.1.2' &&
  ok "config diff names what the CA certificate cannot back" ||
  bad "blocked profile not reported: '$OUT'"
e2 config apply >/dev/null 2>&1 &&
  bad "config apply accepted a profile without its EKU" ||
  ok "config apply refuses a profile without its EKU"
e2 create client --cn eku.example.ca --san dns:eku.example.ca >/dev/null 2>&1 &&
  bad "client issued before the profile was applied" ||
  ok "no client issuance before the profile is applied"
e2 renew signing-ca --new-cn "CA E2" >/dev/null 2>&1 &&
  e2 config apply >/dev/null 2>&1 &&
  ok "after a renewal the profile applies" || bad "profile not applied after renew"
e2 create client --cn eku.example.ca --san dns:eku.example.ca >/dev/null 2>&1 &&
  ok "client issued under the new generation" || bad "client issuance after apply"

# --- list (filter-based on cert_index) ---
w create server --cn l1.ca >/dev/null 2>&1
w create server --cn l2.ca >/dev/null 2>&1
w revoke server --cn l2.ca --reason superseded >/dev/null 2>&1
w list --last 2>/dev/null | grep -E "l1.ca" | grep -q active &&
  ok "list --last shows a recent active issue" || bad "list --last active"
w list --revoked 2>/dev/null | grep -E "l2.ca" | grep -q revoked &&
  ok "list --revoked shows revoked" || bad "list --revoked"
w list --cn root-ca 2>/dev/null | grep -q "ETS Root E1" &&
  ok "list --cn root-ca resolves the CA" || bad "list --cn root-ca"
w list --last --tsv 2>/dev/null | head -1 | grep -q "$(printf 'CN\tKIND\tSERIAL')" &&
  ok "list --tsv tab-separated" || bad "list tsv"
n=$(w list --last --limit 1 --tsv 2>/dev/null | tail -n +2 | wc -l)
[ "$n" -eq 1 ] && ok "list --limit caps the rows" || bad "list --limit rows=$n"
w list --last --limit 1 --tsv 2>&1 >/dev/null | grep -q "truncated" &&
  ok "list --limit truncation notice on stderr" || bad "list truncation notice"
n=$(w list --last --limit 0 --tsv 2>/dev/null | tail -n +2 | wc -l)
[ "$n" -ge 2 ] && ok "list --limit 0 lifts the cap" || bad "list --limit 0 rows=$n"
w list --last --limit -1 >/dev/null 2>&1 && bad "list --limit -1 accepted" ||
  ok "list --limit rejects negatives"
w list 2>/dev/null && bad "list with no filter accepted" ||
  ok "list requires exactly one filter"
# The window cap is the longest life any profile allows (email, 825 days):
# --expiring must cover a full EE lifetime, so the issuing CA is visible
# before issuance starts refusing.
w list --expiring 825 >/dev/null 2>&1 &&
  ok "list --expiring 825 accepted" || bad "list --expiring 825"
w list --expiring 826 >/dev/null 2>&1 &&
  bad "list --expiring 826 accepted" || ok "list --expiring 826 rejected"

# --- corrupt CRL fails gracefully (logged error + exit 1, no abort) ---
cp "$PKI/ca/ca-e1.crl" "$WORK/crl.bak"
chmod u+w "$PKI/ca/ca-e1.crl" # artifacts are 0400; make writable to corrupt
echo garbage >"$PKI/ca/ca-e1.crl"
w revoke server --cn l1.ca --reason superseded >/dev/null 2>&1
rc=$?
[ "$rc" -eq 1 ] && ok "corrupt CRL rejected gracefully" || bad "corrupt CRL exit code $rc"
cp "$WORK/crl.bak" "$PKI/ca/ca-e1.crl"
w revoke server --cn l1.ca --reason superseded >/dev/null 2>&1 &&
  ok "revoke works after CRL restore" || bad "revoke after restore"

# --- 1. the locked policy applies to a new cert (the DB value, not the file) ---
sed 's/^valid_days = 397/valid_days = 90/' "$CFG" >"$WORK/ee90.toml"
"$BIN" --config "$WORK/ee90.toml" --store "$PKI" create server --cn ee90.ca \
  >/dev/null 2>&1
NB=$(w get server --cn ee90.ca 2>/dev/null |
  openssl x509 -noout -startdate 2>/dev/null | cut -d= -f2)
NA=$(w get server --cn ee90.ca 2>/dev/null |
  openssl x509 -noout -enddate 2>/dev/null | cut -d= -f2)
DAYS=$((($(epoch "$NA") - $(epoch "$NB")) / 86400))
[ "$DAYS" -ge 396 ] && [ "$DAYS" -le 398 ] &&
  ok "locked policy applied to new cert ($DAYS days)" ||
  bad "ee validity not from DB ($DAYS)"

# --- 2. no command but config apply moves a field into the store ---
sed 's/^valid_days = 397/valid_days = 120/' "$CFG" >"$WORK/e120.toml"
"$BIN" --config "$WORK/e120.toml" --store "$PKI" create server --cn lock120.ca \
  >/dev/null 2>&1
"$BIN" --config "$WORK/e120.toml" --store "$PKI" config diff 2>/dev/null |
  grep -q '\[ca.tls.ee\] valid_days: 397 -> 120$' &&
  ok "create did not apply the file" || bad "create applied a field"
sed 's/^valid_days = 397/valid_days = 398/' "$CFG" >"$WORK/e398.toml"
"$BIN" --config "$WORK/e398.toml" --store "$PKI" config diff 2>/dev/null |
  grep -q '\[ca.tls.ee\] valid_days: 397 -> 398 (widens)$' &&
  ok "a longer lifetime is marked as widening" || bad "widening not marked"

# --- --valid override: [5m, the EE valid_days], the policy is the ceiling ---
# The store applies $CFG's 397, so the ceiling here is
# 397 days.
w create server --cn v1h.ca --valid 1h >/dev/null 2>&1 &&
  ok "create --valid 1h" || bad "create --valid 1h"
NB=$(w get server --cn v1h.ca 2>/dev/null |
  openssl x509 -noout -startdate 2>/dev/null | cut -d= -f2)
NA=$(w get server --cn v1h.ca 2>/dev/null |
  openssl x509 -noout -enddate 2>/dev/null | cut -d= -f2)
SPAN=$(($(epoch "$NA") - $(epoch "$NB")))
[ "$SPAN" -eq 3600 ] && ok "--valid 1h applied (3600s)" || bad "--valid span ${SPAN}s"
w create server --cn v2d.ca --valid 2d >/dev/null 2>&1 &&
  ok "create --valid 2d (day-scale)" || bad "create --valid 2d"
DNB=$(w get server --cn v2d.ca 2>/dev/null |
  openssl x509 -noout -startdate 2>/dev/null | cut -d= -f2)
DNA=$(w get server --cn v2d.ca 2>/dev/null |
  openssl x509 -noout -enddate 2>/dev/null | cut -d= -f2)
[ "$(($(epoch "$DNA") - $(epoch "$DNB")))" -eq 172800 ] &&
  ok "--valid 2d applied (172800s)" || bad "--valid 2d span"
w create server --cn vlong.ca --valid 398d >/dev/null 2>&1 &&
  bad "--valid above the EE valid_days accepted" ||
  ok "--valid above the EE valid_days rejected"
w create server --cn vfast.ca --valid 4m >/dev/null 2>&1 &&
  bad "--valid < 5m accepted" || ok "--valid < 5m rejected"
w create server --cn vbad.ca --valid 90x >/dev/null 2>&1 &&
  bad "malformed --valid accepted" || ok "malformed --valid rejected"
w create ocsp --cn x >/dev/null 2>&1 &&
  bad "create ocsp accepted" || ok "create ocsp rejected (target removed)"

# --- 4. create ca / revoke ca rejected ---
w create ca --cn x >/dev/null 2>&1 && bad "create ca accepted" || ok "create ca rejected"
w revoke ca --cn x >/dev/null 2>&1 && bad "revoke ca accepted" || ok "revoke ca rejected"

# --- 5. invalid --san / --reason ---
w create server --cn bad1.ca --san=notype >/dev/null 2>&1 &&
  bad "--san without type accepted" || ok "--san without type rejected"
w create server --cn bad2.ca --san=foo:bar >/dev/null 2>&1 &&
  bad "unknown --san type accepted" || ok "unknown --san type rejected"
w revoke server --cn whatever.ca --reason bogus >/dev/null 2>&1 &&
  bad "invalid --reason accepted" || ok "invalid --reason rejected"

# --- CSR signing: enroll / get nonce / sign ---
w enroll --id user@example.ca >/dev/null 2>&1 && ok "enroll id" || bad "enroll id"
w enroll --id user@example.ca >/dev/null 2>&1 &&
  bad "re-enroll accepted" || ok "re-enroll rejected"
NONCE="$(w get nonce --id user@example.ca 2>/dev/null)"
printf '%s' "$NONCE" | grep -Eq '^[0-9a-f]{64}$' &&
  ok "nonce is 64 lowercase hex chars" || bad "nonce format: '$NONCE'"
[ "$(w get nonce --id user@example.ca 2>/dev/null)" = "$NONCE" ] &&
  ok "get nonce idempotent within validity" || bad "nonce rotated too early"
(
  unset CA_STORE_PASSPHRASE
  w get nonce --id user@example.ca >/dev/null 2>&1
) &&
  ok "get nonce needs no passphrase" || bad "get nonce required passphrase"
w get nonce --id ghost@example.ca >/dev/null 2>&1 &&
  bad "nonce for unenrolled id" || ok "unenrolled id rejected"

# Hostile CSR: the CA must take only pubkey/CN/supported SANs and dictate the
# rest (openssl-generated: real cross-implementation interop).
openssl ecparam -genkey -name prime256v1 -noout -out "$WORK/ee.key" 2>/dev/null
openssl req -new -key "$WORK/ee.key" -out "$WORK/evil.csr" \
  -subj "/C=US/O=Evil Corp/OU=Ops/CN=csr.example.ca" \
  -addext "basicConstraints=critical,CA:TRUE" \
  -addext "keyUsage=critical,keyCertSign,cRLSign" \
  -addext "extendedKeyUsage=codeSigning" \
  -addext "subjectAltName=DNS:alt.example.ca,URI:https://evil.example" \
  2>/dev/null
CN="$(w sign server --id user@example.ca --nonce "$NONCE" --csr "$WORK/evil.csr" 2>/dev/null)"
[ "$CN" = "csr.example.ca" ] && ok "sign prints the CN on stdout" || bad "sign stdout: '$CN'"
w get server --cn csr.example.ca 2>/dev/null >"$WORK/csr-signed.pem" ||
  bad "get for CSR-signed cert"
# The CA builds the subject from its own configuration: the requested O
# and OU are gone, and the C is the CA's, not the one asked for.
openssl x509 -in "$WORK/csr-signed.pem" -noout -subject -nameopt oneline 2>/dev/null |
  grep -q "^subject=C = CA, O = Example, CN = csr.example.ca$" &&
  ok "subject DN rebuilt by the CA, requested attributes dropped" ||
  bad "CSR subject attributes kept"
openssl x509 -in "$WORK/csr-signed.pem" -noout -ext basicConstraints 2>/dev/null |
  grep -q "CA:FALSE" && ok "CSR CA:TRUE overridden to CA:FALSE" || bad "basicConstraints honored from CSR"
openssl x509 -in "$WORK/csr-signed.pem" -noout -ext keyUsage 2>/dev/null |
  grep -q "Certificate Sign" && bad "keyCertSign honored from CSR" || ok "keyUsage dictated (digitalSignature)"
openssl x509 -in "$WORK/csr-signed.pem" -noout -ext extendedKeyUsage 2>/dev/null |
  grep -q "Code Signing" && bad "codeSigning EKU honored from CSR" || ok "EKU dictated by profile"
SAN="$(openssl x509 -in "$WORK/csr-signed.pem" -noout -ext subjectAltName 2>/dev/null)"
printf '%s' "$SAN" | grep -q "DNS:csr.example.ca" &&
  ok "DNS:CN forced into SAN" || bad "DNS:CN missing from SAN"
printf '%s' "$SAN" | grep -q "DNS:alt.example.ca" &&
  ok "supported CSR SAN kept" || bad "dns SAN dropped"
# URI SANs are honored: the CA still dictates everything
# else, but a well-formed URI from the CSR survives.
printf '%s' "$SAN" | grep -q "URI:https://evil.example" &&
  ok "URI SAN kept from CSR" || bad "URI SAN dropped"
openssl verify -CAfile "$PKI/ca/ets-root-e1.pem" \
  -untrusted "$PKI/ca/ca-e1.pem" "$WORK/csr-signed.pem" >/dev/null 2>&1 &&
  ok "CSR-signed chain verifies to root" || bad "CSR-signed chain verify failed"
[ ! -e "$PKI/ee/server/csr.example.ca.crt" ] && [ ! -e "$PKI/ee/server/csr.example.ca.key" ] &&
  ok "sign leaves no ee/ artifacts (no private key at the CA)" || bad "sign wrote under ee/"

# nonce lifecycle: consumed on success, rotated on demand, single-use
w sign server --id user@example.ca --nonce "$NONCE" --csr "$WORK/evil.csr" >/dev/null 2>&1 &&
  bad "consumed nonce accepted" || ok "consumed nonce rejected"
NONCE2="$(w get nonce --id user@example.ca 2>/dev/null)"
[ "$NONCE2" != "$NONCE" ] && ok "nonce rotates after consumption" || bad "consumed nonce returned again"
w sign server --id user@example.ca --nonce "$NONCE" --csr "$WORK/evil.csr" >/dev/null 2>&1 &&
  bad "stale nonce accepted" || ok "stale nonce rejected"

# input forms: single-line inline PEM; DER via stdin; piped delivery
openssl req -new -key "$WORK/ee.key" -out "$WORK/cl.csr" \
  -subj "/CN=Client Name" -addext "subjectAltName=email:client@example.ca" 2>/dev/null
w sign client --id user@example.ca --nonce "$NONCE2" --csr "$(tr '\n' ' ' <"$WORK/cl.csr")" \
  >/dev/null 2>&1 && ok "inline single-line PEM CSR" || bad "inline PEM CSR"
openssl req -new -key "$WORK/ee.key" -outform DER -subj "/CN=der.example.ca" 2>/dev/null \
  >"$WORK/der.csr"
NONCE3="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign server --id user@example.ca --nonce "$NONCE3" --csr - <"$WORK/der.csr" |
  w get server --cn - 2>/dev/null | openssl x509 -noout -subject 2>/dev/null |
  grep -q "der.example.ca" && ok "DER via stdin + piped get --cn -" || bad "stdin/pipe flow"

# --valid on the CSR path: same [5m, the EE valid_days] policy as create
openssl req -new -key "$WORK/ee.key" -out "$WORK/sv.csr" \
  -subj "/CN=sv.example.ca" 2>/dev/null
NONCE_SV="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign server --id user@example.ca --nonce "$NONCE_SV" \
  --csr "$WORK/sv.csr" --valid 10m >/dev/null 2>&1 &&
  ok "sign --valid 10m" || bad "sign --valid 10m"
SNB=$(w get server --cn sv.example.ca 2>/dev/null |
  openssl x509 -noout -startdate 2>/dev/null | cut -d= -f2)
SNA=$(w get server --cn sv.example.ca 2>/dev/null |
  openssl x509 -noout -enddate 2>/dev/null | cut -d= -f2)
[ "$(($(epoch "$SNA") - $(epoch "$SNB")))" -eq 600 ] &&
  ok "sign --valid 10m applied (600s)" || bad "sign --valid span"
NONCE_SV2="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign server --id user@example.ca --nonce "$NONCE_SV2" \
  --csr "$WORK/sv.csr" --valid 398d >/dev/null 2>&1 &&
  bad "sign --valid above the EE valid_days accepted" ||
  ok "sign --valid above the EE valid_days rejected"

# uri SANs on the CSR path: honored, validated and capped at one
openssl req -new -key "$WORK/ee.key" -out "$WORK/uri.csr" -subj "/CN=wl.example.ca" \
  -addext "subjectAltName=URI:https://example.ca/wl" 2>/dev/null
NONCE_U="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign client --id user@example.ca --nonce "$NONCE_U" --csr "$WORK/uri.csr" \
  >/dev/null 2>&1 && ok "sign CSR with uri SAN" || bad "sign CSR uri SAN"
w get client --cn wl.example.ca 2>/dev/null |
  openssl x509 -noout -ext subjectAltName 2>/dev/null |
  grep -q "URI:https://example.ca/wl" &&
  ok "CSR uri SAN honored in the certificate" || bad "CSR uri SAN dropped"
openssl req -new -key "$WORK/ee.key" -out "$WORK/2uri.csr" -subj "/CN=two.example.ca" \
  -addext "subjectAltName=URI:https://example.ca/a,URI:https://example.ca/b" 2>/dev/null
NONCE_U2="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign client --id user@example.ca --nonce "$NONCE_U2" --csr "$WORK/2uri.csr" \
  >/dev/null 2>&1 &&
  bad "CSR with two uri SANs accepted" || ok "CSR with two uri SANs rejected"
openssl req -new -key "$WORK/ee.key" -out "$WORK/sid.csr" -subj "/CN=sid.example.ca" \
  -addext "subjectAltName=URI:spiffe://example.ca/wl" 2>/dev/null
w sign client --id user@example.ca --nonce "$NONCE_U2" --csr "$WORK/sid.csr" \
  >/dev/null 2>&1 &&
  bad "CSR with a SPIFFE ID signed under client" ||
  ok "a SPIFFE ID in a CSR is refused under client"
# One name that does not decode takes the whole subjectAltName with it:
# that is a bad CSR, not a request without names.
for bad in "URI:https://ex_ample.ca/app" "DNS:bad_name.example.ca"; do
  openssl req -new -key "$WORK/ee.key" -out "$WORK/badsan.csr" \
    -subj "/CN=badsan.example.ca" \
    -addext "subjectAltName=DNS:alt.example.ca,$bad" 2>/dev/null
  BSERR="$(w sign server --id user@example.ca --nonce "$NONCE_U2" \
    --csr "$WORK/badsan.csr" 2>&1 >/dev/null)"
  [ $? -eq 6 ] && printf '%s' "$BSERR" | grep -q "subjectAltName" &&
    ok "a CSR whose SAN does not decode is refused (exit 6): $bad" ||
    bad "undecodable SAN $bad: $BSERR"
done
w get server --cn badsan.example.ca >/dev/null 2>&1 &&
  bad "a certificate was issued without the names its CSR asked for" ||
  ok "nothing is issued for a CSR whose SAN does not decode"

# CN-less (SAN-only) CSR, the certbot shape: CN derived from the dns SAN
openssl req -new -key "$WORK/ee.key" -out "$WORK/nocn.csr" -subj "/" \
  -addext "subjectAltName=DNS:nocn.example.ca" 2>/dev/null
NONCE_NC="$(w get nonce --id user@example.ca 2>/dev/null)"
[ "$(w sign server --id user@example.ca --nonce "$NONCE_NC" --csr "$WORK/nocn.csr" 2>/dev/null)" \
  = "nocn.example.ca" ] &&
  ok "CN-less CSR: CN derived from dns SAN" || bad "CN-less CSR"
# A server CN from a CSR is folded like one given to create.
openssl req -new -key "$WORK/ee.key" -out "$WORK/case.csr" \
  -subj "/CN=CsrCase.Example.CA" 2>/dev/null
NONCE_CC="$(w get nonce --id user@example.ca 2>/dev/null)"
[ "$(w sign server --id user@example.ca --nonce "$NONCE_CC" --csr "$WORK/case.csr" 2>/dev/null)" \
  = "csrcase.example.ca" ] &&
  ok "sign prints a server CN in lowercase" || bad "CSR server CN case"
# The CN bound holds on the CSR path too, where it is a bad CSR: here the
# CN is taken from the only dns SAN, which is too long to be one.
openssl req -new -key "$WORK/ee.key" -out "$WORK/long.csr" -subj "/" \
  -addext "subjectAltName=DNS:$LONGHOST" 2>/dev/null
NONCE_L="$(w get nonce --id user@example.ca 2>/dev/null)"
LERR="$(w sign server --id user@example.ca --nonce "$NONCE_L" --csr "$WORK/long.csr" 2>&1 >/dev/null)"
[ $? -eq 6 ] && printf '%s' "$LERR" | grep -q "64 characters" &&
  ok "a CSR whose CN would exceed 64 characters is refused (exit 6)" ||
  bad "CSR with an over-long CN: $LERR"
# A wildcard over a TLD as the CN of a CSR.
openssl req -new -key "$WORK/ee.key" -out "$WORK/wtld.csr" -subj "/CN=*.ca" 2>/dev/null
WERR="$(w sign server --id user@example.ca --nonce "$NONCE_L" --csr "$WORK/wtld.csr" 2>&1 >/dev/null)"
[ $? -eq 1 ] && printf '%s' "$WERR" | grep -q "must be a DNS host name" &&
  ok "a CSR whose CN is a wildcard over a TLD is refused" ||
  bad "CSR with a wildcard CN over a TLD: $WERR"
openssl req -new -key "$WORK/ee.key" -out "$WORK/wcl.csr" -subj "/CN=wcl2" \
  -addext "subjectAltName=DNS:*.in.example.ca" 2>/dev/null
WERR="$(w sign client --id user@example.ca --nonce "$NONCE_L" --csr "$WORK/wcl.csr" 2>&1 >/dev/null)"
[ $? -eq 4 ] && printf '%s' "$WERR" | grep -q "carries no wildcard" &&
  ok "a client CSR with a wildcard is refused (exit 4)" ||
  bad "client CSR with a wildcard: $WERR"

# policing: wrong key type, missing SAN (client), tampered CSR, wrong id
openssl req -new -newkey rsa:2048 -nodes -keyout "$WORK/rsa.key" \
  -out "$WORK/rsa.csr" -subj "/CN=rsa.example.ca" 2>/dev/null
NONCE4="$(w get nonce --id user@example.ca 2>/dev/null)"
w sign server --id user@example.ca --nonce "$NONCE4" --csr "$WORK/rsa.csr" >/dev/null 2>&1
[ $? -eq 6 ] && ok "RSA CSR rejected with the bad-CSR status" ||
  bad "RSA CSR: wrong exit status"
openssl req -new -key "$WORK/ee.key" -out "$WORK/nosan.csr" -subj "/CN=No San" 2>/dev/null
w sign client --id user@example.ca --nonce "$NONCE4" --csr "$WORK/nosan.csr" >/dev/null 2>&1 &&
  bad "client CSR without SAN accepted" || ok "client CSR without SAN rejected"
sed '3s/[A-Za-z]/x/' "$WORK/cl.csr" >"$WORK/tampered.csr"
w sign client --id user@example.ca --nonce "$NONCE4" --csr "$WORK/tampered.csr" >/dev/null 2>&1 &&
  bad "tampered CSR accepted" || ok "tampered CSR rejected (bad signature)"
openssl req -new -key "$WORK/ee.key" -out "$WORK/ok.csr" \
  -subj "/CN=late.example.ca" 2>/dev/null
w sign server --id ghost@example.ca --nonce "$NONCE4" --csr "$WORK/ok.csr" >/dev/null 2>&1 &&
  bad "unenrolled id signed" || ok "sign rejects unenrolled id"
w sign server --id "$(printf 'ghost\nFORGED by id')" --nonce "$NONCE4" \
  --csr "$WORK/ok.csr" >/dev/null 2>&1
grep -q '^FORGED by id' "$LOG" &&
  bad "log line forged through --id" || ok "a newline in --id starts no log line"
openssl req -new -key "$WORK/ee.key" -out "$WORK/ctl.csr" \
  -subj "/CN=$(printf 'tab\there')" -addext "subjectAltName=DNS:ctl.example.ca" 2>/dev/null
w sign client --id user@example.ca --nonce "$NONCE4" --csr "$WORK/ctl.csr" >/dev/null 2>&1 &&
  bad "CSR CN with a control character accepted" ||
  ok "CSR CN with a control character rejected"
grep -q "requested by 'user@example.ca'" "$LOG" &&
  ok "issuance logged with requesting id" || bad "requested-by audit line missing"

# uniqueness applies to the CSR path too (csr.example.ca is still active)
w sign server --id user@example.ca --nonce "$NONCE4" --csr "$WORK/evil.csr" >/dev/null 2>&1 &&
  bad "duplicate active CN via CSR accepted" || ok "duplicate active CN via CSR rejected"
# and revocation treats CSR-signed certs like any other EE cert
w revoke server --cn csr.example.ca --reason superseded >/dev/null 2>&1 &&
  ok "revoke CSR-signed cert" || bad "revoke CSR-signed cert"

# --- unusable store: content-based init check; leftovers are never touched ---
PKID="$WORK/pki_dead"
d() { "$BIN" --config "$CFG" --store "$PKID" "$@"; }
d init >/dev/null 2>&1 && ok "dead-store suite: init" || bad "dead-store suite: init"
: >"$PKID/ca-store.db" # truncate, as an interrupted copy/restore would
ERR="$(d config diff 2>&1 >/dev/null)"
printf '%s' "$ERR" | grep -q "not initialized" &&
  ok "truncated store reads as not initialized" || bad "truncated store error: '$ERR'"
OUT="$(d init 2>&1)" &&
  bad "re-init over leftovers accepted" || ok "re-init over leftovers refused"
printf '%s' "$OUT" | grep -q "move it away" &&
  ok "refusal shown on console with a next step" || bad "refusal message: '$OUT'"
[ -f "$PKID/ca-store.db" ] && ok "leftovers not moved or deleted" || bad "init touched the leftovers"
grep -q "move it away" "$LOG" &&
  ok "refusal recorded in the log" || bad "refusal log line missing"
mv "$PKID" "$PKID.dead" # the user's decision, not yca's
d init >/dev/null 2>&1 && ok "init clean after user moved the leftovers" || bad "init after move"
d config diff >/dev/null 2>&1 && ok "store usable after re-init" || bad "store unusable after re-init"
echo garbage >"$PKID/ca-store.db" # not a SQLite file at all
d config diff >/dev/null 2>&1 &&
  bad "garbage store accepted" || ok "garbage store reads as not initialized"
mkdir -p "$WORK/pki_premade" # e.g. a mountpoint: empty pre-existing dir is fine
"$BIN" --config "$CFG" --store "$WORK/pki_premade" init >/dev/null 2>&1 &&
  ok "pre-existing empty dir accepted" || bad "pre-existing empty dir refused"

# --- a store of another schema version: refused, never initialized over ---
if command -v sqlite3 >/dev/null 2>&1; then
  PKIV="$WORK/pki_version"
  v() { "$BIN" --config "$CFG" --store "$PKIV" "$@"; }
  v init >/dev/null 2>&1 && ok "version suite: init" || bad "version suite: init"
  sqlite3 "$PKIV/ca-store.db" 'PRAGMA user_version = 0' # as 0.7.x left it
  ERR="$(v create server --cn old.example.ca 2>&1 >/dev/null)" &&
    bad "older store accepted" || ok "older store refused"
  printf '%s' "$ERR" | grep -q "ca-store.db is incompatible with this version of yca (schema version 0, expected 2)" &&
    ok "older store refusal names the versions" || bad "older store error: '$ERR'"
  ERR="$(v init 2>&1 >/dev/null)" &&
    bad "init over an older store accepted" || ok "init over an older store refused"
  printf '%s' "$ERR" | grep -q "incompatible with this version of yca" &&
    ok "init does not call an older store uninitialized" ||
    bad "init over an older store: '$ERR'"
  sqlite3 "$PKIV/ca-store.db" 'PRAGMA user_version = 1' # as 0.8.x left it
  v list --last 1 >/dev/null 2>&1 &&
    bad "schema 1 store accepted" || ok "schema 1 store refused"
  sqlite3 "$PKIV/ca-store.db" 'PRAGMA user_version = 99'
  ERR="$(v list --last 1 2>&1 >/dev/null)" &&
    bad "newer store accepted" || ok "newer store refused"
  printf '%s' "$ERR" | grep -q "incompatible with this version of yca (schema version 99, expected 2)" &&
    ok "newer store refusal names the versions" || bad "newer store error: '$ERR'"
else
  echo "  skip: schema version (sqlite3 CLI not installed)"
fi

# --- --log: file logging is not optional; empty value falls back with a warn ---
ERR="$(w --log "" config diff 2>&1 >/dev/null)"
printf '%s' "$ERR" | grep -q "empty --log ignored" &&
  ok "empty --log warns on console" || bad "empty --log: '$ERR'"
grep -q "empty --log ignored" "$LOG" &&
  ok "empty --log fallback recorded in the default log" || bad "empty --log warn not in log"
w --log "$WORK/custom.log" get server --cn ghost.example.ca >/dev/null 2>&1
[ -s "$WORK/custom.log" ] && ok "--log redirects the file log" || bad "--log ignored"
ERR="$(w --log "$WORK/nodir/x.log" config diff 2>&1 >/dev/null)" &&
  bad "unwritable --log accepted" || ok "unwritable --log is fatal"
printf '%s' "$ERR" | grep -q "cannot open" &&
  ok "unwritable --log explained on stderr" || bad "unwritable --log: '$ERR'"

# --- CA rotation: renew signing-ca, in a store of its own so the rest of
# --- the suite keeps its generation-1 issuer ---
ROT="$WORK/pki_rot"
r() { "$BIN" --config "$CFG" --store "$ROT" "$@"; }
(export CA_STORE_PASSPHRASE=rotpass && r init >/dev/null 2>&1) &&
  ok "rotation store init" || bad "rotation store init"
export CA_STORE_PASSPHRASE_SAVED="$CA_STORE_PASSPHRASE"
CA_STORE_PASSPHRASE=rotpass
r create server --cn old.rot.ca >/dev/null 2>&1 &&
  ok "leaf under generation 1" || bad "leaf under generation 1"

# A CA's CN is bounded like any other (RFC 5280 ub-common-name).
r renew signing-ca --new-cn "$(printf '%065d' 0)" >/dev/null 2>&1 &&
  bad "renew accepted a CA CN over 64 characters" ||
  ok "renew refuses a CA CN over 64 characters"
[ ! -e "$ROT/ca/ca-e2.pem" ] && ok "and creates no generation" ||
  bad "a generation was created for the refused CN"
NEWCN="$(r renew signing-ca --new-cn "CA E2" 2>/dev/null)"
[ "$NEWCN" = "CA E2" ] &&
  ok "renew signing-ca prints the new CN" || bad "renew signing-ca: '$NEWCN'"
{ [ -f "$ROT/ca/ca-e2.pem" ] && [ -f "$ROT/ca/ca-e2.crt" ] &&
  [ -f "$ROT/ca/ca-e2.crl" ]; } &&
  ok "generation 2 artifacts published" || bad "generation 2 artifacts missing"

# The alias follows the active generation.
r get ca --cn signing-ca 2>/dev/null | openssl x509 -noout -subject 2>/dev/null |
  grep -q "CA E2" && ok "get ca signing-ca -> generation 2" || bad "alias stuck on gen 1"
r get crl --cn signing-ca 2>/dev/null | openssl crl -noout -issuer 2>/dev/null |
  grep -q "CA E2" && ok "get crl signing-ca -> generation 2" || bad "crl alias stuck"
r list --cn signing-ca 2>/dev/null | grep -c "signing" | grep -q "^2$" &&
  ok "list --cn signing-ca shows both generations" || bad "list shows one generation"
r list --cn tls-ca 2>/dev/null | grep -c "signing" | grep -q "^2$" &&
  ok "list --cn tls-ca shows both generations" || bad "list --cn tls-ca"
# The CRL timer must survive a broken edit of the file.
"$BIN" --config "$WORK/bad.toml" --store "$ROT" refresh crl signing \
  >/dev/null 2>&1 && ok "refresh runs despite an invalid file" ||
  bad "refresh blocked by an invalid file"

# Both chains verify against the same root: that is the point of rotating
# under a 2-tier hierarchy.
r create server --cn new.rot.ca >/dev/null 2>&1
openssl verify -CAfile "$ROT/ca/ets-root-e1.pem" -untrusted "$ROT/ca/ca-e2.pem" \
  "$ROT/ee/server/new.rot.ca.crt" >/dev/null 2>&1 &&
  ok "new leaf chains through generation 2" || bad "new leaf chain"
openssl verify -CAfile "$ROT/ca/ets-root-e1.pem" -untrusted "$ROT/ca/ca-e1.pem" \
  "$ROT/ee/server/old.rot.ca.crt" >/dev/null 2>&1 &&
  ok "old leaf still chains through generation 1" || bad "old leaf chain broken"

# The refresh fan-out covers every live generation, in one run.
N1="$(crlnum "$ROT/ca/ca-e1.crl")"
N2="$(crlnum "$ROT/ca/ca-e2.crl")"
r refresh crl signing >/dev/null 2>&1 &&
  ok "refresh crl signing after rotation" || bad "refresh after rotation"
[ "$(($(crlnum "$ROT/ca/ca-e1.crl")))" -gt "$((N1))" ] &&
  [ "$(($(crlnum "$ROT/ca/ca-e2.crl")))" -gt "$((N2))" ] &&
  ok "both generations' CRLs refreshed" || bad "fan-out missed a generation"

# Revoking a leaf issued before the rotation lands on ITS issuer's CRL.
r revoke server --cn old.rot.ca --reason superseded >/dev/null 2>&1 &&
  ok "revoke a generation-1 leaf" || bad "revoke gen-1 leaf"
[ "$(openssl crl -inform DER -in "$ROT/ca/ca-e1.crl" -noout -text 2>/dev/null |
  grep -c 'Serial Number')" -ge 1 ] &&
  ok "entry landed on generation 1's CRL" || bad "entry missing from gen-1 CRL"
[ "$(openssl crl -inform DER -in "$ROT/ca/ca-e2.crl" -noout -text 2>/dev/null |
  grep -c 'Serial Number')" -eq 0 ] &&
  ok "generation 2's CRL untouched" || bad "entry landed on the wrong CRL"

# A name already used by a generation is refused.
r renew signing-ca --new-cn "CA E2" >/dev/null 2>&1 &&
  bad "duplicate generation CN accepted" || ok "duplicate generation CN rejected"

# --- revoke ca: the only operation that ever writes on the root CRL ---
r revoke ca --cn root-ca --reason cACompromise >/dev/null 2>&1 &&
  bad "root revocation accepted" || ok "root revocation refused"
r revoke ca --cn signing-ca --reason cACompromise >/dev/null 2>&1 &&
  bad "active issuer revocation accepted" ||
  ok "active issuer revocation refused (renew first)"
r revoke ca --cn "CA E1" --serial DEADBEEF >/dev/null 2>&1 &&
  bad "revoke ca --serial accepted" || ok "revoke ca --serial refused"

RN_BEFORE_CA="$(crlnum "$ROT/ca/ets-root-e1.crl")"
r revoke ca --cn "CA E1" --reason cACompromise >/dev/null 2>&1 &&
  ok "revoke ca (retiring generation)" || bad "revoke ca"
[ "$(($(crlnum "$ROT/ca/ets-root-e1.crl")))" -gt "$((RN_BEFORE_CA))" ] &&
  ok "root crlNumber incremented" || bad "root crlNumber"
[ "$(openssl crl -inform DER -in "$ROT/ca/ets-root-e1.crl" -noout -text 2>/dev/null |
  grep -c 'Serial Number')" -eq 1 ] &&
  ok "root CRL carries exactly one entry" || bad "root CRL entry count"
r revoke ca --cn "CA E1" --reason cACompromise >/dev/null 2>&1 &&
  bad "double CA revocation accepted" || ok "double CA revocation refused"

# A verifier checking the root CRL now rejects the old chain and keeps
# accepting the new one.
openssl crl -inform DER -in "$ROT/ca/ets-root-e1.crl" -out "$WORK/rootcrl.pem" 2>/dev/null
cat "$ROT/ca/ets-root-e1.pem" "$WORK/rootcrl.pem" >"$WORK/rootbundle.pem"
openssl verify -crl_check -CAfile "$WORK/rootbundle.pem" \
  "$ROT/ca/ca-e1.pem" >/dev/null 2>&1 &&
  bad "revoked CA still verifies" || ok "revoked CA fails -crl_check"
openssl verify -crl_check -CAfile "$WORK/rootbundle.pem" \
  "$ROT/ca/ca-e2.pem" >/dev/null 2>&1 &&
  ok "active CA still verifies under the same CRL" || bad "active CA rejected"

# The revoked generation drops out of the refresh, the active one stays.
R1="$(crlnum "$ROT/ca/ca-e1.crl")"
R2="$(crlnum "$ROT/ca/ca-e2.crl")"
r refresh crl signing >/dev/null 2>&1
[ "$(($(crlnum "$ROT/ca/ca-e1.crl")))" -eq "$((R1))" ] &&
  [ "$(($(crlnum "$ROT/ca/ca-e2.crl")))" -gt "$((R2))" ] &&
  ok "revoked generation dropped from the refresh" || bad "revoked gen refreshed"

# The store is still initialized although the config's own anchor is revoked.
r config diff >/dev/null 2>&1 &&
  ok "store still initialized after revoking its config anchor" ||
  bad "revoking the config anchor broke is_initialized"
r create server --cn post.rot.ca >/dev/null 2>&1 &&
  ok "issuance unaffected by the CA revocation" || bad "issuance broken"
CA_STORE_PASSPHRASE="$CA_STORE_PASSPHRASE_SAVED"

# --- csr_key_algorithms: which key algorithms a CSR may bring ---
KPKI="$WORK/pki_keys"
KCFG="$WORK/keys.toml"
k() { "$BIN" --config "$KCFG" --store "$KPKI" "$@"; }
# csr <openssl curve> <cn>
csr() {
  openssl ecparam -genkey -name "$1" -noout -out "$WORK/$2.key" 2>/dev/null
  openssl req -new -key "$WORK/$2.key" -out "$WORK/$2.csr" -subj "/CN=$2" 2>/dev/null
}
ksign() {
  k sign server --id k@example.ca \
    --nonce "$(k get nonce --id k@example.ca 2>/dev/null)" --csr "$WORK/$1.csr"
}
cp "$CFG" "$KCFG"
k init >/dev/null 2>&1 && k enroll --id k@example.ca >/dev/null 2>&1 &&
  ok "key suite: init and enroll" || bad "key suite: init and enroll"
csr prime256v1 k256.example.ca
csr secp384r1 k384.example.ca
csr secp521r1 k521.example.ca
ksign k256.example.ca >/dev/null 2>&1 &&
  ok "without a list, a CSR on key_algorithm is accepted" || bad "P-256 CSR refused"
ERR="$(ksign k384.example.ca 2>&1 >/dev/null)" &&
  bad "without a list, another key algorithm accepted" ||
  ok "without a list, another key algorithm is refused"
printf '%s' "$ERR" | grep -q "CSR key algorithm ecdsa-p384 is not accepted (accepted: ecdsa-p256)" &&
  ok "the refusal names what the CSR brought and what is accepted" ||
  bad "P-384 refusal: '$ERR'"
sed 's/^key_algorithm = "ecdsa-p256"$/&\ncsr_key_algorithms = ["ecdsa-p256", "ecdsa-p384"]/' \
  "$CFG" >"$KCFG"
k config diff 2>/dev/null |
  grep -q 'csr_key_algorithms: ecdsa-p256 -> ecdsa-p256,ecdsa-p384 (widens)$' &&
  ok "a longer list is pending and marked as widening" || bad "list change not reported"
ksign k384.example.ca >/dev/null 2>&1 &&
  bad "the list took effect without config apply" ||
  ok "the list does not take effect on its own"
k config apply >/dev/null 2>&1 && ksign k384.example.ca >/dev/null 2>&1 &&
  ok "after config apply, a P-384 CSR is accepted" || bad "P-384 CSR after apply"
k get server --cn k384.example.ca 2>/dev/null | openssl x509 -noout -text 2>/dev/null |
  grep -q "secp384r1" && ok "the certificate carries the CSR's P-384 key" ||
  bad "issued key is not the CSR's"
ERR="$(ksign k521.example.ca 2>&1 >/dev/null)"
[ $? -eq 6 ] && ok "a key algorithm outside the list is refused, status 6" ||
  bad "P-521 CSR: wrong exit status"
printf '%s' "$ERR" | grep -q "ecdsa-p521 is not accepted (accepted: ecdsa-p256,ecdsa-p384)" &&
  ok "the refusal lists the whole accepted set" || bad "P-521 refusal: '$ERR'"
k create server --cn made.example.ca >/dev/null 2>&1 &&
  openssl x509 -in "$KPKI/ee/server/made.example.ca.crt" -noout -text | grep -q "prime256v1" &&
  ok "create still generates key_algorithm" || bad "create key algorithm"

# --- renew reads the next generation's parameters from the file ---
GEN="$WORK/pki_gen"
GLOG="$WORK/gen.log"
GCFG="$WORK/gen.toml"
g() { "$BIN" --config "$GCFG" --store "$GEN" --log "$GLOG" "$@"; }
cp "$CFG" "$GCFG"
g init >/dev/null 2>&1 && ok "generation suite: init" || bad "generation suite: init"
# The issuing CA's key algorithm is the second such line; its lifetime is
# unique.
awk '/^key_algorithm = /{n++; if (n == 2) {print "key_algorithm = \"ecdsa-p256\""; next}} 1' \
  "$CFG" | sed 's/^valid_days = 8112/valid_days = 4000/' >"$GCFG"
g renew signing-ca --new-cn "CA E2" >/dev/null 2>&1 &&
  ok "renew with an edited file" || bad "renew with an edited file"
openssl x509 -in "$GEN/ca/ca-e1.pem" -noout -text | grep -q "secp384r1" &&
  openssl x509 -in "$GEN/ca/ca-e2.pem" -noout -text | grep -q "prime256v1" &&
  ok "generation 2 has the key algorithm the file names" ||
  bad "generation 2 key algorithm"
G2_NB="$(epoch "$(openssl x509 -in "$GEN/ca/ca-e2.pem" -noout -startdate | cut -d= -f2)")"
G2_NA="$(epoch "$(openssl x509 -in "$GEN/ca/ca-e2.pem" -noout -enddate | cut -d= -f2)")"
[ "$((G2_NA - G2_NB))" -eq "$((4000 * 86400))" ] &&
  ok "generation 2 has the lifetime the file names" || bad "generation 2 lifetime"
g create server --cn gen.example.ca >/dev/null 2>&1 &&
  ok "issuance under the renewed CA" || bad "issuance under the renewed CA"
grep -q "differs from the store" "$GLOG" &&
  bad "a next-generation field reported as pending" ||
  ok "next-generation fields are not reported as pending"
sed 's/ecdsa-p384/ecdsa-p999/' "$GCFG" >"$WORK/gen-bad.toml"
ERR="$("$BIN" --config "$WORK/gen-bad.toml" --store "$GEN" --log "$GLOG" \
  renew signing-ca --new-cn "CA E3" 2>&1 >/dev/null)" &&
  bad "renew ran on an invalid file" || ok "renew refuses an invalid file"
[ ! -f "$GEN/ca/ca-e3.pem" ] &&
  ok "no generation minted from an invalid file" || bad "generation 3 exists"

# =========================================================================
# Several issuing CAs: one per purpose, each with its own profiles.
# =========================================================================
MCFG="$WORK/multi.toml"
MPKI="$WORK/pki-multi"
# Start with one CA that issues only `server`: nothing issues `client` yet.
sed -e 's/^profiles = .*/profiles = ["server"]/' -e 's/, client = \[[^]]*\]//' \
  "$CFG" >"$MCFG"
m() { "$BIN" --config "$MCFG" --store "$MPKI" "$@"; }
# CA_STORE_PASSPHRASE is already exported, so this store adopts it instead
# of generating one.
m init >/dev/null 2>&1 && ok "multi-CA init exits 0" || bad "multi-CA init"
m create server --cn s.multi.ca >/dev/null 2>&1 &&
  ok "multi create server" || bad "multi create server"
m create client --cn c.multi.ca --san=email:c@multi.ca >/dev/null 2>&1 &&
  bad "client issued with no CA claiming the profile" ||
  ok "unclaimed profile refused at issuance"

# Declaring a purpose is not creating it: the store decides what exists.
cat >>"$MCFG" <<'EOF'

[ca.mtls]
profiles = ["client"]
cn = "mTLS CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "mtls-e"

[ca.mtls.ee]
key_algorithm = "ecdsa-p256"
valid_days = 200
EOF
m create client --cn c.multi.ca --san=email:c@multi.ca >/dev/null 2>&1 &&
  bad "declared-but-uncreated CA issued a certificate" ||
  ok "a declared but uncreated CA does not issue"
m add signing-ca --purpose nosuch >/dev/null 2>&1 &&
  bad "add of an undeclared purpose accepted" ||
  ok "add refuses a purpose the file does not declare"
awk '{ print } /^\[ca\.mtls\]/ { print "permited_dns = [\"multi.ca\"]" }' \
  "$MCFG" >"$WORK/multi-unknown.toml"
"$BIN" --config "$WORK/multi-unknown.toml" --store "$MPKI" add signing-ca \
  --purpose mtls >/dev/null 2>&1 &&
  bad "add accepted an unknown key" || ok "add rejects an unknown key"
m add signing-ca --purpose mtls >/dev/null 2>&1 &&
  ok "add signing-ca --purpose mtls" || bad "add signing-ca"
for f in mtls-e1.pem mtls-e1.crt mtls-e1.crl; do
  [ -f "$MPKI/ca/$f" ] && ok "added ca/$f written" || bad "added ca/$f missing"
done
m add signing-ca --purpose mtls >/dev/null 2>&1 &&
  bad "add accepted a purpose the store already holds" ||
  ok "add refuses an existing purpose (renew rotates it)"
# <purpose>-ca lists that CA's lineage only.
OUT="$(m list --cn mtls-ca 2>/dev/null)"
printf '%s' "$OUT" | grep -q "^mTLS CA E1 " &&
  ! printf '%s' "$OUT" | grep -q "^CA E1 " &&
  ok "list --cn mtls-ca lists the mtls CA only" || bad "list --cn mtls-ca"
OUT="$(m list --cn tls-ca 2>/dev/null)"
printf '%s' "$OUT" | grep -q "^CA E1 " &&
  ! printf '%s' "$OUT" | grep -q "^mTLS CA E1 " &&
  ok "list --cn tls-ca lists the tls CA only" || bad "list --cn tls-ca"

# The profile picks the issuer: each leaf chains to its own CA and to no
# other, which is the whole point of the separation.
m create client --cn c.multi.ca --san=email:c@multi.ca >/dev/null 2>&1 &&
  ok "multi create client after add" || bad "multi create client"
openssl verify -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/ca-e1.pem" "$MPKI/ee/server/s.multi.ca.crt" >/dev/null 2>&1 &&
  ok "server leaf chains through the tls CA" || bad "server leaf chain"
openssl verify -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/mtls-e1.pem" "$MPKI/ee/client/c.multi.ca.crt" >/dev/null 2>&1 &&
  ok "client leaf chains through the mtls CA" || bad "client leaf chain"
openssl verify -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/ca-e1.pem" "$MPKI/ee/client/c.multi.ca.crt" >/dev/null 2>&1 &&
  bad "client leaf verified under the wrong CA" ||
  ok "client leaf does not chain through the tls CA"
# Each CA's own EE valid_days applies, not one global policy.
m create client --cn v.multi.ca --san=email:v@multi.ca --valid 250d >/dev/null 2>&1 &&
  bad "--valid above the mtls CA ceiling accepted" ||
  ok "--valid capped by the issuing CA's own EE valid_days"

# The alias is per purpose; the bare one is ambiguous now.
m get ca --cn mtls-ca 2>/dev/null | openssl x509 -noout -subject 2>/dev/null |
  grep -q "mTLS CA E1" && ok "get ca --cn <purpose>-ca" || bad "purpose alias"
m get ca --cn signing-ca >/dev/null 2>&1 &&
  bad "ambiguous signing-ca alias accepted" ||
  ok "signing-ca rejected with several issuing CAs"

# Rotation touches one lineage only.
m renew signing-ca --new-cn "X" >/dev/null 2>&1 &&
  bad "renew without --purpose accepted" || ok "renew needs --purpose"
m renew signing-ca --purpose mtls --new-cn "mTLS CA E2" >/dev/null 2>&1 &&
  ok "renew --purpose mtls" || bad "renew --purpose"
[ -f "$MPKI/ca/mtls-e2.pem" ] && ok "mtls generation 2 published" || bad "mtls e2 missing"
[ ! -f "$MPKI/ca/ca-e2.pem" ] &&
  ok "the tls CA was untouched by the mtls rotation" || bad "tls CA rotated too"
m get ca --cn tls-ca 2>/dev/null | openssl x509 -noout -subject 2>/dev/null |
  grep -q "CA E1" && ok "tls CA still on generation 1" || bad "tls CA moved"

# One refresh covers every purpose and every live generation. The summary
# is logged, not printed, so read only the lines this run appended.
LN="$(wc -l <"$LOG")"
m refresh crl signing >/dev/null 2>&1
REFRESHED="$(tail -n +$((LN + 1)) "$LOG")"
for s in ca-e1 mtls-e1 mtls-e2; do
  printf '%s' "$REFRESHED" | grep -q "$s" &&
    ok "refresh crl signing covers $s" || bad "refresh missed $s"
done

# =========================================================================
# The email profile: dual-use S/MIME, CSR-only, under its own CA.
# =========================================================================
cat >>"$MCFG" <<'EOF'

[ca.email]
profiles = ["email"]
cn = "Email CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "email-e"
permitted_email = ["multi.ca"]
policies = { email = ["1.3.6.1.4.1.32473.1.3"] }

[ca.email.ee]
key_algorithm = "ecdsa-p256"
valid_days = 825
EOF
m add signing-ca --purpose email >/dev/null 2>&1 &&
  ok "add signing-ca --purpose email" || bad "add email CA"
# 825 is the S/MIME ceiling; the TLS CAs may not go there.
sed 's/^valid_days = 397$/valid_days = 825/' "$CFG" >"$WORK/tlslong.toml"
"$BIN" --config "$WORK/tlslong.toml" --store "$WORK/pki-tl" init >/dev/null 2>&1 &&
  bad "825 days accepted for a server CA" ||
  ok "EE valid_days capped by the strictest profile of the CA"

# CSR-only: the CA must never hold an S/MIME private key.
m create email --cn p@multi.ca --san=email:p@multi.ca >/dev/null 2>&1 &&
  bad "create email accepted" || ok "the email profile refuses create"
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/p.key" -out "$WORK/p.csr" -subj "/CN=p@multi.ca" \
  -addext "subjectAltName=email:p@multi.ca" >/dev/null 2>&1
m enroll --id p@multi.ca >/dev/null 2>&1
NONCE="$(m get nonce --id p@multi.ca 2>/dev/null)"
m sign email --id p@multi.ca --nonce "$NONCE" --csr "$WORK/p.csr" >/dev/null 2>&1 &&
  ok "sign email from a CSR" || bad "sign email"
m get email --cn p@multi.ca >"$WORK/p.crt" 2>/dev/null
[ -e "$MPKI/ee/email" ] &&
  bad "an email private key landed in the store" ||
  ok "no email private key under ee/"

# Dual use: digitalSignature for signing, keyAgreement for ECDH, and no
# nonRepudiation (this PKI makes no such claim).
KU="$(openssl x509 -in "$WORK/p.crt" -noout -ext keyUsage 2>/dev/null)"
printf '%s' "$KU" | grep -q "Digital Signature" &&
  ok "email KU has digitalSignature" || bad "email KU digitalSignature"
printf '%s' "$KU" | grep -q "Key Agreement" &&
  ok "email KU has keyAgreement (ECDH)" || bad "email KU keyAgreement"
printf '%s' "$KU" | grep -qi "Non Repudiation" &&
  bad "email KU asserts nonRepudiation" || ok "email KU omits nonRepudiation"
openssl x509 -in "$WORK/p.crt" -noout -ext extendedKeyUsage 2>/dev/null |
  grep -q "E-mail Protection" && ok "email EKU is emailProtection" ||
  bad "email EKU"
openssl x509 -in "$WORK/p.crt" -noout -ext certificatePolicies 2>/dev/null |
  grep -q "1.3.6.1.4.1.32473.1.3" && ok "email policy OID .1.3" ||
  bad "email policy OID"
# The issuing CA asserts every policy its leaves carry, so the chain
# survives RFC 5280 policy processing with an explicit policy required.
m get ca --cn root-ca >"$WORK/m-root.pem" 2>/dev/null
m get email --cn p@multi.ca --chain >"$WORK/p-chain.pem" 2>/dev/null
openssl verify -policy_check -explicit_policy -policy 1.3.6.1.4.1.32473.1.3 \
  -CAfile "$WORK/m-root.pem" -untrusted "$WORK/p-chain.pem" "$WORK/p.crt" \
  >/dev/null 2>&1 && ok "email chain valid under explicit policy .1.3" ||
  bad "email chain fails policy processing"
# The motivating case for the DN order: an S/MIME subject is organizational
# by definition, and only a C, O, CN encoding can sit inside a
# directoryName subtree (S/MIME BR 7.1.5).
openssl x509 -in "$WORK/p.crt" -noout -subject -nameopt oneline 2>/dev/null |
  grep -q "^subject=C = CA, O = Example, CN = p@multi.ca$" &&
  ok "email leaf carries an organizational subject" || bad "email leaf DN"
# --chain follows the profile table, not a hardcoded pair of profiles: an
# S/MIME subscriber needs the intermediate to build a PKCS#12 bundle.
m get email --cn p@multi.ca --chain 2>/dev/null >"$WORK/p-chain.pem"
[ "$(grep -c "BEGIN CERTIFICATE" "$WORK/p-chain.pem")" -eq 2 ] &&
  ok "get email --chain returns leaf + issuing CA" || bad "get email --chain"
openssl verify -purpose smimesign -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$WORK/p-chain.pem" "$WORK/p-chain.pem" >/dev/null 2>&1 &&
  ok "the email chain verifies on its own" || bad "email chain verify"

# The EKU chaining proof: the email leaf is an S/MIME certificate under its
# own CA, and is not a TLS certificate under any of them.
openssl verify -purpose smimesign -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/email-e1.pem" "$WORK/p.crt" >/dev/null 2>&1 &&
  ok "email leaf verifies for smimesign" || bad "email smimesign verify"
openssl verify -purpose sslserver -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/email-e1.pem" "$WORK/p.crt" >/dev/null 2>&1 &&
  bad "email leaf verified as a TLS server" ||
  ok "email leaf rejected for sslserver"
# ...and the server leaf is the reverse.
openssl verify -purpose sslserver -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/ca-e1.pem" "$MPKI/ee/server/s.multi.ca.crt" >/dev/null 2>&1 &&
  ok "server leaf verifies for sslserver" || bad "server sslserver verify"
openssl verify -purpose smimesign -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/ca-e1.pem" "$MPKI/ee/server/s.multi.ca.crt" >/dev/null 2>&1 &&
  bad "server leaf verified as S/MIME" || ok "server leaf rejected for smimesign"

# Each CA carries the EKUs of the profiles it lists, and nothing else. The
# email CA also carries clientAuth: S/MIME BR 7.1.2.2 requires
# emailProtection on a subordinate CA, forbids serverAuth, and permits
# other values - which is what the public S/MIME intermediates ship (see
# ../smime-refs). serverAuth is the one that must never appear there.
openssl x509 -in "$MPKI/ca/ca-e1.pem" -noout -ext extendedKeyUsage 2>/dev/null |
  grep -q "Web Server" && ok "tls CA carries serverAuth" || bad "tls CA EKU"
openssl x509 -in "$MPKI/ca/ca-e1.pem" -noout -ext extendedKeyUsage 2>/dev/null |
  grep -q "E-mail Protection" &&
  bad "tls CA carries emailProtection" || ok "tls CA carries no email EKU"
EKU_EMAIL="$(openssl x509 -in "$MPKI/ca/email-e1.pem" -noout -ext extendedKeyUsage 2>/dev/null)"
printf '%s' "$EKU_EMAIL" | grep -q "E-mail Protection" &&
  ok "email CA carries emailProtection" || bad "email CA emailProtection"
printf '%s' "$EKU_EMAIL" | grep -q "Web Client" &&
  ok "email CA carries clientAuth (SMIME BR 7.1.2.2, and Botan signs)" ||
  bad "email CA clientAuth"
printf '%s' "$EKU_EMAIL" | grep -q "Web Server" &&
  bad "email CA carries serverAuth (SMIME BR forbids it)" ||
  ok "email CA carries no serverAuth"

# --- nameConstraints: the CA is bounded by who it may issue to ---
NC="$(openssl x509 -in "$MPKI/ca/email-e1.pem" -noout -ext nameConstraints 2>/dev/null)"
printf '%s' "$NC" | grep -q "critical" &&
  ok "nameConstraints is critical (RFC 5280)" || bad "nameConstraints criticality"
printf '%s' "$NC" | grep -q "email:multi.ca" &&
  ok "nameConstraints permits email:multi.ca" || bad "nameConstraints content"
# The extension is DER-encoded by hand (Botan cannot emit it), so it is
# read back by a second implementation: OpenSSL rendered it above, and the
# rendering must match what OpenSSL itself produces for the same input.
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/nc.key" -out "$WORK/nc.pem" -subj "/CN=NC Ref" -days 5 \
  -addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
  -addext "nameConstraints=critical,permitted;email:multi.ca,excluded;IP:0.0.0.0/0.0.0.0,excluded;IP:::/0:0:0:0:0:0:0:0" >/dev/null 2>&1
REF="$(openssl x509 -in "$WORK/nc.pem" -noout -ext nameConstraints 2>/dev/null)"
[ "$NC" = "$REF" ] &&
  ok "hand-encoded nameConstraints matches OpenSSL's own encoding" ||
  bad "nameConstraints encoding differs from OpenSSL"
# The tls CA declares none, so it must carry none rather than an empty one.
openssl x509 -in "$MPKI/ca/ca-e1.pem" -noout -ext nameConstraints 2>/dev/null |
  grep -q "Name Constraints" &&
  bad "tls CA carries nameConstraints it never declared" ||
  ok "a CA with no declared subtrees carries no nameConstraints"

# A constrained CA also excludes every iPAddress, so an IP SAN under it
# fails verification even though permitted_dns says nothing about IPs.
sed 's/^slug_prefix = "ca-e"$/&\npermitted_dns = ["example.ca"]/' "$CFG" >"$WORK/nc.toml"
n() { "$BIN" --config "$WORK/nc.toml" --store "$WORK/pki-nc" "$@"; }
n init >/dev/null 2>&1 && ok "init with permitted_dns" || bad "init with permitted_dns"
openssl x509 -in "$WORK/pki-nc/ca/ca-e1.pem" -noout -ext nameConstraints 2>/dev/null |
  grep -q "IP:0.0.0.0/0.0.0.0" &&
  ok "a constrained CA excludes every IP" || bad "no IP exclusion"
n create server --cn in.example.ca >/dev/null 2>&1 &&
  ok "a name inside the subtree is issued" || bad "in-subtree name refused"
openssl verify -CAfile "$WORK/pki-nc/ca/ets-root-e1.pem" \
  -untrusted "$WORK/pki-nc/ca/ca-e1.pem" "$WORK/pki-nc/ee/server/in.example.ca.crt" \
  >/dev/null 2>&1 && ok "the in-subtree leaf verifies" || bad "in-subtree verify"
n create server --cn ip.example.ca --san=ip:10.81.12.2 >/dev/null 2>&1 &&
  bad "IP SAN under a constrained CA issued" ||
  ok "IP SAN under a constrained CA refused"
n create server --cn www.other.ca >/dev/null 2>&1
[ $? -eq 4 ] && ok "name outside the subtree refused (exit 4)" ||
  bad "name outside the subtree: wrong exit status"
n create server --cn in.example.ca >/dev/null 2>&1
[ $? -eq 3 ] && ok "renewal-window refusal exits 3" ||
  bad "renewal-window refusal: wrong exit status"
n create server --cn -bad.example.ca >/dev/null 2>&1
[ $? -eq 1 ] && ok "any other failure exits 1" || bad "generic failure: wrong exit status"
n create client --cn wl --san=uri:https://example.ca/wl >/dev/null 2>&1 &&
  bad "URI SAN under a constrained CA issued" ||
  ok "URI SAN under a constrained CA refused"
n create client --cn user --san=email:user@example.ca >/dev/null 2>&1 &&
  bad "unconstrained name type issued" || ok "unconstrained name type refused"
# One error names every offending SAN and the subtrees.
NCERR="$(n create server --cn two.example.ca --san=dns:x.other.ca \
  --san=ip:10.81.12.2 2>&1 >/dev/null)"
printf '%s' "$NCERR" | grep "dns:x.other.ca" | grep "ip:10.81.12.2" |
  grep -q "permitted: dns:example.ca" &&
  ok "one refusal lists every offending name and the subtrees" ||
  bad "refusal text: $NCERR"

# A CA constrained on URI names: the constraint is on the host of the URI,
# and a bare entry is that host alone.
sed 's/^slug_prefix = "ca-e"$/&\npermitted_uri = ["example.ca"]/' "$CFG" >"$WORK/uri.toml"
u() { "$BIN" --config "$WORK/uri.toml" --store "$WORK/pki-uri" "$@"; }
u init >/dev/null 2>&1 && ok "init with permitted_uri" || bad "init with permitted_uri"
NCU="$(openssl x509 -in "$WORK/pki-uri/ca/ca-e1.pem" -noout -ext nameConstraints 2>/dev/null)"
printf '%s' "$NCU" | grep -q "URI:example.ca" &&
  ok "nameConstraints permits URI:example.ca" || bad "URI nameConstraints content"
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/ncu.key" -out "$WORK/ncu.pem" -subj "/CN=NC URI Ref" -days 5 \
  -addext "basicConstraints=critical,CA:TRUE,pathlen:0" \
  -addext "nameConstraints=critical,permitted;URI:example.ca,excluded;IP:0.0.0.0/0.0.0.0,excluded;IP:::/0:0:0:0:0:0:0:0" >/dev/null 2>&1
[ "$NCU" = "$(openssl x509 -in "$WORK/ncu.pem" -noout -ext nameConstraints 2>/dev/null)" ] &&
  ok "URI nameConstraints matches OpenSSL's own encoding" ||
  bad "URI nameConstraints encoding differs from OpenSSL"
u create client --cn wl --san=uri:https://example.ca/app >/dev/null 2>&1 &&
  ok "a URI inside the subtree is issued" || bad "in-subtree URI refused"
openssl verify -CAfile "$WORK/pki-uri/ca/ets-root-e1.pem" \
  -untrusted "$WORK/pki-uri/ca/ca-e1.pem" "$WORK/pki-uri/ee/client/wl.crt" \
  >/dev/null 2>&1 && ok "the in-subtree URI leaf verifies" || bad "in-subtree URI verify"
u create client --cn far --san=uri:https://example.com/app >/dev/null 2>&1
[ $? -eq 4 ] && ok "a URI outside the subtree is refused (exit 4)" ||
  bad "URI outside the subtree: wrong exit status"
u create client --cn sub --san=uri:https://sub.example.ca/app >/dev/null 2>&1
[ $? -eq 4 ] && ok "a host below a bare entry is refused (exit 4)" ||
  bad "host below a bare entry: wrong exit status"
u create client --cn dn --san=dns:a.example.ca >/dev/null 2>&1 &&
  bad "DNS SAN under a URI-only CA issued" ||
  ok "DNS SAN under a URI-only CA refused"

# A mailbox outside the permitted subtree is refused before signing.
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/o.key" -out "$WORK/o.csr" -subj "/CN=o@elsewhere.ca" \
  -addext "subjectAltName=email:o@elsewhere.ca" >/dev/null 2>&1
m enroll --id o@elsewhere.ca >/dev/null 2>&1
ON="$(m get nonce --id o@elsewhere.ca 2>/dev/null)"
OERR="$(m sign email --id o@elsewhere.ca --nonce "$ON" --csr "$WORK/o.csr" 2>&1 >/dev/null)"
[ $? -eq 4 ] && ok "a mailbox outside the subtree is refused (exit 4)" ||
  bad "mailbox outside the subtree: wrong exit status"
m sign email --id p@multi.ca --nonce bogus --csr "$WORK/p.csr" >/dev/null 2>&1
[ $? -eq 1 ] && ok "a bad nonce exits 1" || bad "bad nonce: wrong exit status"
printf '%s' "$OERR" | grep -q "email:o@elsewhere.ca" &&
  ok "the refusal names the mailbox" || bad "refusal text: $OERR"
# ...while the one inside it still verifies.
openssl verify -purpose smimesign -CAfile "$MPKI/ca/ets-root-e1.pem" \
  -untrusted "$MPKI/ca/email-e1.pem" "$WORK/p.crt" >/dev/null 2>&1 &&
  ok "a mailbox inside the subtree still verifies" ||
  bad "in-subtree mailbox rejected"

# The mailbox is the identity: the CN must be one of the rfc822Names.
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/q.key" -out "$WORK/q.csr" -subj "/CN=q@multi.ca" \
  -addext "subjectAltName=email:other@multi.ca" >/dev/null 2>&1
m enroll --id q@multi.ca >/dev/null 2>&1
QN="$(m get nonce --id q@multi.ca 2>/dev/null)"
m sign email --id q@multi.ca --nonce "$QN" --csr "$WORK/q.csr" >/dev/null 2>&1 &&
  bad "email CSR with a mismatched SAN accepted" ||
  ok "email requires an rfc822Name equal to the CN"
openssl req -new -key "$WORK/q.key" -out "$WORK/wq.csr" -subj "/CN=q@multi.ca" \
  -addext "subjectAltName=email:q@multi.ca,DNS:*.in.multi.ca" >/dev/null 2>&1
WERR="$(m sign email --id q@multi.ca --nonce "$QN" --csr "$WORK/wq.csr" 2>&1 >/dev/null)"
[ $? -eq 4 ] && printf '%s' "$WERR" | grep -q "carries no wildcard" &&
  ok "an email CSR with a wildcard is refused (exit 4)" ||
  bad "email CSR with a wildcard: $WERR"

# =========================================================================
# The svid profile: X509-SVIDs under a CA bound to its trust domains.
# =========================================================================
cat >>"$MCFG" <<'EOF'

[ca.spiffe]
profiles = ["svid"]
cn = "SVID CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "svid-e"
policies = { svid = ["1.3.6.1.4.1.32473.1.4"] }

[ca.spiffe.ee]
key_algorithm = "ecdsa-p256"
valid_days = 30
EOF
# The trust domains are part of the CA certificate, so the ceremony does
# not run without them.
SERR="$(m add signing-ca --purpose spiffe 2>&1 >/dev/null)"
[ $? -ne 0 ] && printf '%s' "$SERR" |
  grep -q "permitted_uri: required by the 'svid' profile" &&
  ok "an svid CA without permitted_uri is refused at add" ||
  bad "svid CA without permitted_uri: $SERR"
sed 's/^slug_prefix = "svid-e"$/&\npermitted_uri = ["multi.ca"]/' "$MCFG" \
  >"$WORK/multi-svid.toml" && cp "$WORK/multi-svid.toml" "$MCFG"
m add signing-ca --purpose spiffe >/dev/null 2>&1 &&
  ok "add signing-ca --purpose spiffe" || bad "add svid CA"
openssl x509 -in "$MPKI/ca/svid-e1.pem" -noout -ext nameConstraints 2>/dev/null |
  grep -q "URI:multi.ca" &&
  ok "the svid CA certificate names its trust domain" || bad "svid CA nameConstraints"

m create svid --cn web --san=uri:spiffe://multi.ca/ns/prod/sa/web >/dev/null 2>&1 &&
  ok "create svid" || bad "create svid"
SVID="$MPKI/ee/svid/web.crt"
openssl x509 -in "$SVID" -noout -ext extendedKeyUsage 2>/dev/null |
  grep "Web Server" | grep -q "Web Client" &&
  ok "svid EKU is serverAuth and clientAuth (X509-SVID 4.4)" || bad "svid EKU"
KU="$(openssl x509 -in "$SVID" -noout -ext keyUsage 2>/dev/null)"
printf '%s' "$KU" | grep -q "critical" &&
  [ "$(printf '%s' "$KU" | tail -1 | tr -d ' ')" = "DigitalSignature" ] &&
  ok "svid KU is critical, digitalSignature alone (X509-SVID 4.3)" || bad "svid KU: $KU"
[ "$(openssl x509 -in "$SVID" -noout -ext subjectAltName 2>/dev/null | tail -1 | tr -d ' ')" = \
  "URI:spiffe://multi.ca/ns/prod/sa/web" ] &&
  ok "the SPIFFE ID is the only SAN" || bad "svid SAN"
openssl x509 -in "$SVID" -noout -ext certificatePolicies 2>/dev/null |
  grep -q "1.3.6.1.4.1.32473.1.4" && ok "svid policy OID .1.4" || bad "svid policy OID"
for p in sslserver sslclient; do
  openssl verify -purpose "$p" -CAfile "$MPKI/ca/ets-root-e1.pem" \
    -untrusted "$MPKI/ca/svid-e1.pem" "$SVID" >/dev/null 2>&1 &&
    ok "svid leaf verifies for $p" || bad "svid $p verify"
done

m create svid --cn far --san=uri:spiffe://other.ca/wl >/dev/null 2>&1
[ $? -eq 4 ] && ok "an SVID for a foreign trust domain is refused (exit 4)" ||
  bad "foreign trust domain: wrong exit status"
m create svid --cn td --san=uri:spiffe://multi.ca >/dev/null 2>&1 &&
  bad "leaf SVID without a path issued" ||
  ok "a leaf SVID needs a path (X509-SVID 3.1)"
m create svid --cn plain --san=dns:a.multi.ca >/dev/null 2>&1 &&
  bad "svid issued without a SPIFFE ID" || ok "svid requires a SPIFFE ID"
WERR="$(m create svid --cn wsv --san=uri:spiffe://multi.ca/wsv \
  --san='dns:*.in.multi.ca' 2>&1 >/dev/null)"
[ $? -eq 4 ] && printf '%s' "$WERR" | grep -q "carries no wildcard" &&
  ok "a wildcard under svid is refused (exit 4)" || bad "wildcard under svid: $WERR"
m create svid --cn web2 --san=uri:https://multi.ca/app >/dev/null 2>&1 &&
  bad "svid issued for an https URI" || ok "svid refuses another scheme"
UERR="$(m create svid --cn us --san=uri:spiffe://mul_ti.ca/wl 2>&1 >/dev/null)"
printf '%s' "$UERR" | grep -q "DNS host name" &&
  ok "a trust domain that is not a DNS name is refused with its reason" ||
  bad "underscore trust domain: $UERR"
m create svid --cn upper --san=uri:spiffe://MULTI.ca/wl >/dev/null 2>&1 &&
  bad "uppercase SPIFFE trust domain accepted" ||
  ok "uppercase SPIFFE trust domain rejected"
m create svid --cn slash --san=uri:spiffe://multi.ca/wl/ >/dev/null 2>&1 &&
  bad "SPIFFE trailing slash accepted" || ok "SPIFFE trailing slash rejected"

# The CSR path: same rules, and the subject CN is the handle.
openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$WORK/job.key" -out "$WORK/job.csr" -subj "/CN=job" \
  -addext "subjectAltName=URI:spiffe://multi.ca/job" >/dev/null 2>&1
JN="$(m get nonce --id p@multi.ca 2>/dev/null)"
m sign svid --id p@multi.ca --nonce "$JN" --csr "$WORK/job.csr" >/dev/null 2>&1 &&
  ok "sign svid from a CSR" || bad "sign svid"
m get svid --cn job 2>/dev/null | openssl x509 -noout -ext subjectAltName 2>/dev/null |
  grep -q "URI:spiffe://multi.ca/job" && ok "get svid" || bad "get svid"
openssl req -new -key "$WORK/job.key" -out "$WORK/nouri.csr" -subj "/CN=nouri" \
  >/dev/null 2>&1
JN2="$(m get nonce --id p@multi.ca 2>/dev/null)"
m sign svid --id p@multi.ca --nonce "$JN2" --csr "$WORK/nouri.csr" >/dev/null 2>&1 &&
  bad "svid CSR without a SPIFFE ID signed" ||
  ok "an svid CSR needs a SPIFFE ID"
openssl req -new -key "$WORK/job.key" -out "$WORK/badsid.csr" -subj "/CN=bs" \
  -addext "subjectAltName=URI:spiffe://multi.ca/wl/" >/dev/null 2>&1
m sign svid --id p@multi.ca --nonce "$JN2" --csr "$WORK/badsid.csr" >/dev/null 2>&1 &&
  bad "CSR with malformed SPIFFE ID accepted" ||
  ok "CSR with malformed SPIFFE ID rejected"
m list --last --tsv 2>/dev/null | grep "^web" | grep -q "svid" &&
  ok "list shows the svid kind" || bad "list svid"
m revoke svid --cn web --reason superseded >/dev/null 2>&1 &&
  ok "revoke svid" || bad "revoke svid"

echo
echo "e2e: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
