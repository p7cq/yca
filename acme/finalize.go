// Copyright 2026 p7cq <707c71@gmail.com>
// SPDX-License-Identifier: Apache-2.0

// finalize (RFC 8555 7.4): the CSR arrives here, and issuance execs the
// yca CLI - the single owner of the CA store. The pipeline mirrors the
// manual flow: get nonce -> sign server --csr - (DER on stdin, CN on
// stdout) -> get server --chain. One issuance at a time:
// the enrolled identity holds a single pending nonce, and the PKCS#11
// login is seconds - a mutex keeps the pipeline honest.
package main

import (
	"bytes"
	"context"
	"crypto/x509"
	"encoding/asn1"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"os/exec"
	"slices"
	"strings"
	"sync"
	"time"
)

// Exit statuses of `yca sign` for policy refusals (see app.h in the CA).
var oidCommonName = asn1.ObjectIdentifier{2, 5, 4, 3}

const (
	ycaExitRenewalWindow = 3
	ycaExitConstraints   = 4
	ycaExitBadCSR        = 6
)

// valid is passed to `yca sign --valid` verbatim when non-empty; the CA
// validates it - the daemon only requests.
type ycaRunner struct {
	bin, config, store, id, valid string
	mu                            sync.Mutex
}

func newYcaRunner(bin, config, store, id, valid string) *ycaRunner {
	return &ycaRunner{bin: bin, config: config, store: store, id: id,
		valid: valid}
}

// ycaError is a failed yca command: how it exited and what it said on
// stderr, kept apart so that finalize can quote the CA to the client.
type ycaError struct {
	cmd    string
	err    error
	stderr string
}

// stderr is quoted: it can carry text taken from a client's CSR.
func (e *ycaError) Error() string {
	return fmt.Sprintf("yca %s: %v: %q", e.cmd, e.err, e.stderr)
}

func (e *ycaError) Unwrap() error { return e.err }

// badCSRDetail is what a client learns about a CSR the CA refused: the
// CA's own sentence when it names the accepted key algorithms, a fixed one
// otherwise - a parser's complaint is not for the client.
func badCSRDetail(err error) string {
	var ye *ycaError
	if errors.As(err, &ye) {
		lines := strings.Split(ye.stderr, "\n")
		if last := lines[len(lines)-1]; strings.HasPrefix(last, "CSR key algorithm ") {
			return last
		}
	}
	return "the CA could not parse the CSR or verify its signature"
}

// run execs one yca command; stderr goes to our log on failure.
func (y *ycaRunner) run(stdin []byte, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	base := []string{}
	if y.config != "" {
		base = append(base, "--config", y.config)
	}
	if y.store != "" {
		base = append(base, "--store", y.store)
	}
	cmd := exec.CommandContext(ctx, y.bin, append(base, args...)...)
	if stdin != nil {
		cmd.Stdin = bytes.NewReader(stdin)
	}
	var out, errb bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &errb
	if err := cmd.Run(); err != nil {
		return "", &ycaError{cmd: args[0], err: err,
			stderr: strings.TrimSpace(errb.String())}
	}
	return strings.TrimSpace(out.String()), nil
}

// selfCheck verifies the binary is runnable at startup.
func (y *ycaRunner) selfCheck() error {
	out, err := y.run(nil, "--version")
	if err != nil {
		return err
	}
	log.Printf("issuing via %q (%s), enrolled id %q", y.bin, out, y.id)
	return nil
}

// issue runs the CSR through the CA and returns the PEM chain (EE first).
func (y *ycaRunner) issue(csrDER []byte) (chain, cn string, err error) {
	y.mu.Lock()
	defer y.mu.Unlock()
	nonce, err := y.run(nil, "get", "nonce", "--id", y.id)
	if err != nil {
		return "", "", err
	}
	args := []string{"sign", "server", "--id", y.id,
		"--nonce", nonce, "--csr", "-"}
	if y.valid != "" {
		args = append(args, "--valid", y.valid)
	}
	cn, err = y.run(csrDER, args...)
	if err != nil {
		return "", "", err
	}
	// The CA assembles the chain: how deep it goes is a property of the
	// hierarchy, which yca owns and this side has no business knowing.
	chain, err = y.run(nil, "get", "server", "--cn", cn, "--chain")
	if err != nil {
		return "", "", err
	}
	return chain + "\n", cn, nil
}

// revoke revokes the exact certificate by serial (uppercase hex).
func (y *ycaRunner) revoke(serialHex, reason string) error {
	y.mu.Lock()
	defer y.mu.Unlock()
	_, err := y.run(nil, "revoke", "server", "--serial", serialHex,
		"--reason", reason)
	return err
}

func (s *server) handleFinalize(w http.ResponseWriter, r *http.Request) {
	req, p := s.verifyJWS(r, false)
	if p != nil {
		s.writeProblem(w, p)
		return
	}
	order, authzs, p := s.loadOwnedOrder(req, r.PathValue("id"))
	if p != nil {
		s.writeProblem(w, p)
		return
	}
	if order.Status != "ready" {
		s.writeProblem(w, problem(http.StatusForbidden, "orderNotReady",
			"order status is "+order.Status))
		return
	}

	var payload struct {
		CSR string `json:"csr"`
	}
	if err := json.Unmarshal(req.payload, &payload); err != nil {
		s.writeProblem(w, problem(http.StatusBadRequest, "malformed",
			"finalize payload is not JSON"))
		return
	}
	der, err := base64.RawURLEncoding.DecodeString(payload.CSR)
	if err != nil {
		s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
			"csr is not base64url"))
		return
	}
	csr, err := x509.ParseCertificateRequest(der)
	if err != nil || csr.CheckSignature() != nil {
		s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
			"unparsable CSR or bad CSR signature"))
		return
	}
	// Only dNSName SANs are acceptable: the challenges validated dns
	// identifiers and nothing else, and the CA honors email/IP SANs on
	// its operator-trusted CSR path - any other SAN type here would ride
	// into the certificate unvalidated.
	if len(csr.IPAddresses) > 0 || len(csr.EmailAddresses) > 0 ||
		len(csr.URIs) > 0 {
		s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
			"CSR carries non-dns SANs"))
		return
	}
	// A CN in a string type encoding/asn1 leaves undecoded reads as absent
	// here, while the CA reads it and issues for it.
	for _, atv := range csr.Subject.Names {
		if _, ok := atv.Value.(string); !ok && atv.Type.Equal(oidCommonName) {
			s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
				"CSR CN has an unsupported string type"))
			return
		}
	}
	// The CSR must request exactly the order's identifiers (RFC 8555 7.4);
	// the CN, when present, must be one of them.
	names := lowerSet(csr.DNSNames)
	if cn := strings.ToLower(csr.Subject.CommonName); cn != "" {
		if !slices.Contains(order.Identifiers, cn) {
			s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
				"CSR CN is not among the order identifiers"))
			return
		}
		names[cn] = true
	}
	if !sameSet(names, order.Identifiers) {
		s.writeProblem(w, problem(http.StatusBadRequest, "badCSR",
			"CSR names do not match the order identifiers"))
		return
	}

	// The credential may have been deleted since the order was placed.
	for _, name := range order.Identifiers {
		if !s.allowed(req.account, name) {
			s.writeProblem(w, problem(http.StatusForbidden, "unauthorized",
				name+" is outside this account's allowed identifiers"))
			return
		}
	}

	// ready -> processing in one statement: of concurrent finalizes
	// exactly one issues, and an order past its expiry issues nothing.
	claimed, err := s.db.ClaimOrder(order.ID, time.Now())
	if err != nil {
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "order update"))
		return
	}
	if !claimed {
		s.writeProblem(w, problem(http.StatusForbidden, "orderNotReady",
			"order is no longer ready (finalized concurrently, or expired)"))
		return
	}
	chain, cn, err := s.yca.issue(der)
	if err != nil {
		// A refusal the client can act on is its own ACME problem.
		var refused *problemErr
		var ee *exec.ExitError
		if errors.As(err, &ee) {
			switch ee.ExitCode() {
			case ycaExitRenewalWindow:
				refused = problem(http.StatusForbidden, "rejectedIdentifier",
					"an active certificate already exists for this identifier; "+
						"a successor may only be issued once it is within the CA's renewal window")
			case ycaExitConstraints:
				refused = problem(http.StatusForbidden, "rejectedIdentifier",
					"the issuing CA certificate does not cover this request "+
						"(name constraints, policy or extended key usage)")
			case ycaExitBadCSR:
				refused = problem(http.StatusBadRequest, "badCSR", badCSRDetail(err))
			}
		}
		if refused != nil {
			log.Printf("order %s: issuance blocked: %v", order.ID, err)
			perr, _ := json.Marshal(refused)
			_ = s.db.SetOrderStatus(order.ID, "invalid", "", string(perr))
			s.writeProblem(w, refused)
			return
		}
		log.Printf("order %s: issuance failed: %v", order.ID, err)
		perr, _ := json.Marshal(problem(http.StatusInternalServerError,
			"serverInternal", "issuance failed"))
		_ = s.db.SetOrderStatus(order.ID, "invalid", "", string(perr))
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "issuance failed"))
		return
	}
	cert := &Cert{
		ID:        newID(),
		OrderID:   order.ID,
		AccountID: req.account.ID,
		CN:        cn,
		ChainPEM:  chain,
	}
	if err := certMeta(cert); err != nil {
		log.Printf("order %s: issued chain unparsable: %v", order.ID, err)
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "issued chain unparsable"))
		return
	}
	// The safety net behind the CSR checks: what the CA read out of the CSR
	// is what counts, and it must be the order.
	if leaf, _ := leafOf(chain); !sameSet(lowerSet(leaf.DNSNames), order.Identifiers) {
		log.Printf("order %s: issued certificate %s names %q, not the order; revoking",
			order.ID, cert.Serial, leaf.DNSNames)
		if err := s.yca.revoke(cert.Serial, "unspecified"); err != nil {
			log.Printf("order %s: revoking %s: %v", order.ID, cert.Serial, err)
		}
		perr, _ := json.Marshal(problem(http.StatusInternalServerError,
			"serverInternal", "issuance failed"))
		_ = s.db.SetOrderStatus(order.ID, "invalid", "", string(perr))
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "issuance failed"))
		return
	}
	if err := s.db.InsertCert(cert); err != nil {
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "certificate store"))
		return
	}
	_ = s.db.SetOrderStatus(order.ID, "valid", cert.ID, "")
	log.Printf("order %s: issued CN %q (cert %s)", order.ID, cn, cert.ID)

	order, _ = s.db.OrderByID(order.ID)
	w.Header().Set("Location", s.url("/acme/order/"+order.ID))
	s.writeJSON(w, http.StatusOK, s.orderJSON(order, authzs))
}

func (s *server) handleCert(w http.ResponseWriter, r *http.Request) {
	req, p := s.verifyJWS(r, false)
	if p != nil {
		s.writeProblem(w, p)
		return
	}
	cert, err := s.db.CertByID(r.PathValue("id"))
	if err != nil {
		s.writeProblem(w, problem(http.StatusInternalServerError,
			"serverInternal", "certificate lookup"))
		return
	}
	if cert == nil || cert.AccountID != req.account.ID {
		s.writeProblem(w, problem(http.StatusNotFound, "malformed",
			"no such certificate"))
		return
	}
	nonce, err := s.db.IssueNonce()
	if err != nil {
		http.Error(w, "internal error", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Replay-Nonce", nonce)
	w.Header().Set("Content-Type", "application/pem-certificate-chain")
	_, _ = w.Write([]byte(cert.ChainPEM))
}

func lowerSet(names []string) map[string]bool {
	set := map[string]bool{}
	for _, n := range names {
		set[strings.ToLower(n)] = true
	}
	return set
}

func sameSet(got map[string]bool, want []string) bool {
	if len(got) != len(want) {
		return false
	}
	for _, w := range want {
		if !got[w] {
			return false
		}
	}
	return true
}
