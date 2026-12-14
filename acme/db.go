// Copyright 2026 p7cq <707c71@gmail.com>
// SPDX-License-Identifier: Apache-2.0

// ACME protocol state, owned by this frontend alone (see the package doc
// in main.go).
package main

import (
	"crypto/rand"
	"database/sql"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	_ "github.com/mattn/go-sqlite3"
)

const schema = `
CREATE TABLE IF NOT EXISTS nonces (
  value TEXT PRIMARY KEY, created INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS eab_creds (
  kid TEXT PRIMARY KEY, hmac TEXT NOT NULL, allow TEXT NOT NULL,
  created INTEGER NOT NULL, account_id TEXT NOT NULL DEFAULT '',
  reusable INTEGER NOT NULL DEFAULT 0, expires INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS accounts (
  id TEXT PRIMARY KEY, thumbprint TEXT NOT NULL UNIQUE, jwk TEXT NOT NULL,
  eab_kid TEXT NOT NULL, status TEXT NOT NULL, created INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS orders (
  id TEXT PRIMARY KEY, account_id TEXT NOT NULL, status TEXT NOT NULL,
  identifiers TEXT NOT NULL, expires INTEGER NOT NULL,
  cert_id TEXT NOT NULL DEFAULT '', error TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS authzs (
  id TEXT PRIMARY KEY, order_id TEXT NOT NULL, account_id TEXT NOT NULL,
  identifier TEXT NOT NULL, status TEXT NOT NULL, expires INTEGER NOT NULL,
  wildcard INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS challenges (
  id TEXT PRIMARY KEY, authz_id TEXT NOT NULL, type TEXT NOT NULL,
  token TEXT NOT NULL, status TEXT NOT NULL,
  validated INTEGER NOT NULL DEFAULT 0, error TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS certs (
  id TEXT PRIMARY KEY, order_id TEXT NOT NULL, account_id TEXT NOT NULL,
  cn TEXT NOT NULL, chain_pem TEXT NOT NULL, issued INTEGER NOT NULL,
  serial TEXT NOT NULL DEFAULT '', ari_id TEXT NOT NULL DEFAULT '',
  nb INTEGER NOT NULL DEFAULT 0, na INTEGER NOT NULL DEFAULT 0,
  revoked INTEGER NOT NULL DEFAULT 0, revoked_reason TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS ari_accel (
  issuer_cn TEXT PRIMARY KEY, window_secs INTEGER NOT NULL,
  created INTEGER NOT NULL);
`

// nonceTTL bounds replay-nonce (and pending object) lifetimes; expired
// nonces are garbage-collected opportunistically on issue.
const nonceTTL = 30 * time.Minute

// maxNonces caps the live nonces: new-nonce is unauthenticated, so without
// a cap a flood grows the table (and the disk) for the whole nonceTTL.
// Past it the oldest are dropped; a client whose nonce went that way gets
// badNonce and retries with the fresh one it carries (RFC 8555 6.5).
const maxNonces = 10000

type DB struct{ sql *sql.DB }

func OpenDB(path string) (*DB, error) {
	h, err := sql.Open("sqlite3", path+"?_busy_timeout=5000")
	if err != nil {
		return nil, err
	}
	h.SetMaxOpenConns(1) // single writer; the daemon is the only client
	if _, err := h.Exec(schema); err != nil {
		return nil, fmt.Errorf("schema: %w", err)
	}
	d := &DB{sql: h}
	// Self-heal for databases created by earlier versions (CREATE TABLE IF
	// NOT EXISTS does not grow existing tables), like the CA's cert_index.
	for _, m := range []struct{ table, column, ddl string }{
		{"eab_creds", "account_id", "TEXT NOT NULL DEFAULT ''"},
		{"eab_creds", "reusable", "INTEGER NOT NULL DEFAULT 0"},
		{"eab_creds", "expires", "INTEGER NOT NULL DEFAULT 0"},
		{"authzs", "wildcard", "INTEGER NOT NULL DEFAULT 0"},
		{"certs", "serial", "TEXT NOT NULL DEFAULT ''"},
		{"certs", "ari_id", "TEXT NOT NULL DEFAULT ''"},
		{"certs", "nb", "INTEGER NOT NULL DEFAULT 0"},
		{"certs", "na", "INTEGER NOT NULL DEFAULT 0"},
		{"certs", "revoked", "INTEGER NOT NULL DEFAULT 0"},
		{"certs", "revoked_reason", "TEXT NOT NULL DEFAULT ''"},
	} {
		if err := d.ensureColumn(m.table, m.column, m.ddl); err != nil {
			return nil, err
		}
	}
	return d, nil
}

func (d *DB) ensureColumn(table, column, ddl string) error {
	rows, err := d.sql.Query("PRAGMA table_info(" + table + ")")
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var cid int
		var name, ctype string
		var notnull, pk int
		var dflt any
		if err := rows.Scan(&cid, &name, &ctype, &notnull, &dflt, &pk); err != nil {
			return err
		}
		if name == column {
			return nil
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	_, err = d.sql.Exec(fmt.Sprintf("ALTER TABLE %s ADD COLUMN %s %s",
		table, column, ddl))
	return err
}

func (d *DB) Close() error { return d.sql.Close() }

// newID returns a random URL-safe identifier, also used for challenge
// tokens, which RFC 8555 8.3 requires to carry at least 128 bits of
// entropy and to stay inside the base64url alphabet.
//
// That alphabet includes '-', and an identifier starting with one reads
// as an option to every command-line tool it is pasted into, so those are
// drawn again. Rejecting one of 64 leading characters costs 0.023 bits,
// which is why the draw is 17 bytes rather than 16: from 136 bits the
// constraint is free, whereas 16 bytes sit exactly on the RFC's floor and
// any constraint would put the token under it. Re-drawing (rather than
// substituting a fixed character) keeps the result uniform, and avoids
// the modulo bias a naive pick from a 63-character subset would add.
func newID() string {
	for {
		raw := make([]byte, 17)
		if _, err := rand.Read(raw); err != nil {
			panic(err) // crypto/rand failure is not a recoverable state
		}
		if id := base64.RawURLEncoding.EncodeToString(raw); id[0] != '-' {
			return id
		}
	}
}

// --- nonces ---

func (d *DB) IssueNonce() (string, error) {
	n := newID()
	if _, err := d.sql.Exec("DELETE FROM nonces WHERE created < ?",
		time.Now().Add(-nonceTTL).Unix()); err != nil {
		return "", err
	}
	// Newest by rowid (insertion order): an indexed range delete, not a
	// scan or a sort.
	if _, err := d.sql.Exec("DELETE FROM nonces WHERE rowid <= "+
		"(SELECT MAX(rowid) FROM nonces) - ?", maxNonces-1); err != nil {
		return "", err
	}
	_, err := d.sql.Exec("INSERT INTO nonces (value, created) VALUES (?, ?)",
		n, time.Now().Unix())
	return n, err
}

// ConsumeNonce returns true when the nonce existed (single use).
func (d *DB) ConsumeNonce(n string) (bool, error) {
	res, err := d.sql.Exec("DELETE FROM nonces WHERE value = ?", n)
	if err != nil {
		return false, err
	}
	c, err := res.RowsAffected()
	return c > 0, err
}

// --- EAB credentials ---

type EABCred struct {
	KID   string
	HMAC  []byte   // raw key (stored base64url); not loaded by ListEAB
	Allow []string // identifier suffix patterns, e.g. "*.example.ca"
	// Reusable credentials register any number of accounts; the others
	// bind the first one registered, recorded in AccountID.
	Reusable  bool
	AccountID string
	// Expires ends registration with the credential (zero: never).
	// Accounts registered before keep ordering.
	Expires time.Time
}

func (d *DB) InsertEAB(kid string, hmac []byte, allow string, reusable bool,
	expires time.Time) error {
	var exp int64
	if !expires.IsZero() {
		exp = expires.Unix()
	}
	_, err := d.sql.Exec(
		"INSERT INTO eab_creds (kid, hmac, allow, created, reusable, expires) "+
			"VALUES (?, ?, ?, ?, ?, ?)",
		kid, base64.RawURLEncoding.EncodeToString(hmac), allow,
		time.Now().Unix(), reusable, exp)
	return err
}

// eabCols reads the columns every EABCred carries besides the key.
const eabCols = "kid, allow, reusable, account_id, expires"

func scanEAB(row interface{ Scan(...any) error }, extra ...any) (*EABCred,
	error) {
	var c EABCred
	var allow string
	var exp int64
	if err := row.Scan(append([]any{&c.KID, &allow, &c.Reusable,
		&c.AccountID, &exp}, extra...)...); err != nil {
		return nil, err
	}
	c.Allow = splitAllow(allow)
	if exp != 0 {
		c.Expires = time.Unix(exp, 0)
	}
	return &c, nil
}

func (d *DB) GetEAB(kid string) (*EABCred, error) {
	var enc string
	c, err := scanEAB(d.sql.QueryRow(
		"SELECT "+eabCols+", hmac FROM eab_creds WHERE kid = ?", kid), &enc)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	if c.HMAC, err = base64.RawURLEncoding.DecodeString(enc); err != nil {
		return nil, err
	}
	return c, nil
}

// DeleteEAB removes a credential; accounts registered with it keep
// existing but can no longer order (allowed() denies on a missing
// credential). Returns false when no such kid exists.
func (d *DB) DeleteEAB(kid string) (bool, error) {
	res, err := d.sql.Exec("DELETE FROM eab_creds WHERE kid = ?", kid)
	if err != nil {
		return false, err
	}
	n, err := res.RowsAffected()
	return n > 0, err
}

// AccountsByEAB lists the ids of accounts registered with a credential.
func (d *DB) AccountsByEAB(kid string) ([]string, error) {
	rows, err := d.sql.Query(
		"SELECT id FROM accounts WHERE eab_kid = ? ORDER BY created", kid)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, err
		}
		out = append(out, id)
	}
	return out, rows.Err()
}

func (d *DB) ListEAB() ([]*EABCred, error) {
	rows, err := d.sql.Query(
		"SELECT " + eabCols + " FROM eab_creds ORDER BY created")
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []*EABCred
	for rows.Next() {
		c, err := scanEAB(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, c)
	}
	return out, rows.Err()
}

// --- accounts ---

type Account struct {
	ID         string
	Thumbprint string // base64url SHA-256 of the account JWK
	JWK        string // JSON
	EABKid     string
	Status     string
}

// Why InsertAccountEAB refused a credential that verified.
var (
	errEABUsed    = errors.New("EAB credential already used; request a new one")
	errEABExpired = errors.New("EAB credential expired; request a new one")
	errEABGone    = errors.New("EAB credential no longer exists")
)

// InsertAccountEAB registers a and consumes its EAB credential in one
// transaction: an unexpired reusable credential admits any number of
// accounts, an unexpired single-use one binds the first and no other. On
// refusal nothing is written and the error is one of errEAB*.
func (d *DB) InsertAccountEAB(a *Account, now time.Time) error {
	tx, err := d.sql.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback() // no-op after Commit
	res, err := tx.Exec("UPDATE eab_creds SET account_id = CASE "+
		"WHEN reusable = 1 THEN account_id ELSE ? END "+
		"WHERE kid = ? AND (reusable = 1 OR account_id = '') "+
		"AND (expires = 0 OR expires > ?)", a.ID, a.EABKid, now.Unix())
	if err != nil {
		return err
	}
	if n, err := res.RowsAffected(); err != nil {
		return err
	} else if n == 0 {
		// Refused: say why, from the row as it stands.
		var reusable bool
		var bound string
		var exp int64
		err := tx.QueryRow("SELECT reusable, account_id, expires FROM "+
			"eab_creds WHERE kid = ?", a.EABKid).Scan(&reusable, &bound, &exp)
		switch {
		case err == sql.ErrNoRows:
			return errEABGone
		case err != nil:
			return err
		case exp != 0 && exp <= now.Unix():
			return errEABExpired
		default:
			return errEABUsed
		}
	}
	if _, err := tx.Exec(
		"INSERT INTO accounts (id, thumbprint, jwk, eab_kid, status, created) "+
			"VALUES (?, ?, ?, ?, ?, ?)",
		a.ID, a.Thumbprint, a.JWK, a.EABKid, a.Status, now.Unix()); err != nil {
		return err
	}
	return tx.Commit()
}

func (d *DB) accountRow(where, arg string) (*Account, error) {
	a := &Account{}
	err := d.sql.QueryRow(
		"SELECT id, thumbprint, jwk, eab_kid, status FROM accounts WHERE "+
			where+" = ?", arg).
		Scan(&a.ID, &a.Thumbprint, &a.JWK, &a.EABKid, &a.Status)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	return a, err
}

func (d *DB) AccountByID(id string) (*Account, error) {
	return d.accountRow("id", id)
}
func (d *DB) AccountByThumbprint(tp string) (*Account, error) {
	return d.accountRow("thumbprint", tp)
}

func (d *DB) SetAccountStatus(id, status string) error {
	_, err := d.sql.Exec("UPDATE accounts SET status = ? WHERE id = ?",
		status, id)
	return err
}

// SetAccountKey performs the keyChange rollover: the account is now
// controlled by (and only by) the new key.
func (d *DB) SetAccountKey(id, jwk, thumbprint string) error {
	_, err := d.sql.Exec(
		"UPDATE accounts SET jwk = ?, thumbprint = ? WHERE id = ?",
		jwk, thumbprint, id)
	return err
}

// --- orders / authzs / challenges ---

type Order struct {
	ID          string
	AccountID   string
	Status      string // pending -> ready -> processing -> valid | invalid
	Identifiers []string
	Expires     time.Time
	CertID      string
	Error       string
}

func (d *DB) InsertOrder(o *Order) error {
	ids, _ := json.Marshal(o.Identifiers)
	_, err := d.sql.Exec(
		"INSERT INTO orders (id, account_id, status, identifiers, expires) "+
			"VALUES (?, ?, ?, ?, ?)",
		o.ID, o.AccountID, o.Status, string(ids), o.Expires.Unix())
	return err
}

func (d *DB) OrderByID(id string) (*Order, error) {
	o := &Order{}
	var ids string
	var exp int64
	err := d.sql.QueryRow(
		"SELECT id, account_id, status, identifiers, expires, cert_id, error "+
			"FROM orders WHERE id = ?", id).
		Scan(&o.ID, &o.AccountID, &o.Status, &ids, &exp, &o.CertID, &o.Error)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	if err := json.Unmarshal([]byte(ids), &o.Identifiers); err != nil {
		return nil, err
	}
	o.Expires = time.Unix(exp, 0)
	return o, nil
}

func (d *DB) SetOrderStatus(id, status, certID, problem string) error {
	_, err := d.sql.Exec(
		"UPDATE orders SET status = ?, cert_id = ?, error = ? WHERE id = ?",
		status, certID, problem, id)
	return err
}

// ClaimOrder moves a ready, unexpired order to processing in a single
// statement, so of concurrent finalizes exactly one issues. False when
// the order was not claimable.
func (d *DB) ClaimOrder(id string, now time.Time) (bool, error) {
	res, err := d.sql.Exec(
		"UPDATE orders SET status = 'processing' "+
			"WHERE id = ? AND status = 'ready' AND expires > ?",
		id, now.Unix())
	if err != nil {
		return false, err
	}
	n, err := res.RowsAffected()
	return n > 0, err
}

type Authz struct {
	ID         string
	OrderID    string
	AccountID  string
	Identifier string // base name; a wildcard authz stores it without "*."
	Status     string // pending -> valid | invalid
	Expires    time.Time
	Wildcard   bool
}

func (d *DB) InsertAuthz(a *Authz) error {
	_, err := d.sql.Exec(
		"INSERT INTO authzs (id, order_id, account_id, identifier, status, "+
			"expires, wildcard) VALUES (?, ?, ?, ?, ?, ?, ?)",
		a.ID, a.OrderID, a.AccountID, a.Identifier, a.Status, a.Expires.Unix(),
		a.Wildcard)
	return err
}

func (d *DB) AuthzByID(id string) (*Authz, error) {
	a := &Authz{}
	var exp int64
	err := d.sql.QueryRow(
		"SELECT id, order_id, account_id, identifier, status, expires, "+
			"wildcard FROM authzs WHERE id = ?", id).
		Scan(&a.ID, &a.OrderID, &a.AccountID, &a.Identifier, &a.Status, &exp,
			&a.Wildcard)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	a.Expires = time.Unix(exp, 0)
	return a, err
}

func (d *DB) AuthzsByOrder(orderID string) ([]*Authz, error) {
	rows, err := d.sql.Query(
		"SELECT id, order_id, account_id, identifier, status, expires, "+
			"wildcard FROM authzs WHERE order_id = ? ORDER BY id", orderID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []*Authz
	for rows.Next() {
		a := &Authz{}
		var exp int64
		if err := rows.Scan(&a.ID, &a.OrderID, &a.AccountID, &a.Identifier,
			&a.Status, &exp, &a.Wildcard); err != nil {
			return nil, err
		}
		a.Expires = time.Unix(exp, 0)
		out = append(out, a)
	}
	return out, rows.Err()
}

func (d *DB) SetAuthzStatus(id, status string) error {
	_, err := d.sql.Exec("UPDATE authzs SET status = ? WHERE id = ?", status, id)
	return err
}

type Challenge struct {
	ID        string
	AuthzID   string
	Type      string // http-01 | dns-01
	Token     string
	Status    string // pending -> processing -> valid | invalid
	Validated time.Time
	Error     string
}

func (d *DB) InsertChallenge(c *Challenge) error {
	_, err := d.sql.Exec(
		"INSERT INTO challenges (id, authz_id, type, token, status) "+
			"VALUES (?, ?, ?, ?, ?)",
		c.ID, c.AuthzID, c.Type, c.Token, c.Status)
	return err
}

// ClaimChallenge moves a pending challenge to processing in a single
// statement, only while its authorization is pending and no sibling
// challenge was attempted: one validation per authorization, and none
// once it is decided. False when the challenge was not claimable.
func (d *DB) ClaimChallenge(c *Challenge) (bool, error) {
	res, err := d.sql.Exec(
		"UPDATE challenges SET status = 'processing' "+
			"WHERE id = ? AND status = 'pending' "+
			"AND NOT EXISTS (SELECT 1 FROM challenges "+
			"WHERE authz_id = ? AND status <> 'pending') "+
			"AND EXISTS (SELECT 1 FROM authzs "+
			"WHERE id = ? AND status = 'pending')",
		c.ID, c.AuthzID, c.AuthzID)
	if err != nil {
		return false, err
	}
	n, err := res.RowsAffected()
	return n > 0, err
}

func (d *DB) ChallengeByID(id string) (*Challenge, error) {
	c := &Challenge{}
	var val int64
	err := d.sql.QueryRow(
		"SELECT id, authz_id, type, token, status, validated, error "+
			"FROM challenges WHERE id = ?", id).
		Scan(&c.ID, &c.AuthzID, &c.Type, &c.Token, &c.Status, &val, &c.Error)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	c.Validated = time.Unix(val, 0)
	return c, err
}

func (d *DB) ChallengesByAuthz(authzID string) ([]*Challenge, error) {
	rows, err := d.sql.Query(
		"SELECT id, authz_id, type, token, status, validated, error "+
			"FROM challenges WHERE authz_id = ?", authzID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []*Challenge
	for rows.Next() {
		c := &Challenge{}
		var val int64
		if err := rows.Scan(&c.ID, &c.AuthzID, &c.Type, &c.Token, &c.Status,
			&val, &c.Error); err != nil {
			return nil, err
		}
		c.Validated = time.Unix(val, 0)
		out = append(out, c)
	}
	return out, rows.Err()
}

func (d *DB) SetChallengeStatus(id, status, problem string) error {
	_, err := d.sql.Exec(
		"UPDATE challenges SET status = ?, error = ?, validated = ? WHERE id = ?",
		status, problem, time.Now().Unix(), id)
	return err
}

// GC deletes protocol objects whose expiry passed more than `grace` ago:
// orders and authzs (both expire 24 h after creation, RFC-visible in the
// resource), plus the challenges left without a parent authz. Issued
// certificates are NOT touched - they feed the certificate URL and ARI.
// Returns the total number of rows removed.
func (d *DB) GC(grace time.Duration) (int64, error) {
	cutoff := time.Now().Add(-grace).Unix()
	var total int64
	for _, q := range []struct {
		sql  string
		args []any
	}{
		{"DELETE FROM orders WHERE expires < ?", []any{cutoff}},
		{"DELETE FROM authzs WHERE expires < ?", []any{cutoff}},
		{"DELETE FROM challenges WHERE authz_id NOT IN (SELECT id FROM authzs)", nil},
	} {
		res, err := d.sql.Exec(q.sql, q.args...)
		if err != nil {
			return total, err
		}
		n, err := res.RowsAffected()
		if err != nil {
			return total, err
		}
		total += n
	}
	return total, nil
}

// --- certificates ---

type Cert struct {
	ID        string
	OrderID   string
	AccountID string
	CN        string
	ChainPEM  string
	Serial    string // uppercase minimal hex (the store contract's format)
	ARIID     string // RFC 9773 CertID: b64url(AKI)."."b64url(DER serial)
	NotBefore time.Time
	NotAfter  time.Time
	// Set when this frontend revoked the certificate. Zero means "no local
	// record" (see MarkCertRevoked).
	RevokedAt     time.Time
	RevokedReason string
}

func (d *DB) InsertCert(c *Cert) error {
	_, err := d.sql.Exec(
		"INSERT INTO certs (id, order_id, account_id, cn, chain_pem, issued, "+
			"serial, ari_id, nb, na) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
		c.ID, c.OrderID, c.AccountID, c.CN, c.ChainPEM, time.Now().Unix(),
		c.Serial, c.ARIID, c.NotBefore.Unix(), c.NotAfter.Unix())
	return err
}

func (d *DB) certRow(where string, args ...any) (*Cert, error) {
	c := &Cert{}
	var nb, na, revoked int64
	err := d.sql.QueryRow(
		"SELECT id, order_id, account_id, cn, chain_pem, serial, ari_id, "+
			"nb, na, revoked, revoked_reason FROM certs WHERE "+where, args...).
		Scan(&c.ID, &c.OrderID, &c.AccountID, &c.CN, &c.ChainPEM, &c.Serial,
			&c.ARIID, &nb, &na, &revoked, &c.RevokedReason)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	c.NotBefore, c.NotAfter = time.Unix(nb, 0), time.Unix(na, 0)
	if revoked != 0 {
		c.RevokedAt = time.Unix(revoked, 0)
	}
	return c, err
}

// MarkCertRevoked records a revocation the frontend performed. The CA owns
// revocation state; this is a local note, so it is only ever trusted in the
// affirmative: a row without it may still have been revoked through the CLI
// or by revoking its issuing CA.
func (d *DB) MarkCertRevoked(serial, reason string, at time.Time) error {
	_, err := d.sql.Exec(
		"UPDATE certs SET revoked = ?, revoked_reason = ? WHERE serial = ?",
		at.Unix(), reason, serial)
	return err
}

func (d *DB) CertByID(id string) (*Cert, error) {
	return d.certRow("id = ?", id)
}

func (d *DB) CertBySerial(serial string) (*Cert, error) {
	return d.certRow("serial = ?", serial)
}

// AccelWindow returns the renewal window an operator set for certificates
// issued by `issuerCN`, and whether one is set at all. Zero rows is the
// normal state: acceleration is an incident response, not a policy.
func (d *DB) AccelWindow(issuerCN string) (time.Duration, bool, error) {
	var secs int64
	err := d.sql.QueryRow(
		"SELECT window_secs FROM ari_accel WHERE issuer_cn = ?", issuerCN).
		Scan(&secs)
	if err == sql.ErrNoRows {
		return 0, false, nil
	}
	return time.Duration(secs) * time.Second, err == nil, err
}

func (d *DB) SetAccel(issuerCN string, window time.Duration) error {
	_, err := d.sql.Exec(
		"INSERT OR REPLACE INTO ari_accel (issuer_cn, window_secs, created) "+
			"VALUES (?, ?, ?)",
		issuerCN, int64(window.Seconds()), time.Now().Unix())
	return err
}

func (d *DB) ClearAccel(issuerCN string) (bool, error) {
	res, err := d.sql.Exec("DELETE FROM ari_accel WHERE issuer_cn = ?",
		issuerCN)
	if err != nil {
		return false, err
	}
	n, err := res.RowsAffected()
	return n > 0, err
}

type Accel struct {
	IssuerCN string
	Window   time.Duration
	Created  time.Time
}

func (d *DB) ListAccel() ([]Accel, error) {
	rows, err := d.sql.Query(
		"SELECT issuer_cn, window_secs, created FROM ari_accel ORDER BY created")
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Accel
	for rows.Next() {
		var a Accel
		var secs, created int64
		if err := rows.Scan(&a.IssuerCN, &secs, &created); err != nil {
			return nil, err
		}
		a.Window = time.Duration(secs) * time.Second
		a.Created = time.Unix(created, 0)
		out = append(out, a)
	}
	return out, rows.Err()
}

func (d *DB) CertByARI(ariID string) (*Cert, error) {
	return d.certRow("ari_id = ?", ariID)
}
