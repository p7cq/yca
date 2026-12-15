/*
 * Copyright 2026 p7cq <707c71@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

// Internal helpers shared between ca.cpp and the load-test seeder (seed.cpp).
// Not part of the public ca:: API.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <botan/botan_all.h>

#include "config.h"
#include "profile.h"
#include "store.h"

namespace ca::detail {

// Store path: <store_dir>/<app::store_file> - a fixed name.
std::filesystem::path store_path(const std::filesystem::path &store_dir);

// The subject DN of every certificate this PKI mints, CA and leaf alike:
// C, O, CN, most general component first, which is the X.500 convention and
// what every publicly trusted certificate encodes. `simple` drops C and O,
// leaving the bare CN.
//
// The order is the certificate's, not a rendering choice. A directoryName
// name constraint is compared position by position and must be a prefix of
// the name (RFC 5280 4.2.1.10), so a CN-first DN cannot sit inside a
// C=..., O=... subtree even carrying identical attributes. This is also why
// nothing here is built from Botan's X509_Cert_Options, whose load_dn_info
// always emits the CN first.
Botan::X509_DN subject_dn(const cfg::Pki &pki, const std::string &cn,
                          bool simple);

// Opens a store connection with the store contract's bounded lock waits
// (busy_timeout >= 5000 ms): even pure readers can hit SQLITE_BUSY
// for a moment - e.g. the exclusive lock of the WAL checkpoint a closing
// writer runs on exit - so every connection waits instead of failing instantly.
// Throws ca::StoreVersionError for a store of another schema version; an
// empty file passes, it is a store not created yet.
std::shared_ptr<store::Database> open_store(const std::filesystem::path &db);

// One generation of one CA: the identity that names its artifacts
// (<slug>.{pem,crt,crl}), its AIA/CDP URLs and its key label on the token.
// `purpose` names the CA's lineage ("root", or an issuing CA's purpose) and
// is stable across its generations. Generation 1 is the one the init
// ceremony created and yca.toml describes; later generations come from CA
// rotation.
struct CaGen {
  std::string purpose = "root";
  int gen = 1;
  std::string cn;
  std::string slug;
  // Where this generation's key lives; a CA may move between generations.
  std::string key_backend = "internal";
  std::string token_label;
};

// ca_cert_index: the CA generations and their state, the answer to "who
// signs today". `cert_index` covers every issued certificate including the
// CAs; this table adds the purpose and generation axes and the lifecycle a
// CA has but a leaf does not (active -> retiring -> revoked/expired).
//
// `kind` ("root"/"signing") is kept beside `purpose` because the CRL
// cadences, the refresh scopes and the revoke-ca refusal are all about the
// anchor-versus-issuer distinction, not about which issuer.
//
// The active generation of the CA named by `purpose` ("root" for the
// anchor). Throws when the store records none: every ceremony leaves one.
CaGen active_ca(store::Database &db, const std::string &purpose);

// The generation of `kind` carrying `cn`, whatever its status - the way
// back from a certificate's issuer field to the CA that signed it. CNs
// are unique across generations, so the match is exact. nullopt when none
// carries that name.
std::optional<CaGen> gen_by_cn(store::Database &db, const std::string &kind,
                               const std::string &cn);

// Every generation of `kind` that still publishes a CRL: the active one
// plus the retiring predecessors that remain issuers of record, oldest
// first. Revoked generations are left out - their CRL is moot. Expiry is
// not a status here: it is read off the certificate, the way `list`
// derives it for leaves.
std::vector<CaGen> live_cas(store::Database &db, const std::string &kind);

// Loads a CA certificate from its published PEM (O(1)); avoids an O(N) scan
// of the store to find it on every issuance/revocation.
std::optional<Botan::X509_Certificate>
load_ca_cert(const std::filesystem::path &store_dir, const std::string &slug);

// cert_index: queryable/indexed metadata table (Botan's store keeps the DER
// blobs but is not indexed on the fields we filter/sort by).
//
// Adds/updates a cert's metadata row. `kind` is the profile for a leaf
// ("server"/"client") or "root"/"signing" for a CA; `purpose` is the CA's
// own for a CA row, and the issuing CA's for a leaf, so a certificate can
// be attributed to its issuer without walking the chain. status "active"
// or "revoked".
void index_cert(store::Database &db, const Botan::X509_Certificate &c,
                const std::string &kind, const std::string &purpose,
                const std::string &status = "active",
                std::size_t revoked_at = 0);

// Writes the PEM encoding atomically (temp sibling + rename, final mode 0400):
// a reader of the published CRL never observes a partial file, and rewrites
// replace the read-only artifact instead of truncating it.
bool write_pem(const std::filesystem::path &path,
               const Botan::X509_Object &obj);

// Same atomic contract, DER encoding (the published .crt / .crl artifacts).
bool write_der(const std::filesystem::path &path,
               const Botan::X509_Object &obj);

std::size_t now_epoch();

// SHA-256, SHA-384, SHA-512 for P-256, P-384, P-521 (TLS BR 7.1.3.2);
// throws for any other key.
std::string signature_digest(const Botan::Public_Key &key);

// True when a certificate issued now with `validity` would expire after the
// issuer does - and says so on the error channel. Past the issuer's notAfter
// the whole chain fails validation (RFC 5280), so the leaf's tail would be
// dead weight: issuance must stop. The config loader only guarantees
// the EE valid_days < the CA's valid_days at init time; this is the
// runtime guard against the signing CA aging past the difference.
bool outlives_issuer(const Botan::X509_Certificate &issuer,
                     std::chrono::seconds validity);

// The pre-sign check: what the active CA certificate allows, read off the
// certificate itself, before the signing key is touched. False (and
// logged) when a name, a policy OID or the profile's EKU could not verify
// under this CA.
//
// Names: every SAN must match a permitted subtree of its own type and no
// excluded one, so a name type the CA does not constrain is refused too.
// One name against one subtree is Botan's matcher; a CA certificate with
// no name constraints refuses nothing.
//
// EKU: an EKU the CA certificate carries as a companion
// (profile::Def::ca_companion_eku) counts like any other.
//
// A SpiffeId profile also needs a URI subtree in the CA certificate.
//
// not_covered is the part about the profile: what the certificate lacks
// for it, one phrase each, empty when it is covered.
std::vector<std::string> not_covered(const Botan::X509_Certificate &sign_cert,
                                     const cfg::SigningCa &ca,
                                     const profile::Def &prof);
bool precheck_ee(const Botan::X509_Certificate &sign_cert,
                 const Botan::AlternativeName &an, const cfg::SigningCa &ca,
                 const profile::Def &prof);

// The safety net behind the pre-sign check: validates a freshly signed
// leaf with Botan's path validation against its own chain (root as the
// only trust anchor, the issuing CA, the current time). False (serial and
// reason logged) when it does not validate; the caller then returns with
// the write transaction open, so nothing is stored and no nonce is spent.
bool release_ee(const Botan::X509_Certificate &cert,
                const Botan::X509_Certificate &sign_cert,
                const Botan::X509_Certificate &root);

// CRL nextUpdate offset from now, in seconds: `horizon_days`
// (app::crl_next_update_days for the signing CRL,
// app::root_crl_next_update_days for the root CRL), clamped so the promise
// never extends past the issuer's own notAfter (a CA cannot promise a
// publication after its own expiry). One-hour floor keeps the field sane
// even on an already-expired issuer - revocation stays legal.
uint32_t crl_next_update(const Botan::X509_Certificate &issuer,
                         int horizon_days);

} // namespace ca::detail
