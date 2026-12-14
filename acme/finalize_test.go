// Copyright 2026 p7cq <707c71@gmail.com>
// SPDX-License-Identifier: Apache-2.0

package main

import (
	"crypto/ecdsa"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/asn1"
	"encoding/base64"
	"encoding/json"
	"encoding/pem"
	"fmt"
	"math/big"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

// stub mimics the yca CLI pipeline (get nonce / sign / get server / get
// ca / revoke) with a REAL issuer+leaf pair, so the exec plumbing AND the
// leaf-derived metadata (serial, ARI id) are testable without a CA store.
type stub struct {
	bin     string
	leaf    *x509.Certificate
	leafKey *ecdsa.PrivateKey
	leafPEM string
	caPEM   string
	args    string // file collecting one line per invocation
}

func newStub(t *testing.T, cn string) *stub {
	t.Helper()
	dir := t.TempDir()
	caKey, _ := generateKey()
	caTmpl := &x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "stub CA"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(90 * 24 * time.Hour),
		IsCA:         true, BasicConstraintsValid: true,
		SubjectKeyId: []byte{1, 2, 3, 4},
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl,
		caKey.Public(), caKey)
	if err != nil {
		t.Fatal(err)
	}
	caCert, _ := x509.ParseCertificate(caDER)

	leafKey, _ := generateKey()
	serial, _ := rand.Int(rand.Reader, big.NewInt(1).Lsh(big.NewInt(1), 127))
	leafTmpl := &x509.Certificate{
		SerialNumber: serial,
		Subject:      pkix.Name{CommonName: cn},
		DNSNames:     []string{cn},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(90 * 24 * time.Hour),
	}
	leafDER, err := x509.CreateCertificate(rand.Reader, leafTmpl, caCert,
		leafKey.Public(), caKey)
	if err != nil {
		t.Fatal(err)
	}
	leaf, _ := x509.ParseCertificate(leafDER)

	pemOf := func(der []byte) string {
		return string(pem.EncodeToMemory(
			&pem.Block{Type: "CERTIFICATE", Bytes: der}))
	}
	s := &stub{
		bin:     filepath.Join(dir, "yca-stub"),
		leaf:    leaf,
		leafKey: leafKey,
		leafPEM: pemOf(leafDER),
		caPEM:   pemOf(caDER),
		args:    filepath.Join(dir, "args.log"),
	}
	if err := os.WriteFile(filepath.Join(dir, "leaf.pem"),
		[]byte(s.leafPEM), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "ca.pem"),
		[]byte(s.caPEM), 0o644); err != nil {
		t.Fatal(err)
	}
	script := `#!/bin/sh
dir="$(dirname "$0")"
echo "$@" >> "$dir/args.log"
case "$1" in
  --version) echo "yca version 0.0.0-stub"; exit 0;;
  get)
    case "$2" in
      nonce)  echo "deadbeefdeadbeef"; exit 0;;
      server)
        # --chain appends the issuers, the way the real get does.
        cat "$dir/leaf.pem"
        case " $* " in *" --chain "*) cat "$dir/ca.pem";; esac
        exit 0;;
      ca)     cat "$dir/ca.pem"; exit 0;;
    esac;;
  sign)
    cat > /dev/null              # consume the CSR from stdin
    echo "` + cn + `"; exit 0;;  # the CN, like the real sign does
  revoke)
    # Second revoke of anything: behave like the CA (already revoked).
    if [ -f "$dir/revoked" ]; then
      echo "no active server certificate with serial x" >&2; exit 1
    fi
    touch "$dir/revoked"; exit 0;;
esac
echo "stub: unexpected args: $*" >&2
exit 1
`
	if err := os.WriteFile(s.bin, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return s
}

// stubYca keeps the old shape used by the finalize tests.
func stubYca(t *testing.T) string { return newStub(t, "localhost").bin }

// refusingYca refuses to sign with one of the CA's policy exit statuses
// (ycaExitRenewalWindow, ycaExitConstraints); the status alone tells
// finalize why.
func refusingYca(t *testing.T, status int) string {
	t.Helper()
	script := fmt.Sprintf(`#!/bin/sh
case "$1" in
  --version) echo "yca version 0.0.0-stub"; exit 0;;
  get) [ "$2" = nonce ] && { echo "deadbeef"; exit 0; };;
esac
echo "refused" >&2
exit %d
`, status)
	path := filepath.Join(t.TempDir(), "yca-fail")
	if err := os.WriteFile(path, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return path
}

// otherFailingYca fails with the generic status, exercising the
// serverInternal fallback. Its stderr mentions the renewal window: the
// text must not be what finalize goes by.
func otherFailingYca(t *testing.T) string {
	t.Helper()
	script := `#!/bin/sh
case "$1" in
  --version) echo "yca version 0.0.0-stub"; exit 0;;
  get) [ "$2" = nonce ] && { echo "deadbeef"; exit 0; };;
esac
echo "signing key missing from store (renewal window)" >&2
exit 1
`
	path := filepath.Join(t.TempDir(), "yca-fail-other")
	if err := os.WriteFile(path, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return path
}

// csrFor builds a real (signed) CSR for the given DNS names.
func csrFor(t *testing.T, cn string, dns []string) []byte {
	t.Helper()
	key, err := generateKey()
	if err != nil {
		t.Fatal(err)
	}
	tmpl := &x509.CertificateRequest{DNSNames: dns}
	if cn != "" {
		tmpl.Subject = pkix.Name{CommonName: cn}
	}
	der, err := x509.CreateCertificateRequest(rand.Reader, tmpl, key)
	if err != nil {
		t.Fatal(err)
	}
	return der
}

func finalizeBody(t *testing.T, der []byte) []byte {
	t.Helper()
	body, err := json.Marshal(map[string]string{
		"csr": base64.RawURLEncoding.EncodeToString(der)})
	if err != nil {
		t.Fatal(err)
	}
	return body
}

func TestFinalizeIssues(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	st := newStub(t, "localhost")
	e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
	orderPath := runChallenge(t, e, false)

	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusOK || v["status"] != "valid" {
		t.Fatalf("finalize: %d %v", resp.StatusCode, v)
	}

	// The certificate URL serves the chain: EE first, then the issuer.
	certURL, _ := v["certificate"].(string)
	if certURL == "" {
		t.Fatal("no certificate URL on the valid order")
	}
	resp, body := e.post(e.path(certURL), nil, e.kid, "")
	if resp.Header.Get("Content-Type") != "application/pem-certificate-chain" {
		t.Fatalf("cert content-type: %q", resp.Header.Get("Content-Type"))
	}
	chain := body["pem"].(string)
	if !strings.Contains(chain, strings.TrimSpace(st.leafPEM)) ||
		!strings.Contains(chain, strings.TrimSpace(st.caPEM)) ||
		strings.Index(chain, strings.TrimSpace(st.leafPEM)) >
			strings.Index(chain, strings.TrimSpace(st.caPEM)) {
		t.Fatalf("chain wrong or out of order:\n%s", chain)
	}
}

// The --valid deployment flag is forwarded to `yca sign` verbatim; when
// empty no flag is passed and the CA's own policy applies.
func TestRunnerForwardsValid(t *testing.T) {
	st := newStub(t, "localhost")
	csr := csrFor(t, "", []string{"localhost"})

	y := newYcaRunner(st.bin, "", "", "acme", "90d")
	if _, _, err := y.issue(csr); err != nil {
		t.Fatal(err)
	}
	y = newYcaRunner(st.bin, "", "", "acme", "")
	if _, _, err := y.issue(csr); err != nil {
		t.Fatal(err)
	}

	args, _ := os.ReadFile(st.args)
	var signs []string
	for l := range strings.SplitSeq(strings.TrimSpace(string(args)), "\n") {
		if strings.Contains(l, "sign server") {
			signs = append(signs, l)
		}
	}
	if len(signs) != 2 || !strings.Contains(signs[0], "--valid 90d") ||
		strings.Contains(signs[1], "--valid") {
		t.Fatalf("sign invocations: %q", signs)
	}
}

func TestFinalizeNameMismatch(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(stubYca(t), "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))

	cases := [][]string{
		{"other.test.ca"},              // different name
		{"localhost", "extra.test.ca"}, // superset
		{},                             // empty
	}
	for _, dns := range cases {
		resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", dns)), e.kid, "")
		if problemType(v) != "badCSR" {
			t.Errorf("CSR %v: got %d %v, want badCSR", dns, resp.StatusCode, v)
		}
	}
	// CN counting as a name: CN=localhost with no SANs is exactly the set.
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "localhost", nil)), e.kid, "")
	if resp.StatusCode != http.StatusOK || v["status"] != "valid" {
		t.Fatalf("CN-only CSR: %d %v", resp.StatusCode, v)
	}
}

// SANs other than dNSName never passed a challenge; the CA honors email
// and IP SANs from CSRs, so finalize must refuse them outright.
func TestFinalizeRejectsNonDNSSANs(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(stubYca(t), "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))

	key, err := generateKey()
	if err != nil {
		t.Fatal(err)
	}
	cases := map[string]x509.CertificateRequest{
		"ip":    {DNSNames: []string{"localhost"}, IPAddresses: []net.IP{net.IPv4(10, 0, 0, 1)}},
		"email": {DNSNames: []string{"localhost"}, EmailAddresses: []string{"a@test.ca"}},
		"uri": {DNSNames: []string{"localhost"},
			URIs: []*url.URL{{Scheme: "spiffe", Host: "td", Path: "/wl"}}},
	}
	for name, tmpl := range cases {
		der, err := x509.CreateCertificateRequest(rand.Reader, &tmpl, key)
		if err != nil {
			t.Fatal(err)
		}
		resp, v := e.post(fin, finalizeBody(t, der), e.kid, "")
		if problemType(v) != "badCSR" {
			t.Errorf("%s SAN: got %d %v, want badCSR", name, resp.StatusCode, v)
		}
	}
}

func TestFinalizeBeforeReady(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(stubYca(t), "", "", "acme", "")
	order, _ := e.order("localhost") // pending, never validated
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusForbidden || problemType(v) != "orderNotReady" {
		t.Fatalf("finalize on pending order: %d %v", resp.StatusCode, v)
	}
}

func TestFinalizeRenewalWindowBlocked(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(refusingYca(t, ycaExitRenewalWindow), "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusForbidden || problemType(v) != "rejectedIdentifier" {
		t.Fatalf("renewal-window-blocked issuance: %d %v", resp.StatusCode, v)
	}
	_, o := e.post(orderPath, nil, e.kid, "")
	if o["status"] != "invalid" {
		t.Fatalf("order after blocked issuance: %v", o)
	}
}

// badCSRYca is a yca that refuses every CSR with the bad-CSR status and
// `stderr` as its last words.
func badCSRYca(t *testing.T, stderr string) string {
	t.Helper()
	script := fmt.Sprintf(`#!/bin/sh
case "$1" in
  --version) echo "yca version 0.0.0-stub"; exit 0;;
  get) [ "$2" = nonce ] && { echo "deadbeef"; exit 0; };;
esac
cat >&2 <<'STDERR'
%s
STDERR
exit %d
`, stderr, ycaExitBadCSR)
	path := filepath.Join(t.TempDir(), "yca-badcsr")
	if err := os.WriteFile(path, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return path
}

func TestFinalizeBadCSRFromTheCA(t *testing.T) {
	for _, c := range []struct{ stderr, detail string }{
		// The CA names what it accepts: the client gets that sentence,
		// and not the unrelated warning printed before it.
		{"config: yca.toml differs from the store; see 'yca config diff'\n" +
			"CSR key algorithm ecdsa-p521 is not accepted (accepted: ecdsa-p256,ecdsa-p384)",
			"CSR key algorithm ecdsa-p521 is not accepted (accepted: ecdsa-p256,ecdsa-p384)"},
		// A parser's complaint stays in the log.
		{"invalid CSR (parse or signature): decoding failed at offset 17",
			"the CA could not parse the CSR or verify its signature"},
	} {
		e := newTestEnv(t)
		e.register()
		e.s.yca = newYcaRunner(badCSRYca(t, c.stderr), "", "", "acme", "")
		orderPath := runChallenge(t, e, false)
		_, order := e.post(orderPath, nil, e.kid, "")
		fin := e.path(order["finalize"].(string))
		resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
			e.kid, "")
		if resp.StatusCode != http.StatusBadRequest || problemType(v) != "badCSR" {
			t.Fatalf("CSR refused by the CA: %d %v", resp.StatusCode, v)
		}
		if d, _ := v["detail"].(string); d != c.detail {
			t.Fatalf("badCSR detail: got %q, want %q", d, c.detail)
		}
		_, o := e.post(orderPath, nil, e.kid, "")
		if o["status"] != "invalid" {
			t.Fatalf("order after a refused CSR: %v", o)
		}
	}
}

func TestFinalizeNameConstraintsBlocked(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(refusingYca(t, ycaExitConstraints), "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusForbidden || problemType(v) != "rejectedIdentifier" {
		t.Fatalf("constraint-blocked issuance: %d %v", resp.StatusCode, v)
	}
	if d, _ := v["detail"].(string); !strings.Contains(d,
		"(name constraints, policy or extended key usage)") {
		t.Fatalf("constraint-blocked detail: %v", v)
	}
	_, o := e.post(orderPath, nil, e.kid, "")
	if o["status"] != "invalid" {
		t.Fatalf("order after blocked issuance: %v", o)
	}
}

func TestFinalizeIssuanceFailure(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	e.s.yca = newYcaRunner(otherFailingYca(t), "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusInternalServerError {
		t.Fatalf("failing issuance: %d %v", resp.StatusCode, v)
	}
	_, o := e.post(orderPath, nil, e.kid, "")
	if o["status"] != "invalid" {
		t.Fatalf("order after failed issuance: %v", o)
	}
}

// An order past its expiry must not issue, even while it still reads
// "ready" (GC keeps expired orders around for a grace period).
func TestFinalizeExpiredOrder(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	st := newStub(t, "localhost")
	e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	id := strings.TrimPrefix(orderPath, "/acme/order/")
	if _, err := e.s.db.sql.Exec("UPDATE orders SET expires = ? WHERE id = ?",
		time.Now().Add(-time.Minute).Unix(), id); err != nil {
		t.Fatal(err)
	}

	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))
	resp, v := e.post(fin, finalizeBody(t, csrFor(t, "", []string{"localhost"})),
		e.kid, "")
	if resp.StatusCode != http.StatusForbidden || problemType(v) != "orderNotReady" {
		t.Fatalf("finalize on expired order: %d %v", resp.StatusCode, v)
	}
	if args, _ := os.ReadFile(st.args); strings.Contains(string(args), "sign ") {
		t.Fatalf("the CA was asked to sign:\n%s", args)
	}
}

// Concurrent finalizes of one ready order: exactly one issues.
func TestFinalizeConcurrent(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	st := newStub(t, "localhost")
	e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	fin := e.path(order["finalize"].(string))

	// Signed up front (each needs its own nonce), posted all at once.
	const n = 10
	bodies := make([]string, n)
	for i := range bodies {
		bodies[i] = e.sign(fin, finalizeBody(t, csrFor(t, "",
			[]string{"localhost"})), e.kid, "")
	}
	codes := make([]int, n)
	var wg sync.WaitGroup
	for i := range bodies {
		wg.Add(1)
		go func() {
			defer wg.Done()
			resp, err := http.Post(e.ts.URL+fin, "application/jose+json",
				strings.NewReader(bodies[i]))
			if err != nil {
				return
			}
			resp.Body.Close()
			codes[i] = resp.StatusCode
		}()
	}
	wg.Wait()

	ok := 0
	for _, c := range codes {
		if c == http.StatusOK {
			ok++
		}
	}
	args, _ := os.ReadFile(st.args)
	if signs := strings.Count(string(args), "sign server"); ok != 1 || signs != 1 {
		t.Fatalf("%d finalizes succeeded, %d issuances (codes %v)", ok, signs,
			codes)
	}
}

// csrWithRawCN is a CSR whose subject CN is encoded under the given ASN.1
// string tag, which x509.CreateCertificateRequest would never choose.
func csrWithRawCN(t *testing.T, tag int, cn []byte, dns []string) []byte {
	t.Helper()
	key, err := generateKey()
	if err != nil {
		t.Fatal(err)
	}
	type atv struct {
		Type  asn1.ObjectIdentifier
		Value asn1.RawValue
	}
	set, err := asn1.Marshal(atv{Type: oidCommonName,
		Value: asn1.RawValue{Tag: tag, Bytes: cn}})
	if err != nil {
		t.Fatal(err)
	}
	subject, err := asn1.Marshal([]asn1.RawValue{
		{Tag: asn1.TagSet, IsCompound: true, Bytes: set}})
	if err != nil {
		t.Fatal(err)
	}
	der, err := x509.CreateCertificateRequest(rand.Reader,
		&x509.CertificateRequest{RawSubject: subject, DNSNames: dns}, key)
	if err != nil {
		t.Fatal(err)
	}
	return der
}

// encoding/asn1 leaves a VisibleString or UniversalString CN undecoded, so
// the CSR reads as having no CN; the CA decodes both and would issue for
// a name no challenge validated.
func TestFinalizeRejectsUndecodedCN(t *testing.T) {
	ucs4 := []byte{}
	for _, c := range "other.test.ca" {
		ucs4 = append(ucs4, 0, 0, 0, byte(c))
	}
	for _, c := range []struct {
		tag int
		cn  []byte
	}{{26, []byte("other.test.ca")}, {28, ucs4}} {
		e := newTestEnv(t)
		e.register()
		st := newStub(t, "localhost")
		e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
		orderPath := runChallenge(t, e, false)
		_, order := e.post(orderPath, nil, e.kid, "")

		der := csrWithRawCN(t, c.tag, c.cn, []string{"localhost"})
		if csr, err := x509.ParseCertificateRequest(der); err != nil ||
			csr.Subject.CommonName != "" {
			t.Fatalf("tag %d: the CN is expected to read as absent: %v", c.tag, err)
		}
		resp, v := e.post(e.path(order["finalize"].(string)),
			finalizeBody(t, der), e.kid, "")
		if resp.StatusCode != http.StatusBadRequest || problemType(v) != "badCSR" {
			t.Fatalf("tag %d: finalize: %d %v", c.tag, resp.StatusCode, v)
		}
		if args, _ := os.ReadFile(st.args); strings.Contains(string(args), "sign ") {
			t.Fatalf("tag %d: the CA was asked to sign:\n%s", c.tag, args)
		}
	}
}

// Whatever the CSR checks let through, a certificate naming anything but
// the order is revoked and never served.
func TestFinalizeRevokesMismatchedCertificate(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	st := newStub(t, "other.test.ca") // the CA answers with another name
	e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")

	resp, v := e.post(e.path(order["finalize"].(string)),
		finalizeBody(t, csrFor(t, "", []string{"localhost"})), e.kid, "")
	if resp.StatusCode != http.StatusInternalServerError ||
		problemType(v) != "serverInternal" {
		t.Fatalf("finalize: %d %v", resp.StatusCode, v)
	}
	serial := strings.ToUpper(st.leaf.SerialNumber.Text(16))
	if args, _ := os.ReadFile(st.args); !strings.Contains(string(args),
		"revoke server --serial "+serial) {
		t.Fatalf("the mismatched certificate was not revoked:\n%s", args)
	}
	_, o := e.post(orderPath, nil, e.kid, "")
	if o["status"] != "invalid" || o["certificate"] != nil {
		t.Fatalf("order after a mismatched issuance: %v", o)
	}
}

// Deleting the credential is the containment step: an order already ready
// must not issue after it.
func TestFinalizeAfterEABDelete(t *testing.T) {
	e := newTestEnv(t)
	e.register()
	st := newStub(t, "localhost")
	e.s.yca = newYcaRunner(st.bin, "", "", "acme", "")
	orderPath := runChallenge(t, e, false)
	_, order := e.post(orderPath, nil, e.kid, "")
	if ok, err := e.s.db.DeleteEAB(e.eabKid); !ok || err != nil {
		t.Fatalf("delete: %v %v", ok, err)
	}

	resp, v := e.post(e.path(order["finalize"].(string)),
		finalizeBody(t, csrFor(t, "", []string{"localhost"})), e.kid, "")
	if resp.StatusCode != http.StatusForbidden || problemType(v) != "unauthorized" {
		t.Fatalf("finalize after eab delete: %d %v", resp.StatusCode, v)
	}
	if args, _ := os.ReadFile(st.args); strings.Contains(string(args), "sign ") {
		t.Fatalf("the CA was asked to sign:\n%s", args)
	}
}

// What yca says on stderr can quote a client's CSR: a newline in it must
// not start a forged line in the daemon log.
func TestYcaStderrCannotForgeLogLines(t *testing.T) {
	err := &ycaError{cmd: "sign", err: fmt.Errorf("exit status 1"),
		stderr: "server CN must be a DNS host name: 'x\norder XYZ: issued'"}
	if strings.Contains(err.Error(), "\n") {
		t.Fatalf("raw newline in %q", err.Error())
	}
}
