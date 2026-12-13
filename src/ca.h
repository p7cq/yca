/*
 * Copyright 2026 p7cq <707c71@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "config.h"

namespace ca {

// Profiles are named, not enumerated: the shape each name dictates lives in
// profile.h, and the CA that issues it is whichever one lists it.

// The CA secrets, one per backend/token; which ones an operation needs
// depends on the layout (per-CA key backends, see config.h). `passphrase`
// (app::passphrase_env) unlocks keys on the internal backend, `pin`
// (app::pin_env) the signing token, `root_pin` (app::root_pin_env, with
// the caller applying the fallback to `pin`) the root token. The
// converting constructors serve the single-secret layouts and the tests,
// where one value plays every role.
struct Secrets {
  std::string_view passphrase;
  std::string_view pin;
  std::string_view root_pin;

  Secrets() = default;
  Secrets(std::string_view all) : passphrase(all), pin(all), root_pin(all) {}
  Secrets(const char *all) : Secrets(std::string_view(all)) {}
  Secrets(std::string_view passphrase, std::string_view pin,
          std::string_view root_pin)
      : passphrase(passphrase), pin(pin), root_pin(root_pin) {}
};

// Why an issuance was refused by policy rather than failed; each refusal
// has its own exit status (see app.h), which yca-acme maps to an ACME
// problem. BadCsr covers a CSR that does not parse or verify, and one
// whose key algorithm the CA does not accept.
enum class Refusal { None, RenewalWindow, Constraints, BadCsr };

// The outcome of issue_ee / sign_csr. Tests true only when a certificate
// was issued; `refusal` stays None for every other kind of failure.
struct Issuance {
  bool ok = false;
  Refusal refusal = Refusal::None;
  Issuance(bool issued) : ok(issued) {}
  Issuance(Refusal why) : refusal(why) {}
  explicit operator bool() const { return ok; }
};

struct San {
  enum class Type { Dns, Email, Ip, Uri } type;
  std::string value;
};

// A store written under another schema version: not readable by this
// binary, and not a store to initialize over either.
class StoreVersionError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Whether a ceremony completed in this store, a historical fact - what
// later became of those anchors (revoked, expired, superseded by a newer
// generation) does not change it. An absent or unreadable store is not
// initialized; one of another schema version throws StoreVersionError.
bool is_initialized(const std::filesystem::path &store_dir);

// Initializes the PKI in `store_dir`: creates root + signing CA and records
// the generations and the issuance policy. Each CA key follows its
// backend. "internal": generated in software and persisted encrypted into
// the SQLite store. "pkcs11": lives on its token (an existing keypair
// labeled with the CA slug is adopted, a missing one is generated
// on-token). Fails if already initialized, or if `store_dir` exists and is
// not an empty directory.
//
// `secrets` come from the environment: token PINs are required for pkcs11
// keys; the passphrase is required when any key is internal (if empty a
// strong one is generated and shown once).
//
// Returns false on any fatal error.
bool init(const cfg::Config &config, const std::filesystem::path &store_dir,
          const Secrets &secrets);

// Creates an issuing CA that `config` declares but the store does not hold
// yet: generation 1 of `purpose`, signed by the active root, so this is a
// root key ceremony like a rotation. Its issuance policy enters the store
// as it is created, which is what lets a purpose be added to an
// initialized store without re-initializing it. Fails if the store already
// holds that purpose, or if the file does not declare it.
bool add_signing_ca(const cfg::Config &config,
                    const std::filesystem::path &store_dir,
                    const Secrets &secrets, const std::string &purpose);

// Creates the next generation of the issuing CA named by `purpose`: a fresh
// key and the certificate `config` (the file, not the store) describes for
// that CA, under a new display name `new_cn`, signed by the active root
// (the ceremony that brings the root key online).
// The successor becomes the active issuer for that purpose alone; the
// incumbent turns `retiring` and keeps publishing its CRL until the last
// certificate it signed expires. Other purposes are untouched. Prints the
// new CN on stdout.
bool renew_signing_ca(const cfg::Config &config,
                      const std::filesystem::path &store_dir,
                      const Secrets &secrets, const std::string &purpose,
                      const std::string &new_cn);

// The policy the store applies: [pki], the PKCS#11 module, and per issuing
// CA its profiles, policy OIDs and EE settings. Everything else in the
// returned Config is unset - what a generation is comes from its
// certificate and ca_cert_index, never from here. nullopt if not
// initialized.
std::optional<cfg::Config> load_config(const std::filesystem::path &store_dir);

// yca.toml against the store, one line per finding.
struct ConfigDiff {
  // Issuance policy the store has not applied: as lines, and as the
  // changes config_history records.
  struct Change {
    std::string section, key, from, to;
  };
  std::vector<std::string> pending;
  std::vector<Change> changes;
  // Pending policy the active CA certificate cannot back: an EKU or a
  // policy OID that only a new generation can carry.
  std::vector<std::string> blocked;
  // Fields no command can change, where the file contradicts the store.
  std::vector<std::string> mismatched;
  // Not differences to act on: what the next renew of a CA would change,
  // and the sections no ceremony has created yet.
  std::vector<std::string> next_gen;
  std::vector<std::string> not_created;

  bool differs() const { return !pending.empty() || !mismatched.empty(); }
};

// Compares `file` (yca.toml) with `applied` (load_config) and with the CA
// certificates under `store_dir`.
ConfigDiff config_diff(const cfg::Config &file, const cfg::Config &applied,
                       const std::filesystem::path &store_dir);

// Makes the pending policy of `file` the applied one and records each
// change in config_history. All or nothing: false, with the store
// untouched, while `d` holds a mismatched or blocked line. `d` is the diff
// the decision was taken on.
bool config_apply(const cfg::Config &file,
                  const std::filesystem::path &store_dir, ConfigDiff &d);

// Issues an end-entity certificate of `profile`, signed by the CA that
// lists that profile. The profile dictates the certificate's shape (EKU,
// key usage, subject rules, policy OID, validity ceiling) - see profile.h.
// Refused for a profile no configured CA claims, and for one the CA may
// only sign from a CSR. Fails if a certificate for the same CN is still active
// - unless that cert is inside the renewal window (see app::renew_window_pct):
// then an overlapping successor is issued. The cert is stored and, together
// with its (unencrypted) key, written under <store>/ee/.
//
// `valid_override` (CLI --valid) replaces the [ca.*.ee] valid_days validity
// for this one issuance, within [app::min_valid_override_minutes,
// that valid_days], and is not persisted anywhere.
Issuance
issue_ee(const cfg::Config &config, const std::filesystem::path &store_dir,
         const Secrets &secrets, const std::string &profile,
         const std::string &cn, const std::vector<San> &extra_sans,
         std::optional<std::chrono::seconds> valid_override = std::nullopt);

// Enrolls an identity (e.g. an email) into the store's enrollment table so it
// can later request nonces and CSR signatures. Fails if already enrolled.
bool enroll(const std::filesystem::path &store_dir, const std::string &id);

// Issues (or returns) the enrollment nonce for `id` and writes it to stdout.
// A pending nonce is returned as is while it has usable life left (see
// app::nonce_rotate_pct); otherwise a fresh one (lowercase hex) is issued
// with app::max_nonce_validity minutes of validity. No CA secret
// needed: the nonce gates a later `sign`, which requires the secret anyway.
bool get_nonce(const std::filesystem::path &store_dir, const std::string &id);

// Issues an end-entity certificate from an external PKCS#10 CSR, gated by a
// valid (id, nonce) pair. `csr_src` is inline PEM (starts with "-----BEGIN"),
// "-" for stdin, or a file path; PEM/DER are auto-detected and the CSR's
// self-signature (proof-of-possession) is verified on decode.
//
// Only the public key, the subject CN and the supported SAN entries
// (dns/email/ipv4/uri) are taken from the CSR - any other requested
// extension or DN attribute is ignored and the CA dictates the profile (same
// extensions as issue_ee). The key must be of one of the CA's EE
// csr_key_algorithms.
// Subject rules per profile.h, same as issue_ee.
//
// On success the nonce is consumed (same transaction as the insert), the cert
// is stored/indexed like issue_ee - but nothing is written under <store>/ee/
// (the CA never sees the private key) - and the CN is printed to stdout for
// retrieval via `get <profile> --cn`. `valid_override` behaves exactly as in
// issue_ee.
Issuance
sign_csr(const cfg::Config &config, const std::filesystem::path &store_dir,
         const Secrets &secrets, const std::string &profile,
         const std::string &id, const std::string &nonce,
         const std::string &csr_src,
         std::optional<std::chrono::seconds> valid_override = std::nullopt);

// Revokes the active `target` certificate (server|client) for `cn` by
// adding it to the CRL of the CA generation that issued it.
// `reason` is a CRLReason name.
// A non-empty `serial` (hex, ':' separators tolerated) selects the exact
// certificate instead - during a renewal overlap, by-CN means "the newest
// active" while by-serial is unambiguous (what ACME revokeCert needs).
// Fails if no matching active cert exists.
bool revoke(const cfg::Config &config, const std::filesystem::path &store_dir,
            const Secrets &secrets, const std::string &target,
            const std::string &cn, const std::string &reason,
            const std::string &serial = "");

// Revokes a signing CA generation by putting it on the ROOT CRL.
// `selector` is a generation's CN or the alias signing-ca. Refused for
// the root (a trust anchor is dropped by relying parties, not revoked) and
// for the active issuer, which must be replaced by `renew_signing_ca` first
// so issuance never has a gap. The updated root CRL carries a fresh nextUpdate,
// so only publication is left to do.
bool revoke_ca(const cfg::Config &config,
               const std::filesystem::path &store_dir, const Secrets &secrets,
               const std::string &selector, const std::string &reason);

// Which published CRLs refresh_crl re-signs. Root and Signing exist so the
// two CRLs can run on separate cadences (app::root_crl_next_update_days vs
// app::crl_next_update_days) - a signing-scope run never loads the root key.
enum class CrlScope { Root, Signing, All };

// Re-signs the published CRLs selected by `scope` from their current entry
// sets: same unexpired revocations, crlNumber+1, fresh thisUpdate/nextUpdate.
// Expired entries are pruned per crl_entry_prunable, so a CRL is bounded by
// the revoked-and-unexpired set, not by the CA's age. Run each scope below
// its nextUpdate horizon (see app::crl_next_update_days).
bool refresh_crl(const cfg::Config &config,
                 const std::filesystem::path &store_dir, const Secrets &secrets,
                 CrlScope scope = CrlScope::All);

// RFC 5280 3.3 pruning decision for one CRL entry: an entry may leave the
// CRL once it has appeared on one scheduled CRL issued beyond the
// certificate's validity. `prev_this_update` is the previous CRL's
// thisUpdate (that CRL carried the entry); `not_after` is the certificate's
// expiry, nullopt when the serial is unknown to cert_index (kept forever,
// conservative). Boundary: expiry exactly at thisUpdate is kept - the CRL
// must be issued strictly beyond the validity period.
bool crl_entry_prunable(std::size_t prev_this_update,
                        std::optional<std::size_t> not_after);

// Writes a certificate to stdout. `profile` is "ca", "server", or "client".
// For "ca", `selector` is an alias ("root-ca"/"signing-ca") or the CA CN; for
// server/client it is the EE CN and the active cert of that profile is
// returned. `encoding` is "pem" or "der"; `chain` is PEM-only.
bool get_cert(const cfg::Config &config, const std::filesystem::path &store_dir,
              const std::string &profile, const std::string &selector,
              const std::string &encoding, bool chain = false);

// Lists certificates via cert_index. `filter` is one of "expiring", "expired",
// "revoked", "last" (windowed by `days`, ordered) or "cn" (by `cn`, which may
// be a CA alias root-ca/<purpose>-ca/signing-ca, listing every generation).
// Columns: CN, kind, serial, expiry, status. `tsv` for tab-separated output.
// At most `limit` rows are printed (0 = unlimited); a truncated listing says
// so on stderr. Read-only; no passphrase.
bool list_certs(const std::filesystem::path &store_dir,
                const std::string &filter, int days, const std::string &cn,
                bool tsv, int limit);

} // namespace ca
