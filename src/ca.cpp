// Copyright 2026 p7cq <707c71@gmail.com>
// SPDX-License-Identifier: Apache-2.0

#include "ca.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <botan/botan_all.h>

#include "app.h"
#include "ca_detail.h"
#include "keyalg.h"
#include "log.h"
#include "p11.h"
#include "profile.h"
#include "store.h"
#include "util.h"
#include "x509ext.h"

namespace ca {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::system_clock;
using namespace util;

std::string lower(const std::string &s) {
  std::string r;
  r.reserve(s.size());
  for (char c : s)
    r.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return r;
}

// The form a CN is issued and indexed in. A DNS name is case-insensitive
// and Botan lowercases it in the dNSName SAN, so a profile whose CN is one
// folds it too; any other CN is kept as given.
std::string canonical_cn(const std::string &kind, const std::string &cn) {
  const profile::Def *p = profile::find(kind);
  return p && p->subject == profile::Subject::DnsCn ? lower(cn) : cn;
}

void set_perms(const std::filesystem::path &path, fs::perms p) {
  std::error_code ec;
  fs::permissions(path, p, ec);
  if (ec)
    log::warn("could not set permissions on {}: {}", path.string(),
              ec.message());
}

// Makes `dir` exist for its owner alone and proves a file can be written
// in it. The probe starts with '.', which no artifact name does.
bool owner_dir(const fs::path &dir) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec)
    return false;
  set_perms(dir, fs::perms::owner_all);
  const fs::path probe = dir / ".probe";
  if (!std::ofstream(probe))
    return false;
  fs::remove(probe, ec);
  return true;
}

// Backs detail::write_pem/write_der (see ca_detail.h for the contract).
bool write_file(const std::filesystem::path &path, std::string_view bytes) {
  fs::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out)
      return false;
    set_perms(tmp, fs::perms::owner_read | fs::perms::owner_write);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out.good()) {
      out.close();
      std::error_code rm;
      fs::remove(tmp, rm);
      return false;
    }
  }
  set_perms(tmp, fs::perms::owner_read);
  std::error_code ec;
  fs::rename(tmp, path, ec);
  if (ec) {
    std::error_code rm;
    fs::remove(tmp, rm);
    return false;
  }
  return true;
}

// Serializes store writers across processes: an immediate (reserved)
// transaction on top of open_store's lock waits makes check-then-insert
// sequences atomic. Error paths simply return with the transaction open -
// closing the connection rolls it back.
void begin_write(store::Database &db) {
  // WAL: a long-running reader never blocks a CA write
  // and vice versa.
  db.stmt("PRAGMA journal_mode=WAL")->spin();
  db.stmt("BEGIN IMMEDIATE")->spin();
}

void commit_write(store::Database &db) { db.stmt("COMMIT")->spin(); }

} // namespace

// Definitions for ca_detail.h - shared with the load-test seeder (seed.cpp).
namespace detail {

std::filesystem::path store_path(const std::filesystem::path &store_dir) {
  return store_dir / app::store_file;
}

std::shared_ptr<store::Database> open_store(const fs::path &db) {
  auto dbh = std::make_shared<store::Database>(db.string());
  dbh->stmt(std::format("PRAGMA busy_timeout = {}", app::store_busy_timeout_ms))
      ->spin();
  auto v = dbh->stmt("PRAGMA user_version");
  v->step();
  const std::size_t version = v->get_size_t(0);
  // An empty file is a store init has not created yet.
  if (version == app::schema_version ||
      (version == 0 && dbh->row_count("sqlite_master") == 0))
    return dbh;
  throw StoreVersionError(std::format(
      "{} is incompatible with this version of {} (schema version {}, "
      "expected {})",
      db.string(), app::name, version, app::schema_version));
}

Botan::X509_DN subject_dn(const cfg::Pki &pki, const std::string &cn,
                          bool simple) {
  Botan::X509_DN dn;
  if (!simple) {
    // add_attribute ignores an empty value, so an unset field would simply
    // be absent; both are required by the config loader.
    dn.add_attribute("X520.Country", pki.country_code);
    dn.add_attribute("X520.Organization", pki.org_name);
  }
  dn.add_attribute("X520.CommonName", cn);
  return dn;
}

std::optional<Botan::X509_Certificate> load_ca_cert(const fs::path &store_dir,
                                                    const std::string &slug) {
  const fs::path p = store_dir / "ca" / (slug + ".pem");
  if (!fs::exists(p))
    return std::nullopt;
  return Botan::X509_Certificate(p.string());
}

std::string kind_of(const std::string &purpose) {
  return purpose == "root" ? "root" : "signing";
}

// The columns every generation lookup selects, and the row they make.
constexpr const char *kGenColumns =
    "SELECT purpose,gen,cn,slug,key_backend,token_label FROM ca_cert_index ";

CaGen gen_row(store::Statement &q) {
  return {q.get_str(0), static_cast<int>(q.get_size_t(1)),
          q.get_str(2), q.get_str(3),
          q.get_str(4), q.get_str(5)};
}

std::optional<CaGen> gen_by_cn(store::Database &db, const std::string &kind,
                               const std::string &cn) {
  auto q =
      db.stmt(std::string(kGenColumns) + "WHERE kind=?1 AND cn=?2 LIMIT 1");
  q->bind(1, kind);
  q->bind(2, cn);
  if (!q->step())
    return std::nullopt;
  return gen_row(*q);
}

std::vector<CaGen> live_cas(store::Database &db, const std::string &kind) {
  std::vector<CaGen> out;
  // Ordered by purpose then generation: a scope covering several issuing
  // CAs walks each one's lineage oldest first.
  auto q = db.stmt(std::string(kGenColumns) +
                   "WHERE kind=?1 AND status IN "
                   "('active','retiring') ORDER BY purpose, gen");
  q->bind(1, kind);
  while (q->step())
    out.push_back(gen_row(*q));
  return out;
}

CaGen active_ca(store::Database &db, const std::string &purpose) {
  auto q =
      db.stmt(std::string(kGenColumns) + "WHERE purpose=?1 AND status='active' "
                                         "ORDER BY gen DESC LIMIT 1");
  q->bind(1, purpose);
  if (!q->step())
    throw std::runtime_error(std::format(
        "the store records no active generation for CA '{}'", purpose));
  return gen_row(*q);
}

void index_cert(store::Database &db, const Botan::X509_Certificate &c,
                const std::string &kind, const std::string &purpose,
                const std::string &status, std::size_t revoked_at) {
  auto s = db.stmt(
      "INSERT OR REPLACE INTO cert_index "
      "(fingerprint,cn,kind,serial,not_before,not_after,status,revoked_at,"
      "ski,aki,purpose,cn_key) "
      "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)");
  const std::string cn = c.subject_dn().get_first_attribute("X520.CommonName");
  s->bind(1, c.fingerprint("SHA-256"));
  s->bind(2, cn);
  s->bind(3, kind);
  s->bind(4, Botan::hex_encode(c.serial_number()));
  s->bind(5, static_cast<std::size_t>(c.not_before().time_since_epoch()));
  s->bind(6, static_cast<std::size_t>(c.not_after().time_since_epoch()));
  s->bind(7, status);
  s->bind(8, revoked_at);
  s->bind(9, Botan::hex_encode(c.subject_key_id()));
  s->bind(10, Botan::hex_encode(c.authority_key_id()));
  s->bind(11, purpose);
  s->bind(12, cn_key(cn));
  s->spin();
}

bool write_pem(const std::filesystem::path &path,
               const Botan::X509_Object &obj) {
  return write_file(path, obj.PEM_encode());
}

bool write_der(const std::filesystem::path &path,
               const Botan::X509_Object &obj) {
  const std::vector<uint8_t> der = obj.BER_encode();
  return write_file(
      path,
      std::string_view(reinterpret_cast<const char *>(der.data()), der.size()));
}

std::size_t now_epoch() {
  return static_cast<std::size_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          Clock::now().time_since_epoch())
          .count());
}

std::string signature_digest(const Botan::Public_Key &key) {
  const keyalg::Def *alg = keyalg::of_key(key);
  if (!alg || alg->digest.empty())
    throw std::runtime_error(std::format("no signature digest for a {} key of "
                                         "{} bits",
                                         key.algo_name(), key.key_length()));
  return std::string(alg->digest);
}

bool outlives_issuer(const Botan::X509_Certificate &issuer,
                     std::chrono::seconds validity) {
  if (now_epoch() + static_cast<std::size_t>(validity.count()) <=
      issuer.not_after().time_since_epoch())
    return false;
  log::error("requested validity ends after the signing CA expires ({})",
             issuer.not_after().readable_string());
  return true;
}

bool release_ee(const Botan::X509_Certificate &cert,
                const Botan::X509_Certificate &sign_cert,
                const Botan::X509_Certificate &root) {
  // Only the root is trusted: with the issuing CA as an anchor, the path
  // would end there and its name constraints would never be applied.
  const Botan::Certificate_Store_In_Memory trusted(root);
  const auto result = Botan::x509_path_validate(
      std::vector<Botan::X509_Certificate>{cert, sign_cert},
      Botan::Path_Validation_Restrictions(), trusted);
  if (result.successful_validation())
    return true;
  log::error("certificate {} failed validation under its own chain and was "
             "not released: {}",
             Botan::hex_encode(cert.serial_number()), result.result_string());
  return false;
}

uint32_t crl_next_update(const Botan::X509_Certificate &issuer,
                         int horizon_days) {
  const std::size_t want = util::days_to_seconds(horizon_days);
  const std::size_t na = issuer.not_after().time_since_epoch();
  const std::size_t now = now_epoch();
  return static_cast<uint32_t>(std::max<std::size_t>(
      std::min(want, na > now ? na - now : 0),
      static_cast<std::size_t>(app::crl_next_update_floor_secs)));
}

} // namespace detail

using namespace detail;

bool crl_entry_prunable(std::size_t prev_this_update,
                        std::optional<std::size_t> not_after) {
  return not_after && *not_after < prev_this_update;
}

namespace detail {

// The entries of `prev` minus those already past their final scheduled
// appearance (the ca::crl_entry_prunable rule): every entry considered was
// read from `prev`, so `prev` itself is the post-expiry CRL the RFC
// requires. One indexed query (ci_sna) collects the prunable serials; an
// entry whose serial is not in cert_index never lands in the set, so it is
// kept forever, matching the rule's unknown-serial case.
std::vector<Botan::CRL_Entry> prune_crl_entries(store::Database &db,
                                                const Botan::X509_CRL &prev) {
  const auto tu =
      static_cast<std::size_t>(prev.this_update().time_since_epoch());
  std::unordered_set<std::string> prunable;
  auto q = db.stmt(
      "SELECT serial FROM cert_index WHERE status='revoked' AND not_after<?1");
  q->bind(1, tu);
  while (q->step())
    prunable.insert(q->get_str(0));
  std::vector<Botan::CRL_Entry> kept;
  for (const Botan::CRL_Entry &e : prev.get_revoked())
    if (!prunable.contains(Botan::hex_encode(e.serial().magnitude())))
      kept.push_back(e);
  return kept;
}

} // namespace detail

namespace {

// A uri SAN must be an absolute, IA5-safe URI. A SPIFFE ID is one only
// under a SpiffeId profile, where it has to be that of a workload: a
// malformed one is a silent authorization failure in a mesh rather than a
// visible error. Says why on the error channel.
bool valid_uri_san(const std::string &v, const profile::Def &prof) {
  if (!uri_safe(v)) {
    log::error("uri SAN must be an absolute, printable-ASCII URI "
               "(scheme:value, percent-encode the rest): {}",
               v);
    return false;
  }
  if (prof.subject != profile::Subject::SpiffeId) {
    // The scheme is case-insensitive (RFC 3986 3.1): a validator may read
    // "SPIFFE:" as a SPIFFE ID, so it is one here too.
    if (lower(v.substr(0, v.find(':'))) != "spiffe")
      return true;
    const auto svid = std::ranges::find(
        profile::all(), profile::Subject::SpiffeId, &profile::Def::subject);
    log::error("a SPIFFE ID is issued by the '{}' profile only: {}", svid->name,
               v);
    return false;
  }
  if (!spiffe_id_safe(v)) {
    log::error("invalid SPIFFE ID: {} (spiffe://<trust-domain>[/<path>], "
               "lowercase trust domain of [a-z0-9.-_] with no port, path "
               "segments of [a-zA-Z0-9.-_], no trailing slash, no query or "
               "fragment)",
               v);
    return false;
  }
  // X509-SVID 3.1: a leaf names a workload, a bare trust domain does not.
  if (v.find('/', std::string_view("spiffe://").size()) == std::string::npos) {
    log::error("the '{}' profile requires a SPIFFE ID with a path: {}",
               prof.name, v);
    return false;
  }
  // The trust domain is encoded, and constrained, as the host of a URI:
  // '_' is valid in SPIFFE but not in a DNS name.
  if (!Botan::URI::from_string(v)) {
    log::error("the SPIFFE trust domain must be a DNS host name: {}", v);
    return false;
  }
  return true;
}

std::optional<Botan::CRL_Code> parse_reason(const std::string &s) {
  const std::string r = lower(s);
  if (r == "unspecified")
    return Botan::CRL_Code::Unspecified;
  if (r == "keycompromise")
    return Botan::CRL_Code::KeyCompromise;
  if (r == "cacompromise")
    return Botan::CRL_Code::CaCompromise;
  if (r == "affiliationchanged")
    return Botan::CRL_Code::AffiliationChanged;
  if (r == "superseded")
    return Botan::CRL_Code::Superseded;
  if (r == "cessationofoperation")
    return Botan::CRL_Code::CessationOfOperation;
  if (r == "certificatehold")
    return Botan::CRL_Code::CertificateHold;
  if (r == "removefromcrl")
    return Botan::CRL_Code::RemoveFromCrl;
  if (r == "privilegewithdrawn")
    return Botan::CRL_Code::PrivilegeWithdrawn;
  if (r == "aacompromise")
    return Botan::CRL_Code::AaCompromise;
  return std::nullopt;
}

// The extensions every CA certificate carries. path_limit: a value sets the
// BasicConstraints path length, nullopt means CA:TRUE with none, as real
// roots do. `issuer` is the CA signing this certificate, nullptr for the
// self-signed root, whose authorityKeyIdentifier is its own subject one.
//
// Not via X509_Cert_Options, see detail::subject_dn.
Botan::Extensions ca_extensions(const std::vector<uint8_t> &pub_key,
                                std::optional<std::size_t> path_limit,
                                const Botan::X509_Certificate *issuer) {
  Botan::Extensions ext;
  ext.add_new(std::make_unique<Botan::Cert_Extension::Basic_Constraints>(
                  true, path_limit),
              true);
  ext.add_new(std::make_unique<Botan::Cert_Extension::Key_Usage>(
                  Botan::Key_Constraints::ca_constraints()),
              true);
  auto skid = std::make_unique<Botan::Cert_Extension::Subject_Key_ID>(
      pub_key, app::skid_hash);
  ext.add_new(std::make_unique<Botan::Cert_Extension::Authority_Key_ID>(
      issuer ? issuer->subject_key_id() : skid->get_key_id()));
  ext.add_new(std::move(skid));
  return ext;
}

// CertificatePolicies carrying `oids` verbatim; omitted when there are none.
void add_policies(Botan::Extensions &ext,
                  const std::vector<std::string> &oids) {
  if (oids.empty())
    return;
  std::vector<Botan::OID> v;
  for (const auto &o : oids)
    v.emplace_back(o);
  ext.add_new(std::make_unique<Botan::Cert_Extension::Certificate_Policies>(v));
}

// AIA (caIssuers -> root), CDP (root CRL), and CertificatePolicies for
// the signing CA. Pointers reference the root (issuer of this cert). URLs are
// flat under repository_host; cert/CRL file names come from the root CA slug.
// Revocation is CRL-only in this PKI (no OCSP), so AIA carries no OCSP URI;
// the signing CA's status channel is the root CRL (CDP).
// Policies are the union over the CA's profiles.
void add_signing_pointer_extensions(Botan::Extensions &ext,
                                    const cfg::Config &config,
                                    const cfg::SigningCa &ca,
                                    const std::string &root_slug) {
  const std::string base = "http://" + config.pki.repository_host;
  const std::string &root = root_slug;

  ext.add_new(
      std::make_unique<Botan::Cert_Extension::Authority_Information_Access>(
          std::vector<std::string>{},
          std::vector<std::string>{base + "/" + root + ".crt"}));

  Botan::AlternativeName cdp;
  cdp.add_uri(base + "/" + root + ".crl");
  using DP = Botan::Cert_Extension::CRL_Distribution_Points::Distribution_Point;
  ext.add_new(std::make_unique<Botan::Cert_Extension::CRL_Distribution_Points>(
      std::vector<DP>{DP(cdp)}));

  add_policies(ext, ca.ca_policies());
}

// EE pointers reference the issuing CA (issuer of the leaf), plus the
// policy OIDs the CA declares for the profile. The leaf's status channel is
// the issuing CRL (CDP).
void add_ee_pointer_extensions(Botan::Extensions &ext,
                               const cfg::Config &config,
                               const cfg::SigningCa &ca_cfg,
                               const profile::Def &prof,
                               const std::string &issuer_slug) {
  const std::string base = "http://" + config.pki.repository_host;
  const std::string &ca = issuer_slug;

  ext.add_new(
      std::make_unique<Botan::Cert_Extension::Authority_Information_Access>(
          std::vector<std::string>{},
          std::vector<std::string>{base + "/" + ca + ".crt"}));

  Botan::AlternativeName cdp;
  cdp.add_uri(base + "/" + ca + ".crl");
  using DP = Botan::Cert_Extension::CRL_Distribution_Points::Distribution_Point;
  ext.add_new(std::make_unique<Botan::Cert_Extension::CRL_Distribution_Points>(
      std::vector<DP>{DP(cdp)}));

  if (auto it = ca_cfg.policies.find(std::string(prof.name));
      it != ca_cfg.policies.end())
    add_policies(ext, it->second);
}

// The key usage a profile's leaf carries (see profile::Def).
Botan::Key_Constraints ee_constraints(const profile::Def &prof) {
  uint32_t bits =
      static_cast<uint32_t>(Botan::Key_Constraints::DigitalSignature);
  if (prof.key_agreement)
    bits |= static_cast<uint32_t>(Botan::Key_Constraints::KeyAgreement);
  return Botan::Key_Constraints(bits);
}

// The extended key usages a profile's leaf carries.
std::vector<Botan::OID> eku_oids(const profile::Def &prof) {
  std::vector<Botan::OID> out;
  for (const auto eku : prof.ekus)
    out.emplace_back(std::string(eku));
  return out;
}

// Everything a leaf carries, for both issuance paths: `create`, which
// generates the key, and `sign`, which takes one from a CSR. The CA
// dictates every extension - on the CSR path nothing is copied from the
// request, and on the `create` path the certificate is built directly
// rather than round-tripped through a PKCS#10 request the CA would sign
// with a key it just generated itself.
//
// One function because the two lists must not drift: they are the same
// certificate shape, differing only in where the public key came from.
Botan::Extensions ee_extensions(const cfg::Config &config,
                                const cfg::SigningCa &ca,
                                const profile::Def &prof,
                                const Botan::X509_Certificate &issuer,
                                const std::string &issuer_slug,
                                const std::vector<uint8_t> &pub_key,
                                const Botan::AlternativeName &san) {
  Botan::Extensions ext;
  ext.add_new(std::make_unique<Botan::Cert_Extension::Basic_Constraints>(false),
              true);
  ext.add_new(
      std::make_unique<Botan::Cert_Extension::Key_Usage>(ee_constraints(prof)),
      true);
  ext.add_new(std::make_unique<Botan::Cert_Extension::Extended_Key_Usage>(
      eku_oids(prof)));
  ext.add_new(std::make_unique<Botan::Cert_Extension::Authority_Key_ID>(
      issuer.subject_key_id()));
  ext.add_new(std::make_unique<Botan::Cert_Extension::Subject_Key_ID>(
      pub_key, app::skid_hash));
  ext.add_new(
      std::make_unique<Botan::Cert_Extension::Subject_Alternative_Name>(san));
  add_ee_pointer_extensions(ext, config, ca, prof, issuer_slug);
  return ext;
}

// "dns", "email", ... for a subtree, as --san spells the types.
const char *name_type(Botan::GeneralName::NameType t) {
  using T = Botan::GeneralName::NameType;
  switch (t) {
  case T::DNS:
    return "dns";
  case T::RFC822:
    return "email";
  case T::IPv4:
  case T::IPv6:
    return "ip";
  case T::URI:
    return "uri";
  default:
    return "other";
  }
}

} // namespace

namespace detail {

std::vector<std::string> not_covered(const Botan::X509_Certificate &sign_cert,
                                     const cfg::SigningCa &ca,
                                     const profile::Def &prof) {
  std::vector<std::string> out;
  // Botan's path validation does not process certificate policies, so the
  // subset rule is checked here: a leaf may assert only what its CA does.
  if (auto it = ca.policies.find(std::string(prof.name));
      it != ca.policies.end()) {
    const auto &ca_oids = sign_cert.certificate_policy_oids();
    std::string missing;
    for (const auto &oid : it->second)
      if (std::ranges::find(ca_oids, Botan::OID(oid)) == ca_oids.end())
        missing += (missing.empty() ? "" : ", ") + oid;
    if (!missing.empty())
      out.push_back(
          std::format("does not assert the {} policy {}", prof.name, missing));
  }
  // Nor does it intersect the EKUs along the chain, which is what stricter
  // verifiers do: the leaf's must be among the CA's.
  const auto &ca_ekus = sign_cert.extended_key_usage();
  if (!ca_ekus.empty()) {
    std::string missing;
    for (const auto &oid : eku_oids(prof))
      if (std::ranges::find(ca_ekus, oid) == ca_ekus.end())
        missing += (missing.empty() ? "" : ", ") + oid.to_string();
    if (!missing.empty())
      out.push_back(std::format("carries no extended key usage for the {} "
                                "profile ({})",
                                prof.name, missing));
  }
  // An SVID CA is bound to its trust domains: with no URI subtree the
  // certificate would back a SPIFFE ID in any of them.
  if (prof.subject == profile::Subject::SpiffeId &&
      std::ranges::none_of(sign_cert.name_constraints().permitted(),
                           [](const Botan::GeneralSubtree &s) {
                             return s.base().type_code() ==
                                    Botan::GeneralName::NameType::URI;
                           }))
    out.push_back(std::format("carries no URI name constraint for the {} "
                              "profile",
                              prof.name));
  return out;
}

bool precheck_ee(const Botan::X509_Certificate &sign_cert,
                 const Botan::AlternativeName &an, const cfg::SigningCa &ca,
                 const profile::Def &prof) {
  bool ok = true;
  // A wildcard names a server.
  if (prof.subject != profile::Subject::DnsCn)
    for (const auto &d : an.dns_names())
      if (d.to_string().starts_with("*.")) {
        log::error("refused: the '{}' profile carries no wildcard: dns:{}",
                   prof.name, d.to_string());
        ok = false;
      }
  const auto &nc = sign_cert.name_constraints();
  const auto &permitted = nc.permitted();
  const auto &excluded = nc.excluded();
  if (!permitted.empty() || !excluded.empty()) {
    std::string refused;
    auto check = [&](const std::string &shown, const auto &match) {
      auto hit = [&](const Botan::GeneralSubtree &s) {
        return match(s.base());
      };
      if (std::ranges::any_of(permitted, hit) &&
          std::ranges::none_of(excluded, hit))
        return;
      refused += (refused.empty() ? "" : ", ") + shown;
    };
    for (const auto &d : an.dns_names())
      check("dns:" + d.to_string(),
            [&](const Botan::GeneralName &g) { return g.matches_dns(d); });
    for (const auto &m : an.email_addresses())
      check("email:" + m.to_string(),
            [&](const Botan::GeneralName &g) { return g.matches_email(m); });
    for (const auto &ip : an.ipv4_addresses())
      check("ip:" + ip.to_string(),
            [&](const Botan::GeneralName &g) { return g.matches_ipv4(ip); });
    for (const auto &u : an.uri_names())
      check("uri:" + u.original_input(),
            [&](const Botan::GeneralName &g) { return g.matches_uri(u); });
    if (!refused.empty()) {
      auto list = [](const std::vector<Botan::GeneralSubtree> &v) {
        std::string out;
        for (const auto &s : v)
          out += std::format("{}{}:{}", out.empty() ? "" : ", ",
                             name_type(s.base().type_code()), s.base().name());
        return out.empty() ? std::string("none") : out;
      };
      log::error("refused by the name constraints of the signing CA: {} "
                 "(permitted: {}; excluded: {})",
                 refused, list(permitted), list(excluded));
      ok = false;
    }
  }

  for (const auto &lack : not_covered(sign_cert, ca, prof)) {
    log::error("refused: the signing CA certificate {}; renew the CA first",
               lack);
    ok = false;
  }
  return ok;
}

} // namespace detail

namespace {

// The profile a request names, or nullptr with the error logged. Unknown
// names cannot reach here from the CLI, but the API is public.
const profile::Def *profile_def(const std::string &name) {
  const profile::Def *p = profile::find(name);
  if (!p)
    log::error("unknown profile '{}'", name);
  return p;
}

void emit(const Botan::X509_Object &obj, const std::string &encoding) {
  if (encoding == "der") {
    const std::vector<uint8_t> der = obj.BER_encode();
    std::fwrite(der.data(), 1, der.size(), stdout);
  } else {
    const std::string pem = obj.PEM_encode();
    std::fwrite(pem.data(), 1, pem.size(), stdout);
  }
}

std::string fmt_epoch(std::size_t e) {
  const std::time_t t = static_cast<std::time_t>(e);
  std::tm tm{};
  gmtime_r(&t, &tm);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M UTC", &tm);
  return buf;
}

// Fingerprint of the NEWEST active cert for (cn, kind), via cert_index
// (revoke again to clear the older one of an overlap). The CN is matched
// by its comparison key, so any spelling finds it.
std::optional<std::string> active_fp(store::Database &db, const std::string &cn,
                                     const std::string &kind) {
  auto q = db.stmt(
      "SELECT fingerprint FROM cert_index WHERE cn_key=?1 AND kind=?2 AND "
      "status='active' AND not_after>?3 ORDER BY not_before DESC LIMIT 1");
  q->bind(1, cn_key(cn));
  q->bind(2, kind);
  q->bind(3, now_epoch());
  if (q->step())
    return q->get_str(0);
  return std::nullopt;
}

// Fingerprint of the active cert with `serial` (see normalize_serial)
// and `kind`.
std::optional<std::string> active_fp_by_serial(store::Database &db,
                                               const std::string &serial,
                                               const std::string &kind) {
  auto q = db.stmt(
      "SELECT fingerprint FROM cert_index WHERE serial=?1 AND kind=?2 AND "
      "status='active' AND not_after>?3 LIMIT 1");
  q->bind(1, serial);
  q->bind(2, kind);
  q->bind(3, now_epoch());
  if (q->step())
    return q->get_str(0);
  return std::nullopt;
}

// Normalizes a user-supplied serial to the store contract's format:
// uppercase minimal hex - ':' separators (openssl -text) and leading
// zeros (openssl -serial pads to even length) are tolerated.
std::string normalize_serial(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == ':')
      continue;
    out.push_back(
        static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  }
  const auto nz = out.find_first_not_of('0');
  if (nz == std::string::npos)
    return out.empty() ? out : "0";
  return out.substr(nz);
}

// True (and logged) when an active cert for (cn, kind) exists, the CN taken
// by its comparison key, that is not yet inside the renewal window (see
// app::renew_window_pct). The superseded cert is never auto-revoked: it may
// still be serving during the rollout.
bool blocking_duplicate(store::Database &db, const std::string &cn,
                        const std::string &kind) {
  auto q =
      db.stmt("SELECT COUNT(*) FROM cert_index WHERE cn_key=?1 AND kind=?2 AND "
              "status='active' AND not_after>?3 AND "
              "(not_after - ?3) * 100 > (not_after - not_before) * ?4");
  q->bind(1, cn_key(cn));
  q->bind(2, kind);
  q->bind(3, now_epoch());
  q->bind(4, static_cast<std::size_t>(app::renew_window_pct));
  q->step();
  if (q->get_size_t(0) == 0)
    return false;
  log::error("an active {} certificate for CN '{}' already exists (not yet "
             "within the {}% renewal window)",
             kind, cn, app::renew_window_pct);
  return true;
}

// Loads a stored certificate (DER blob) by its SHA-256 fingerprint.
std::optional<Botan::X509_Certificate> load_cert(store::Database &db,
                                                 const std::string &fp) {
  auto q = db.stmt("SELECT certificate FROM certificates WHERE fingerprint=?1");
  q->bind(1, fp);
  if (!q->step())
    return std::nullopt;
  const auto [blob, len] = q->get_blob(0);
  return Botan::X509_Certificate(std::vector<uint8_t>(blob, blob + len));
}

std::string ski_of(const Botan::X509_Certificate &c) {
  return Botan::hex_encode(c.subject_key_id());
}

std::string aki_of(const Botan::X509_Certificate &c) {
  return Botan::hex_encode(c.authority_key_id());
}

// The issuers above `cert`, nearest first, stopping before the self-signed
// anchor: relying parties already hold that one, and RFC 8555 wants it left
// out of a served chain. Each step resolves a certificate's aki to the ski of
// its issuer, the way path building does.
//
// One ski means one certificate. Cross-signing puts two on the same key
// and the visited set is what bounds the walk; cross-certificates make the
// issuer a graph, not a tree.
std::vector<Botan::X509_Certificate>
issuers_above(store::Database &db, Botan::X509_Certificate cert) {
  std::vector<Botan::X509_Certificate> out;
  std::unordered_set<std::string> seen{cert.fingerprint("SHA-256")};
  for (;;) {
    const std::string aki = aki_of(cert);
    if (aki.empty() || aki == ski_of(cert)) // self-signed: nothing above it
      return out;
    auto q = db.stmt("SELECT fingerprint FROM cert_index WHERE ski=?1 "
                     "ORDER BY fingerprint LIMIT 1");
    q->bind(1, aki);
    if (!q->step())
      return out;
    const std::string fp = q->get_str(0);
    if (!seen.insert(fp).second)
      return out;
    auto issuer = load_cert(db, fp);
    if (!issuer || ski_of(*issuer) == aki_of(*issuer))
      return out;
    out.push_back(*issuer);
    cert = *issuer;
  }
}

using KeyValues = std::vector<std::pair<std::string, std::string>>;

std::string join_profiles(const std::vector<std::string> &profiles) {
  std::string out;
  for (const auto &p : profiles) {
    if (!out.empty())
      out += ',';
    out += p;
  }
  return out;
}

std::vector<std::string> split_profiles(const std::string &s) {
  std::vector<std::string> out;
  for (std::size_t i = 0; i < s.size();) {
    const std::size_t end = s.find(',', i);
    out.push_back(s.substr(i, end - i));
    if (end == std::string::npos)
      break;
    i = end + 1;
  }
  return out;
}

// [ca.<purpose>] policies as one column: "server=oid;client=oid", in
// map order.
std::string
join_policies(const std::map<std::string, std::vector<std::string>> &policies) {
  std::string out;
  for (const auto &[prof, oids] : policies) {
    if (!out.empty())
      out += ';';
    out += prof + '=' + join_profiles(oids);
  }
  return out;
}

std::map<std::string, std::vector<std::string>>
split_policies(const std::string &s) {
  std::map<std::string, std::vector<std::string>> out;
  for (std::size_t i = 0; i < s.size();) {
    const std::size_t end = s.find(';', i);
    const std::string entry = s.substr(i, end - i);
    const std::size_t eq = entry.find('=');
    const std::string oids = entry.substr(eq + 1);
    out[entry.substr(0, eq)] =
        oids.empty() ? std::vector<std::string>{} : split_profiles(oids);
    if (end == std::string::npos)
      break;
    i = end + 1;
  }
  return out;
}

// The applied policy that exists once per store. Keys are dotted section
// paths.
KeyValues global_policy(const cfg::Config &c) {
  return {
      {"pki.org_name", c.pki.org_name},
      {"pki.country_code", c.pki.country_code},
      {"pki.repository_host", c.pki.repository_host},
      {"pkcs11.module", c.pkcs11.module},
  };
}

// One issuing CA's applied policy. Called for each CA a ceremony creates.
void record_policy(store::Database &db, const cfg::SigningCa &ca) {
  auto ins = db.stmt(
      std::format("INSERT INTO {} (purpose,profiles,policies,ee_key_algorithm,"
                  "ee_csr_key_algorithms,ee_valid_days,ee_simple_dn) "
                  "VALUES (?1,?2,?3,?4,?5,?6,?7)",
                  app::purpose_table));
  ins->bind(1, ca.purpose);
  ins->bind(2, join_profiles(ca.profiles));
  ins->bind(3, join_policies(ca.policies));
  ins->bind(4, ca.ee.key_algorithm);
  ins->bind(5, join_profiles(ca.ee.csr_key_algorithms));
  ins->bind(6, static_cast<std::size_t>(ca.ee.valid_days));
  ins->bind(7, static_cast<std::size_t>(ca.ee.simple_dn ? 1 : 0));
  ins->spin();
}

// Generation 1 of a CA, as the config declares it.
CaGen first_gen(const std::string &purpose, const cfg::CaFields &ca) {
  return {purpose, 1, ca.cn, ca.slug, ca.key_backend, ca.token_label};
}

// The key algorithm of a CA certificate.
const keyalg::Def &key_algorithm_of(const Botan::X509_Certificate &cert) {
  const keyalg::Def *alg = keyalg::of_key(*cert.subject_public_key());
  if (!alg)
    throw std::runtime_error(
        "The CA certificate key algorithm is not supported");
  return *alg;
}

// Records `g` as the active generation of its CA, with where its key lives.
void record_generation(store::Database &db, const CaGen &g) {
  auto ins = db.stmt("INSERT INTO ca_cert_index "
                     "(kind,purpose,gen,cn,slug,status,key_backend,"
                     "token_label) VALUES (?1,?2,?3,?4,?5,'active',?6,?7)");
  ins->bind(1, kind_of(g.purpose));
  ins->bind(2, g.purpose);
  ins->bind(3, static_cast<std::size_t>(g.gen));
  ins->bind(4, g.cn);
  ins->bind(5, g.slug);
  ins->bind(6, g.key_backend);
  ins->bind(7, g.token_label);
  ins->spin();
}

// yca's own tables, all of them: nothing else creates or alters one.
// Botan's certificate, key and revocation tables are its store class's.
void create_schema(store::Database &db) {
  db.create_table(std::format("CREATE TABLE {} ("
                              "key TEXT PRIMARY KEY, value TEXT NOT NULL)",
                              app::config_table));
  db.create_table(std::format("CREATE TABLE {} ("
                              "purpose TEXT PRIMARY KEY, profiles TEXT NOT "
                              "NULL, policies TEXT NOT NULL, ee_key_algorithm "
                              "TEXT NOT NULL, ee_csr_key_algorithms TEXT NOT "
                              "NULL, ee_valid_days INTEGER NOT NULL, "
                              "ee_simple_dn INTEGER NOT NULL)",
                              app::purpose_table));
  db.create_table(
      "CREATE TABLE cert_index ("
      "fingerprint TEXT PRIMARY KEY, cn TEXT NOT NULL, "
      // What two CNs are compared by (util::cn_key); cn is the CN as issued.
      "cn_key TEXT NOT NULL, kind TEXT NOT NULL, "
      "serial TEXT NOT NULL, not_before INTEGER NOT NULL, "
      "not_after INTEGER NOT NULL, status TEXT NOT NULL, "
      "revoked_at INTEGER NOT NULL DEFAULT 0, "
      "reason INTEGER NOT NULL DEFAULT 0, "
      "purpose TEXT NOT NULL, "
      // Subject/authority key identifiers: the issuer link a chain walk
      // follows. Empty when the certificate carries no such extension.
      "ski TEXT NOT NULL, aki TEXT NOT NULL)");
  db.create_table("CREATE TABLE ca_cert_index ("
                  "kind TEXT NOT NULL, purpose TEXT NOT NULL, "
                  "gen INTEGER NOT NULL, cn TEXT NOT NULL, "
                  "slug TEXT NOT NULL, status TEXT NOT NULL, "
                  "key_backend TEXT NOT NULL, token_label TEXT NOT NULL, "
                  "PRIMARY KEY (kind, purpose, gen))");
  db.create_table("CREATE TABLE config_history ("
                  "ts INTEGER NOT NULL, section TEXT NOT NULL, "
                  "key TEXT NOT NULL, old TEXT NOT NULL, new TEXT NOT NULL)");
  db.create_table("CREATE TABLE enrollment ("
                  "id TEXT PRIMARY KEY, role TEXT NOT NULL DEFAULT 'ee', "
                  "created INTEGER NOT NULL, nonce TEXT, "
                  "issued INTEGER NOT NULL DEFAULT 0, "
                  "validity INTEGER NOT NULL DEFAULT 0, "
                  "consumed INTEGER NOT NULL DEFAULT 1)");
  for (const char *ix :
       {"CREATE INDEX cai_kps ON ca_cert_index(kind, purpose, status)",
        "CREATE INDEX ci_na ON cert_index(not_after)",
        "CREATE INDEX ci_nb ON cert_index(not_before)",
        "CREATE INDEX ci_st ON cert_index(status, revoked_at)",
        "CREATE INDEX ci_cn ON cert_index(cn)",
        "CREATE INDEX ci_cnk ON cert_index(cn_key, kind)",
        "CREATE INDEX ci_sn ON cert_index(serial)",
        // list: expiring/expired ride (status, not_after) instead of sorting
        // every active row; the CA aliases ride (kind, not_before) instead of
        // scanning the whole index for a handful of CA generations.
        "CREATE INDEX ci_sna ON cert_index(status, not_after)",
        "CREATE INDEX ci_knb ON cert_index(kind, not_before)",
        "CREATE INDEX ci_ski ON cert_index(ski)"})
    db.stmt(ix)->spin();
  db.stmt(std::format("PRAGMA user_version = {}", app::schema_version))->spin();
}

// The CA that issues `profile`, or nullptr with the error already logged.
const cfg::SigningCa *issuer_for(const cfg::Config &config,
                                 const std::string &profile) {
  const cfg::SigningCa *ca = config.ca_for_profile(profile);
  if (!ca)
    log::error("no configured CA issues the '{}' profile", profile);
  return ca;
}

std::string_view ca_secret(const CaGen &ca, const ca::Secrets &s) {
  if (ca.key_backend == "pkcs11")
    return ca.purpose == "root" ? s.root_pin : s.pin;
  return s.passphrase;
}

// Env var(s) naming this CA's secret (for error messages). The root PIN
// falls back to the signing PIN, so name both.
std::string secret_env(const CaGen &ca) {
  if (ca.key_backend != "pkcs11")
    return app::passphrase_env;
  return ca.purpose == "root"
             ? std::format("{} (or {})", app::root_pin_env, app::pin_env)
             : std::string(app::pin_env);
}

// "passphrase"/"user PIN" for wrong-secret error messages; the two-CA
// variant covers operations that load more than one CA key.
const char *secret_word(const CaGen &ca) {
  return ca.key_backend == "pkcs11" ? "user PIN" : "passphrase";
}

const char *secret_word_both(const CaGen &a, const CaGen &b) {
  return a.key_backend == b.key_backend ? secret_word(a)
                                        : "passphrase or user PIN";
}

// One session per token label: CAs sharing a label (the single-token
// layout) share the first session opened, so several keys still cost a
// single login. Must outlive every key handed out - the keys reference
// the session.
using TokenSessions = std::map<std::string, p11::Token>;

// The session is opened with the mode the first caller asked for: a
// read-only request on an already-open read-write session gets the
// read-write one.
p11::Token &open_token(const cfg::Config &config, const ca::Secrets &secrets,
                       TokenSessions &tokens, const CaGen &ca,
                       bool read_write) {
  return tokens
      .try_emplace(ca.token_label, config, ca.token_label,
                   ca_secret(ca, secrets), read_write)
      .first->second;
}

// Adopt-or-generate one CA key on the token: use the existing keypair labeled
// `label` (validated against `curve`), or generate a fresh token-resident one.
std::shared_ptr<const Botan::Private_Key>
token_ca_key(p11::Token &token, const std::string &label,
             const std::string &curve) {
  if (auto key = token.find_keypair(label, curve)) {
    log::info("using existing token keypair '{}'", label);
    return key;
  }
  log::info("generating keypair '{}' on the token", label);
  return token.generate_keypair(label, curve);
}

// Loads one CA private key per its CA's backend: from the store
// ("internal", passphrase-encrypted) or from that CA's token, where the
// generation's slug is the key label. `tokens` owns the sessions (see
// TokenSessions).
std::shared_ptr<const Botan::Private_Key>
ca_key(const cfg::Config &config, const ca::Secrets &secrets,
       Botan::Certificate_Store_In_SQL &store,
       const Botan::X509_Certificate &cert, const CaGen &ca,
       TokenSessions &tokens) {
  if (ca.key_backend == "pkcs11") {
    auto key =
        open_token(config, secrets, tokens, ca, /*read_write=*/false)
            .find_keypair(ca.slug, std::string(key_algorithm_of(cert).group));
    if (!key)
      throw std::runtime_error(
          std::format("CA key '{}' not found on the token", ca.slug));
    return key;
  }
  return store.find_key(cert);
}

// Adopt-or-generate one CA key per its backend; an internal key is
// in-memory ECDSA that the caller persists encrypted into the store.
std::shared_ptr<const Botan::Private_Key>
make_ca_key(const cfg::Config &config, const ca::Secrets &secrets,
            TokenSessions &tokens, const CaGen &ca,
            const std::string &key_algorithm,
            Botan::RandomNumberGenerator &rng) {
  const std::string curve = keyalg::group_of(key_algorithm);
  if (ca.key_backend == "pkcs11")
    return token_ca_key(
        open_token(config, secrets, tokens, ca, /*read_write=*/true), ca.slug,
        curve);
  return std::make_shared<Botan::ECDSA_PrivateKey>(
      rng, Botan::EC_Group::from_name(curve));
}

// The certificate profile of an issuing CA: pathlen 0, the EKUs it may
// issue and the pointers at the root that signed it. Shared by every
// ceremony (see mint_ca_generation).
Botan::Extensions signing_ca_extensions(const cfg::Config &config,
                                        const cfg::SigningCa &ca,
                                        const Botan::X509_Certificate &root,
                                        const std::string &root_slug,
                                        const std::vector<uint8_t> &pub_key) {
  auto ext = ca_extensions(pub_key, std::size_t{0}, &root);
  // The union of what its profiles need, plus each profile's companion EKU
  // (profile.h), and nothing else: verifiers that intersect the EKU sets
  // along a chain refuse a leaf this CA had no business signing, and they
  // refuse it at the CA's depth even when the leaf itself looks fine.
  std::vector<Botan::OID> ekus;
  auto add = [&](const Botan::OID &oid) {
    if (std::ranges::find(ekus, oid) == ekus.end())
      ekus.push_back(oid);
  };
  for (const auto &name : ca.profiles)
    if (const profile::Def *p = profile::find(name)) {
      for (const auto &oid : eku_oids(*p))
        add(oid);
      if (!p->ca_companion_eku.empty())
        add(Botan::OID(std::string(p->ca_companion_eku)));
    }
  ext.add_new(
      std::make_unique<Botan::Cert_Extension::Extended_Key_Usage>(ekus));
  // nameConstraints, when declared. Critical, as RFC 5280 requires - a
  // verifier that cannot understand the limit must refuse the chain rather
  // than ignore it. A constrained CA also excludes every iPAddress, a name
  // type it would otherwise leave open.
  if (!ca.permitted_dns.empty() || !ca.permitted_email.empty() ||
      !ca.permitted_uri.empty())
    ext.add_new(
        std::make_unique<x509ext::Name_Constraints>(x509ext::NameConstraints{
            ca.permitted_dns, ca.permitted_email, ca.permitted_uri,
            /*exclude_all_ip=*/true}),
        true);
  add_signing_pointer_extensions(ext, config, ca, root_slug);
  return ext;
}

// The crlNumber of the CRL about to be signed: the signing time in epoch
// seconds, or the previous number plus one while the clock has not moved
// past it. Time-based so that it keeps rising (RFC 5280 5.2.3) across a
// re-init over the same CA name and key, where a counter would restart
// below the number a relying party has cached. `prev` is nullptr for the
// first CRL of a generation.
Botan::BigInt next_crl_number(const Botan::X509_CRL *prev) {
  const Botan::BigInt now = Botan::BigInt::from_u64(now_epoch());
  if (!prev || !prev->crl_number_bigint())
    return now;
  return std::max(now, *prev->crl_number_bigint() + 1);
}

// "#<crlNumber>" of a CRL yca signed, for the log.
std::string crl_tag(const Botan::X509_CRL &crl) {
  return "#" +
         crl.crl_number_bigint().value_or(Botan::BigInt()).to_dec_string();
}

// The published artifacts of one CA generation: certificate (PEM for the
// store's own lookups, DER for the repository) plus an empty signed CRL, so
// the CDP URL resolves before any revocation.
bool write_ca_artifacts(const fs::path &ca_dir, const std::string &slug,
                        const Botan::X509_Certificate &cert,
                        Botan::X509_CA &issuer, int crl_horizon,
                        Botan::RandomNumberGenerator &rng) {
  return write_pem(ca_dir / (slug + ".pem"), cert) &&
         write_der(ca_dir / (slug + ".crt"), cert) &&
         write_der(ca_dir / (slug + ".crl"),
                   issuer.make_crl({}, next_crl_number(nullptr), rng,
                                   std::chrono::system_clock::now(),
                                   std::chrono::seconds(
                                       crl_next_update(cert, crl_horizon))));
}

bool create(const cfg::Config &config, const fs::path &db_path,
            const ca::Secrets &secrets) {
  Botan::AutoSeeded_RNG rng;

  const CaGen root = first_gen("root", config.root);
  TokenSessions tokens;
  auto root_key = make_ca_key(config, secrets, tokens, root,
                              config.root.key_algorithm, rng);

  // The anchor, self-signed. Not via X509::create_self_signed_cert (see
  // detail::subject_dn): assembled here, issuer DN equal to the subject.
  const auto now = Clock::now();
  const std::vector<uint8_t> root_pub = Botan::X509::BER_encode(*root_key);
  auto root_signer = Botan::X509_Object::choose_sig_format(
      *root_key, rng, signature_digest(*root_key), "");
  const Botan::X509_DN root_dn =
      subject_dn(config.pki, config.root.cn, /*simple=*/false);
  auto root_cert = Botan::X509_CA::make_cert(
      *root_signer, rng, root_signer->algorithm_identifier(), root_pub,
      Botan::X509_Time(now),
      Botan::X509_Time(now + std::chrono::days(config.root.valid_days)),
      root_dn, root_dn, ca_extensions(root_pub, std::nullopt, nullptr));

  // One generation-1 certificate per declared issuing CA, all signed in
  // this single root ceremony.
  struct Minted {
    const cfg::SigningCa *cfg;
    std::shared_ptr<const Botan::Private_Key> key;
    Botan::X509_Certificate cert;
  };
  Botan::X509_CA issuer(root_cert, *root_key, signature_digest(*root_key), rng);
  std::vector<Minted> minted;
  for (const auto &[purpose, ca] : config.cas) {
    auto key = make_ca_key(config, secrets, tokens, first_gen(purpose, ca),
                           ca.key_algorithm, rng);
    const std::vector<uint8_t> pub = Botan::X509::BER_encode(*key);
    auto cert = Botan::X509_CA::make_cert(
        issuer.signature_op(), rng, issuer.algorithm_identifier(), pub,
        Botan::X509_Time(now),
        Botan::X509_Time(now + std::chrono::days(ca.valid_days)),
        root_cert.subject_dn(), subject_dn(config.pki, ca.cn, /*simple=*/false),
        signing_ca_extensions(config, ca, root_cert, config.root.slug, pub));
    minted.push_back({&ca, std::move(key), std::move(cert)});
  }

  auto db = open_store(db_path);
  // 0600: holds the encrypted CA keys, and the store must stay writable.
  set_perms(db_path, fs::perms::owner_read | fs::perms::owner_write);
  // New stores start in WAL directly (see begin_write).
  db->stmt("PRAGMA journal_mode=WAL")->spin();
  Botan::Certificate_Store_In_SQL store(db, secrets.passphrase, rng);
  store.insert_cert(root_cert);
  // pkcs11 keys never leave their token; internal keys persist encrypted.
  if (root.key_backend == "internal")
    store.insert_key(root_cert, *root_key);
  for (const Minted &m : minted) {
    store.insert_cert(m.cert);
    if (m.cfg->key_backend == "internal")
      store.insert_key(m.cert, *m.key);
  }

  create_schema(*db);
  for (const auto &[k, v] : global_policy(config)) {
    auto cins = db->stmt(std::format(
        "INSERT INTO {} (key, value) VALUES (?1, ?2)", app::config_table));
    cins->bind(1, k);
    cins->bind(2, v);
    cins->spin();
  }
  for (const auto &[purpose, ca] : config.cas)
    record_policy(*db, ca);

  index_cert(*db, root_cert, "root", "root");
  record_generation(*db, root);
  for (const Minted &m : minted) {
    index_cert(*db, m.cert, "signing", m.cfg->purpose);
    record_generation(*db, first_gen(m.cfg->purpose, *m.cfg));
  }

  const fs::path ca_dir = db_path.parent_path() / "ca";
  fs::create_directories(ca_dir);
  set_perms(ca_dir, fs::perms::owner_all);
  if (!write_ca_artifacts(ca_dir, config.root.slug, root_cert, issuer,
                          app::root_crl_next_update_days, rng))
    log::warn("could not write the root artifacts under {}", ca_dir.string());
  std::string names;
  for (const Minted &m : minted) {
    Botan::X509_CA self(m.cert, *m.key, signature_digest(*m.key), rng);
    if (!write_ca_artifacts(ca_dir, m.cfg->slug, m.cert, self,
                            app::crl_next_update_days, rng))
      log::warn("could not write the artifacts of '{}' under {}", m.cfg->cn,
                ca_dir.string());
    names += std::format("{}{} ({})", names.empty() ? "" : ", ", m.cfg->cn,
                         m.cfg->purpose);
  }

  log::info("created two-tier ECDSA certificate authority: {} (root), {}",
            config.root.cn, names);
  return true;
}

// Both root ceremonies need the root key and the new CA's own secret.
bool ceremony_secrets_ok(const CaGen &root, const CaGen &next,
                         const Secrets &secrets, const char *what) {
  if (ca_secret(root, secrets).empty()) {
    log::error("{} not set (the root key signs {})", secret_env(root), what);
    return false;
  }
  if (ca_secret(next, secrets).empty()) {
    log::error("{} not set (the new CA key needs it)", secret_env(next));
    return false;
  }
  return true;
}

struct MintedGen {
  Botan::X509_Certificate cert;
  std::shared_ptr<const Botan::Private_Key> key;
};

// One root ceremony minting generation `next` of the issuing CA described
// by `ca_cfg`: brings the root key online, creates the new CA key, signs
// the certificate and publishes its artifacts. Shared by `add signing-ca`
// (generation 1 of a new purpose) and `renew signing-ca` (the successor of
// an existing one) - the same ceremony, differing only in what the caller
// records afterwards, so the caller owns the transaction.
std::optional<MintedGen>
mint_ca_generation(const cfg::Config &config, const fs::path &store_dir,
                   const Secrets &secrets, const cfg::SigningCa &ca_cfg,
                   const CaGen &root, const CaGen &next,
                   Botan::Certificate_Store_In_SQL &store,
                   Botan::RandomNumberGenerator &rng) {
  const fs::path ca_dir = store_dir / "ca";

  auto root_cert = load_ca_cert(store_dir, root.slug);
  if (!root_cert) {
    log::error("root CA cert not found under {}", ca_dir.string());
    return std::nullopt;
  }
  // A CA may no more outlive its issuer than a leaf may: a root too close
  // to its own notAfter must itself be rotated first.
  if (outlives_issuer(*root_cert, std::chrono::seconds(
                                      std::chrono::days(ca_cfg.valid_days))))
    return std::nullopt;

  TokenSessions tokens;
  std::shared_ptr<const Botan::Private_Key> root_key, new_key;
  try {
    // Read-write sessions: with a pkcs11 backend the new generation's
    // keypair is generated on its token under its own label (adopted if a
    // previous attempt left it there).
    if (root.key_backend == "pkcs11")
      root_key = token_ca_key(
          open_token(config, secrets, tokens, root, /*read_write=*/true),
          root.slug, std::string(key_algorithm_of(*root_cert).group));
    else
      root_key = store.find_key(*root_cert);
    new_key =
        make_ca_key(config, secrets, tokens, next, ca_cfg.key_algorithm, rng);
  } catch (const std::exception &e) {
    log::error("cannot load the CA keys (wrong {}?): {}",
               secret_word_both(root, next), e.what());
    return std::nullopt;
  }
  if (!root_key || !new_key) {
    log::error("root key missing from store");
    return std::nullopt;
  }

  Botan::X509_CA issuer(*root_cert, *root_key, signature_digest(*root_key),
                        rng);
  const auto tp = Clock::now();
  const std::vector<uint8_t> pub = Botan::X509::BER_encode(*new_key);
  auto cert = Botan::X509_CA::make_cert(
      issuer.signature_op(), rng, issuer.algorithm_identifier(), pub,
      Botan::X509_Time(tp),
      Botan::X509_Time(tp + std::chrono::days(ca_cfg.valid_days)),
      root_cert->subject_dn(),
      subject_dn(config.pki, next.cn, /*simple=*/false),
      signing_ca_extensions(config, ca_cfg, *root_cert, root.slug, pub));

  // Artifacts before the database: an interrupted ceremony that leaves
  // files behind is recoverable (the next run replaces them), while an
  // active generation without a published certificate would break issuance.
  Botan::X509_CA self(cert, *new_key, signature_digest(*new_key), rng);
  if (!write_ca_artifacts(ca_dir, next.slug, cert, self,
                          app::crl_next_update_days, rng)) {
    log::error("could not write the new CA artifacts under {}",
               ca_dir.string());
    return std::nullopt;
  }
  return MintedGen{std::move(cert), std::move(new_key)};
}

// Resolves a CA selector to a generation CN: a literal CN passes through,
// "root-ca" and "<purpose>-ca" name that CA's active generation.
// "signing-ca" keeps working while exactly one issuing CA exists; with
// several it names nothing in particular and the aliases are listed
// instead. Empty on failure, with the error already logged.
std::string resolve_ca_cn(store::Database &db, const cfg::Config &config,
                          const std::string &selector) {
  if (selector == "root-ca")
    return active_ca(db, "root").cn;
  if (selector.ends_with("-ca")) {
    const std::string purpose = selector.substr(0, selector.size() - 3);
    if (config.ca(purpose))
      return active_ca(db, purpose).cn;
  }
  if (selector == "signing-ca") {
    if (config.cas.size() == 1)
      return active_ca(db, config.cas.begin()->first).cn;
    std::string aliases;
    for (const auto &[purpose, ca] : config.cas)
      aliases += std::format("{}{}-ca", aliases.empty() ? "" : ", ", purpose);
    log::error("'signing-ca' is ambiguous with more than one issuing CA; "
               "use one of: {})",
               aliases, selector);
    return {};
  }
  return selector; // a literal generation CN
}

// Runtime twin of the CN uniqueness check in cfg::load.
bool cn_is_taken(store::Database &db, const CaGen &root,
                 const std::string &cn) {
  if (cn == root.cn || gen_by_cn(db, "signing", cn) ||
      gen_by_cn(db, "root", cn)) {
    log::error("CN '{}' already names a CA generation; pick another", cn);
    return true;
  }
  return false;
}

// The file's own slug checks see only the prefixes it declares today; a
// prefix edited since an earlier ceremony can land on a recorded slug, and
// with it on that generation's artifacts and token key.
bool slug_is_taken(store::Database &db, const CaGen &next) {
  auto q = db.stmt("SELECT 1 FROM ca_cert_index WHERE slug=?1");
  q->bind(1, next.slug);
  if (!q->step())
    return false;
  log::error("slug '{}' already names a CA generation; change slug_prefix in "
             "[ca.{}]",
             next.slug, next.purpose);
  return true;
}

bool store_holds(store::Database &db, const std::string &purpose) {
  auto q = db.stmt(
      std::format("SELECT 1 FROM {} WHERE purpose=?1", app::purpose_table));
  q->bind(1, purpose);
  return q->step();
}

} // namespace

bool is_initialized(const fs::path &store_dir) {
  const fs::path db = store_path(store_dir);

  std::error_code ec;
  if (!fs::exists(db, ec)) {
    if (ec)
      log::fatal("filesystem error: {}: {}", db.c_str(), ec.message());
    return false; // will initialize
  }

  try {
    auto h = open_store(db);
    // A finished ceremony recorded the root and at least one issuing CA.
    auto recorded = [&](const char *kind) {
      auto s = h->stmt("SELECT 1 FROM ca_cert_index WHERE kind=?1 LIMIT 1");
      s->bind(1, kind);
      return s->step();
    };
    return recorded("root") && recorded("signing");
  } catch (const StoreVersionError &) {
    throw;
  } catch (const std::exception &) {
    return false; // unreadable store => not initialized
  }
}

bool init(const cfg::Config &config, const fs::path &store_dir,
          const Secrets &secrets) {
  const fs::path db_path = store_path(store_dir);
  if (is_initialized(store_dir)) {
    log::error("already initialized ({})", db_path.string());
    return false;
  }
  // Whatever else occupies store_dir (a truncated db, stray leftovers) is
  // the operator's to move or back up - the filesystem is left alone.
  std::error_code ec;
  const bool present = fs::exists(store_dir, ec);
  const bool usable = !present || (fs::is_directory(store_dir, ec) &&
                                   fs::is_empty(store_dir, ec));
  if (ec)
    log::fatal("filesystem error: {}: {}", store_dir.c_str(), ec.message());
  if (!usable) {
    log::error("{} exists but is not an initialized store; move it away and "
               "re-run '{} init'",
               store_dir.string(), app::name);
    return false;
  }

  // The CA secrets are settled before anything touches the filesystem: a
  // failed precondition must not leave a store_dir (or a log file) behind.
  std::vector<CaGen> gens{first_gen("root", config.root)};
  for (const auto &[purpose, ca] : config.cas)
    gens.push_back(first_gen(purpose, ca));
  Secrets eff = secrets;
  for (const CaGen &ca : gens) // a token PIN cannot be invented
    if (ca.key_backend == "pkcs11" && ca_secret(ca, eff).empty()) {
      log::error("{} not set (token user PIN)", secret_env(ca));
      return false;
    }
  std::string generated;
  const bool any_internal =
      std::any_of(gens.begin(), gens.end(),
                  [](const CaGen &ca) { return ca.key_backend == "internal"; });
  if (any_internal && eff.passphrase.empty()) {
    Botan::AutoSeeded_RNG rng;
    std::vector<uint8_t> raw(app::passphrase_bytes);
    rng.randomize(raw.data(), raw.size());
    generated = Botan::hex_encode(raw);
    eff.passphrase = generated;
    log::to_stdout(
        "\n"
        "┌ CA_STORE_PASSPHRASE (shown once) ────────────────────────────────┐\n"
        "\n"
        "  {}\n"
        "\n"
        "└──────────────────────────────────────────────────────────────────┘"
        "\n",
        generated);
  }

  fs::create_directories(store_dir);
  set_perms(store_dir, fs::perms::owner_all);
  try {
    return create(config, db_path, eff);
  } catch (const std::exception &e) {
    log::error("CA init failed: {}", e.what());
    return false;
  }
}

bool add_signing_ca(const cfg::Config &config, const fs::path &store_dir,
                    const Secrets &secrets, const std::string &purpose) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  if (purpose.empty()) {
    log::error("--purpose is required (the [ca.<purpose>] section to create)");
    return false;
  }
  // The file declares what may exist; the store records what does. This
  // command is exactly the gap between the two.
  const cfg::SigningCa *ca_cfg = config.ca(purpose);
  if (!ca_cfg) {
    log::error("no [ca.{}] section in {}.toml; declare it first", purpose,
               app::name);
    return false;
  }
  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);

  if (store_holds(*dbh, purpose)) {
    log::error("the store already holds CA '{}'; use '{} renew signing-ca "
               "--purpose {}' to rotate it",
               purpose, app::name, purpose);
    return false;
  }

  const CaGen root = active_ca(*dbh, "root");
  const CaGen next = first_gen(purpose, *ca_cfg);
  if (!ceremony_secrets_ok(root, next, secrets, "the new CA") ||
      cn_is_taken(*dbh, root, next.cn) || slug_is_taken(*dbh, next))
    return false;

  auto minted = mint_ca_generation(config, store_dir, secrets, *ca_cfg, root,
                                   next, store, rng);
  if (!minted)
    return false;

  begin_write(*dbh);
  store.insert_cert(minted->cert);
  if (ca_cfg->key_backend == "internal")
    store.insert_key(minted->cert, *minted->key);
  index_cert(*dbh, minted->cert, "signing", purpose);
  record_policy(*dbh, *ca_cfg);
  record_generation(*dbh, next);
  commit_write(*dbh);

  log::info("added issuing CA '{}' ({}) as {}, issuing {}", next.cn, purpose,
            next.slug, join_profiles(ca_cfg->profiles));
  log::to_stdout("{}", next.cn);
  return true;
}

bool renew_signing_ca(const cfg::Config &config, const fs::path &store_dir,
                      const Secrets &secrets, const std::string &purpose,
                      const std::string &new_cn) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  // The file describes the generation about to be created.
  const cfg::SigningCa *ca_cfg = config.ca(purpose);
  if (!ca_cfg) {
    log::error("no [ca.{}] section in {}.toml", purpose, app::name);
    return false;
  }
  if (new_cn.empty()) {
    log::error("--new-cn is required (the new generation's common name)");
    return false;
  }
  if (utf8_chars(new_cn) > app::max_cn_chars) {
    log::error("--new-cn must be at most {} characters (RFC 5280): '{}'",
               app::max_cn_chars, new_cn);
    return false;
  }

  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);
  if (!store_holds(*dbh, purpose)) {
    log::error("no CA named '{}'", purpose);
    return false;
  }

  const CaGen root = active_ca(*dbh, "root");
  const CaGen incumbent = active_ca(*dbh, purpose);
  const CaGen next{purpose,
                   incumbent.gen + 1,
                   new_cn,
                   ca_cfg->slug_prefix + std::to_string(incumbent.gen + 1),
                   ca_cfg->key_backend,
                   ca_cfg->token_label};
  if (!ceremony_secrets_ok(root, next, secrets, "the new generation") ||
      cn_is_taken(*dbh, root, new_cn) || slug_is_taken(*dbh, next))
    return false;

  const fs::path pem = store_dir / "ca" / (next.slug + ".pem");
  if (fs::exists(pem))
    log::warn("{} exists from an unfinished renewal; replacing it",
              pem.string());

  auto minted = mint_ca_generation(config, store_dir, secrets, *ca_cfg, root,
                                   next, store, rng);
  if (!minted)
    return false;
  const Botan::X509_Certificate &cert = minted->cert;

  begin_write(*dbh);
  store.insert_cert(cert);
  if (ca_cfg->key_backend == "internal")
    store.insert_key(cert, *minted->key);
  index_cert(*dbh, cert, "signing", next.purpose);
  // Only this CA's lineage retires: a rotation of one issuing CA leaves
  // every other purpose alone.
  auto retire = dbh->stmt("UPDATE ca_cert_index SET status='retiring' "
                          "WHERE purpose=?1 AND status='active'");
  retire->bind(1, next.purpose);
  retire->spin();
  record_generation(*dbh, next);
  commit_write(*dbh);

  log::info("renewed the signing CA: generation {} '{}' ({}) is now active; "
            "'{}' is retiring and keeps publishing its CRL",
            next.gen, next.cn, next.slug, incumbent.cn);
  log::to_stdout("{}", next.cn);
  return true;
}

std::optional<cfg::Config> load_config(const fs::path &store_dir) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db))
    return std::nullopt;
  auto dbh = open_store(db);
  std::map<std::string, std::string> m;
  auto sel =
      dbh->stmt(std::format("SELECT key, value FROM {}", app::config_table));
  while (sel->step())
    m.emplace(sel->get_str(0), sel->get_str(1));
  if (m.empty())
    return std::nullopt;

  auto S = [&](const char *k) {
    auto it = m.find(k);
    return it != m.end() ? it->second : std::string();
  };
  cfg::Config c;
  c.pki.org_name = S("pki.org_name");
  c.pki.country_code = S("pki.country_code");
  c.pki.repository_host = S("pki.repository_host");
  c.pkcs11.module = S("pkcs11.module");

  auto cas = dbh->stmt(
      std::format("SELECT purpose,profiles,policies,ee_key_algorithm,"
                  "ee_csr_key_algorithms,ee_valid_days,ee_simple_dn FROM {}",
                  app::purpose_table));
  while (cas->step()) {
    cfg::SigningCa ca;
    ca.purpose = cas->get_str(0);
    ca.profiles = split_profiles(cas->get_str(1));
    ca.policies = split_policies(cas->get_str(2));
    ca.ee.key_algorithm = cas->get_str(3);
    ca.ee.csr_key_algorithms = split_profiles(cas->get_str(4));
    ca.ee.valid_days = static_cast<int>(cas->get_size_t(5));
    ca.ee.simple_dn = cas->get_size_t(6) != 0;
    c.cas.emplace(ca.purpose, std::move(ca));
  }
  // An initialized store always holds at least one issuing CA; without one
  // nothing downstream (config.signing()) has an issuer to name.
  if (c.cas.empty())
    return std::nullopt;
  return c;
}

namespace {

// The permitted nameConstraints subtrees of one name type, sorted.
std::vector<std::string> permitted_names(const Botan::X509_Certificate &cert,
                                         Botan::GeneralName::NameType type) {
  std::vector<std::string> out;
  for (const auto &s : cert.name_constraints().permitted())
    if (s.base().type_code() == type)
      out.push_back(s.base().name());
  std::ranges::sort(out);
  return out;
}

std::string listed(std::vector<std::string> v) {
  std::ranges::sort(v);
  return v.empty() ? "none" : join_profiles(v);
}

int lifetime_days(const Botan::X509_Certificate &cert) {
  return static_cast<int>((cert.not_after().time_since_epoch() -
                           cert.not_before().time_since_epoch()) /
                          (24 * 60 * 60));
}

// The slug without its generation number.
std::string slug_prefix_of(const CaGen &g) {
  const std::string gen = std::to_string(g.gen);
  return g.slug.ends_with(gen) ? g.slug.substr(0, g.slug.size() - gen.size())
                               : g.slug;
}

} // namespace

ConfigDiff config_diff(const cfg::Config &file, const cfg::Config &applied,
                       const fs::path &store_dir) {
  ConfigDiff d;
  auto dbh = open_store(store_path(store_dir));
  auto differs = [](std::vector<std::string> &out, const std::string &where,
                    const std::string &from, const std::string &to) {
    if (from != to)
      out.push_back(std::format("{}: {} -> {}", where, from, to));
  };
  auto pend = [&](const std::string &section, const std::string &key,
                  const std::string &from, std::string to,
                  std::string_view note = "") {
    if (from == to)
      return;
    to += note;
    d.pending.push_back(
        std::format("[{}] {}: {} -> {}", section, key, from, to));
    d.changes.push_back({section, key, from, to});
  };
  auto num = [](int v) { return std::to_string(v); };
  auto flag = [](bool v) { return std::string(v ? "true" : "false"); };

  // Issuance policy: what the store applies against what the file asks.
  pend("pki", "org_name", applied.pki.org_name, file.pki.org_name);
  pend("pki", "country_code", applied.pki.country_code, file.pki.country_code);
  pend("pki", "repository_host", applied.pki.repository_host,
       file.pki.repository_host);
  pend("pkcs11", "module",
       applied.pkcs11.module.empty() ? "none" : applied.pkcs11.module,
       file.pkcs11.module.empty() ? "none" : file.pkcs11.module);

  // The root has no ceremony after init: the file can only repeat it.
  const CaGen root = active_ca(*dbh, "root");
  if (const auto cert = load_ca_cert(store_dir, root.slug)) {
    const char *is = "the root certificate";
    auto fact = [&](const char *key, const std::string &in_file,
                    const std::string &real, const char *where) {
      if (in_file != real)
        d.mismatched.push_back(std::format("[root] {}: {} in {}.toml, {} in {}",
                                           key, in_file, app::name, real,
                                           where));
    };
    fact("cn", file.root.cn, root.cn, is);
    fact("key_algorithm", file.root.key_algorithm,
         std::string(key_algorithm_of(*cert).id), is);
    fact("valid_days", num(file.root.valid_days), num(lifetime_days(*cert)),
         is);
    fact("slug_prefix", file.root.slug_prefix, slug_prefix_of(root),
         "the store");
    fact("key_backend", file.root.key_backend, root.key_backend, "the store");
    fact("token_label",
         file.root.token_label.empty() ? "none" : file.root.token_label,
         root.token_label.empty() ? "none" : root.token_label, "the store");
  }

  for (const auto &[purpose, ca] : file.cas) {
    const std::string sec = "[ca." + purpose + "] ";
    const auto it = applied.cas.find(purpose);
    if (it == applied.cas.end()) {
      d.not_created.push_back("[ca." + purpose + "]");
      continue;
    }
    const cfg::SigningCa &was = it->second;
    const std::string name = "ca." + purpose;
    pend(name, "profiles", listed(was.profiles), listed(ca.profiles));
    pend(name, "policies",
         was.policies.empty() ? "none" : join_policies(was.policies),
         ca.policies.empty() ? "none" : join_policies(ca.policies));
    pend(name + ".ee", "key_algorithm", was.ee.key_algorithm,
         ca.ee.key_algorithm);
    // A list that gains an algorithm accepts keys it refused before.
    const bool more = std::ranges::any_of(
        ca.ee.csr_key_algorithms, [&](const std::string &id) {
          return std::ranges::find(was.ee.csr_key_algorithms, id) ==
                 was.ee.csr_key_algorithms.end();
        });
    pend(name + ".ee", "csr_key_algorithms", listed(was.ee.csr_key_algorithms),
         listed(ca.ee.csr_key_algorithms), more ? " (widens)" : "");
    pend(name + ".ee", "valid_days", num(was.ee.valid_days),
         num(ca.ee.valid_days),
         ca.ee.valid_days > was.ee.valid_days ? " (widens)" : "");
    pend(name + ".ee", "simple_dn", flag(was.ee.simple_dn),
         flag(ca.ee.simple_dn));

    // The CN names generation 1 only; later ones are named by renew.
    auto first = dbh->stmt("SELECT cn FROM ca_cert_index WHERE "
                           "kind='signing' AND purpose=?1 AND gen=1");
    first->bind(1, purpose);
    if (first->step() && first->get_str(0) != ca.cn)
      d.mismatched.push_back(
          std::format("{}cn: {} in {}.toml, {} in generation 1", sec, ca.cn,
                      app::name, first->get_str(0)));

    // What the next renew would change against the active generation.
    const CaGen g = active_ca(*dbh, purpose);
    const auto cert = load_ca_cert(store_dir, g.slug);
    if (!cert)
      continue;
    // Policy the active certificate cannot back waits for a generation.
    for (const auto &profile : ca.profiles)
      if (const profile::Def *def = profile::find(profile))
        for (const auto &lack : not_covered(*cert, ca, *def))
          d.blocked.push_back(sec + "the active CA certificate " + lack);
    using T = Botan::GeneralName::NameType;
    differs(d.next_gen, sec + "key_algorithm",
            std::string(key_algorithm_of(*cert).id), ca.key_algorithm);
    differs(d.next_gen, sec + "valid_days", num(lifetime_days(*cert)),
            num(ca.valid_days));
    differs(d.next_gen, sec + "slug_prefix", slug_prefix_of(g), ca.slug_prefix);
    differs(d.next_gen, sec + "key_backend", g.key_backend, ca.key_backend);
    differs(d.next_gen, sec + "token_label",
            g.token_label.empty() ? "none" : g.token_label,
            ca.token_label.empty() ? "none" : ca.token_label);
    differs(d.next_gen, sec + "permitted_dns",
            listed(permitted_names(*cert, T::DNS)), listed(ca.permitted_dns));
    differs(d.next_gen, sec + "permitted_email",
            listed(permitted_names(*cert, T::RFC822)),
            listed(ca.permitted_email));
    differs(d.next_gen, sec + "permitted_uri",
            listed(permitted_names(*cert, T::URI)), listed(ca.permitted_uri));
  }

  // A section gone from the file: the CA still answers for what is live.
  const std::size_t now = now_epoch();
  const bool any_kept =
      std::ranges::any_of(applied.cas, [&](const auto &entry) {
        return file.cas.contains(entry.first);
      });
  for (const auto &[purpose, was] : applied.cas) {
    if (file.cas.contains(purpose))
      continue;
    std::string live;
    for (const CaGen &g : live_cas(*dbh, "signing")) {
      const auto cert = load_ca_cert(store_dir, g.slug);
      if (g.purpose == purpose && cert &&
          static_cast<std::size_t>(cert->not_after().time_since_epoch()) > now)
        live += (live.empty() ? "" : ", ") + g.slug;
    }
    // Without an applied CA the store reads as not initialized.
    if (live.empty() && !any_kept) {
      d.mismatched.push_back(std::format(
          "[ca.{}]: not in {}.toml, but no other issuing CA exists; run '{} "
          "add signing-ca' for its successor first",
          purpose, app::name, app::name));
    } else if (live.empty()) {
      d.pending.push_back(std::format("[ca.{}]: removed", purpose));
      d.changes.push_back({"ca." + purpose, "", "present", "removed"});
    } else
      d.mismatched.push_back(
          std::format("[ca.{}]: not in {}.toml, but {} is not expired", purpose,
                      app::name, live));
  }
  return d;
}

bool config_apply(const cfg::Config &file, const fs::path &store_dir,
                  ConfigDiff &d) {
  auto dbh = open_store(store_path(store_dir));
  begin_write(*dbh);
  const auto applied = load_config(store_dir);
  if (!applied)
    return false;
  d = config_diff(file, *applied, store_dir);
  if (!d.mismatched.empty() || !d.blocked.empty())
    return false;

  // The file's policy replaces the applied one, section by section; a CA
  // no ceremony has created yet has no row to replace.
  for (const auto &[k, v] : global_policy(file)) {
    auto up = dbh->stmt(
        std::format("INSERT OR REPLACE INTO {} (key, value) VALUES (?1, ?2)",
                    app::config_table));
    up->bind(1, k);
    up->bind(2, v);
    up->spin();
  }
  for (const auto &[purpose, was] : applied->cas) {
    auto del = dbh->stmt(
        std::format("DELETE FROM {} WHERE purpose=?1", app::purpose_table));
    del->bind(1, purpose);
    del->spin();
    if (const cfg::SigningCa *ca = file.ca(purpose))
      record_policy(*dbh, *ca);
  }
  const std::size_t now = now_epoch();
  for (const ConfigDiff::Change &c : d.changes) {
    auto h = dbh->stmt("INSERT INTO config_history (ts,section,key,old,new) "
                       "VALUES (?1,?2,?3,?4,?5)");
    h->bind(1, now);
    h->bind(2, c.section);
    h->bind(3, c.key);
    h->bind(4, c.from);
    h->bind(5, c.to);
    h->spin();
  }
  commit_write(*dbh);
  for (const auto &line : d.pending)
    log::info("config applied: {}", line);
  return true;
}

namespace {

bool check_valid_override(const cfg::SigningCa &ca, std::chrono::seconds v) {
  if (v >= std::chrono::minutes(app::min_valid_override_minutes) &&
      v <= std::chrono::days(ca.ee.valid_days))
    return true;
  log::error("--valid must be in [{}m, {}d] (up to [ca.{}.ee] valid_days)",
             app::min_valid_override_minutes, ca.ee.valid_days, ca.purpose);
  return false;
}

} // namespace

Issuance issue_ee(const cfg::Config &config, const fs::path &store_dir,
                  const Secrets &secrets, const std::string &profile,
                  const std::string &requested_cn,
                  const std::vector<San> &extra_sans,
                  std::optional<std::chrono::seconds> valid_override) {
  const profile::Def *prof = profile_def(profile);
  if (!prof)
    return false;
  const std::string cn = canonical_cn(profile, requested_cn);
  // A profile whose key must never reach the CA is CSR-only: `create`
  // would generate it here and leave it on disk.
  if (prof->csr_only) {
    log::error("the '{}' profile is issued from a CSR only", profile);
    return false;
  }
  // The CN names the files under ee/, so a '/' would write outside it.
  if (has_control(cn) || cn.contains('/')) {
    log::error("--cn must not contain control characters or '/': '{}'", cn);
    return false;
  }
  if (utf8_chars(cn) > app::max_cn_chars) {
    log::error("--cn must be at most {} characters (RFC 5280): '{}'",
               app::max_cn_chars, cn);
    return false;
  }
  // The profile picks the issuer, and with it the EE policy: curve and
  // validity ceiling belong to the CA that will sign.
  const cfg::SigningCa *ca_cfg = issuer_for(config, profile);
  if (!ca_cfg)
    return false;
  const std::chrono::seconds validity = valid_override.value_or(
      std::chrono::seconds(std::chrono::days(ca_cfg->ee.valid_days)));
  if (valid_override && !check_valid_override(*ca_cfg, *valid_override))
    return false;

  std::vector<San> sans;
  switch (prof->subject) {
  case profile::Subject::DnsCn:
    // The CN becomes a dNSName SAN (IA5String): hostname ASCII only. Other
    // profiles keep the CN DN-only (UTF8String), so it is free-form.
    if (!dns_safe(cn)) {
      log::error("{} CN must be a DNS host name (IDN: use punycode): '{}'",
                 profile, cn);
      return false;
    }
    sans.push_back({San::Type::Dns, cn});
    break;
  case profile::Subject::RequireSan:
    if (extra_sans.empty()) {
      log::error("the '{}' profile requires at least one --san", profile);
      return false;
    }
    break;
  case profile::Subject::EmailMatchingCn:
    // The mailbox is the identity: it must be in the certificate as an
    // rfc822Name, and the CN must name the same mailbox.
    if (std::none_of(extra_sans.begin(), extra_sans.end(), [&](const San &s) {
          return s.type == San::Type::Email && s.value == cn;
        })) {
      log::error("the '{}' profile requires --san email:<cn>", profile);
      return false;
    }
    break;
  case profile::Subject::SpiffeId:
    // The SPIFFE ID is the identity: valid_uri_san holds it to the profile,
    // and the one-URI rule below makes it the only one.
    if (std::none_of(extra_sans.begin(), extra_sans.end(),
                     [](const San &s) { return s.type == San::Type::Uri; })) {
      log::error("the '{}' profile requires --san uri:<SPIFFE ID>", profile);
      return false;
    }
    break;
  }
  sans.insert(sans.end(), extra_sans.begin(), extra_sans.end());

  for (const auto &s : sans) {
    if (s.type == San::Type::Dns && !dns_safe(s.value)) {
      log::error("--san dns must be an ASCII hostname (IDN: use punycode): {}",
                 s.value);
      return false;
    }
    if (s.type == San::Type::Email && !ascii_graphic(s.value)) {
      log::error("--san email must be printable ASCII (IA5String): {}",
                 s.value);
      return false;
    }
    if (s.type == San::Type::Uri && !valid_uri_san(s.value, *prof))
      return false;
  }
  // At most one URI SAN: an X509-SVID "MUST contain exactly one URI SAN,
  // and by extension, exactly one SPIFFE ID" - a second one would make
  // the certificate unusable as an SVID.
  if (std::count_if(sans.begin(), sans.end(), [](const San &s) {
        return s.type == San::Type::Uri;
      }) > 1) {
    log::error("at most one --san uri per certificate (an X509-SVID carries "
               "exactly one URI SAN)");
    return false;
  }

  Botan::AlternativeName an;
  for (const auto &s : sans) {
    try {
      switch (s.type) {
      case San::Type::Dns:
        an.add_dns(s.value);
        break;
      case San::Type::Email:
        an.add_email(s.value);
        break;
      case San::Type::Ip:
        if (auto v = parse_ipv4(s.value)) {
          an.add_ipv4_address(Botan::IPv4Address(*v));
        } else {
          log::error("invalid IPv4 in --san: {}", s.value);
          return false;
        }
        break;
      case San::Type::Uri:
        an.add_uri(s.value);
        break;
      }
    } catch (const Botan::Exception &e) {
      // Botan parses a name again to encode it, more strictly than above.
      log::error("--san value '{}' cannot be encoded: {}", s.value, e.what());
      return false;
    }
  }

  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }

  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);

  const CaGen sign = active_ca(*dbh, ca_cfg->purpose);
  if (ca_secret(sign, secrets).empty()) {
    log::error("{} not set (required to sign with the CA)", secret_env(sign));
    return false;
  }
  auto sign_cert = load_ca_cert(store_dir, sign.slug);
  if (!sign_cert) {
    log::error("signing CA cert not found under {}",
               (store_dir / "ca").string());
    return false;
  }
  // The trust anchor of the post-sign validation (see release_ee).
  auto root_cert = load_ca_cert(store_dir, active_ca(*dbh, "root").slug);
  if (!root_cert) {
    log::error("root CA cert not found under {}", (store_dir / "ca").string());
    return false;
  }
  if (outlives_issuer(*sign_cert, validity))
    return false;
  if (!precheck_ee(*sign_cert, an, *ca_cfg, *prof))
    return Refusal::Constraints;

  // Fail fast before the signing key lookup (seconds on NK HSM): uniqueness
  // is answerable from cert_index alone. The write lock below repeats the
  // check authoritatively.
  auto duplicate = [&] { return blocking_duplicate(*dbh, cn, profile); };
  if (duplicate())
    return Refusal::RenewalWindow;

  // Where the pair goes: the latest one of a subject, per profile. Made
  // ready before anything is signed, since after the commit a failed write
  // leaves a certificate without its key.
  const fs::path ee_dir = store_dir / "ee" / profile;
  const std::string stem = artifact_stem(cn_key(cn));
  if (!owner_dir(ee_dir.parent_path()) || !owner_dir(ee_dir)) {
    log::error("cannot write the certificate and its key under {}",
               ee_dir.string());
    return false;
  }

  TokenSessions tokens;
  std::shared_ptr<const Botan::Private_Key> sign_key;
  try {
    sign_key = ca_key(config, secrets, store, *sign_cert, sign, tokens);
  } catch (const std::exception &e) {
    log::error("cannot load signing key (wrong {}?): {}", secret_word(sign),
               e.what());
    return false;
  }
  if (!sign_key) {
    log::error("signing key missing from store");
    return false;
  }

  // Uniqueness via cert_index: the write lock spans check + insert so a
  // concurrent create for the same (cn, profile) cannot slip between them.
  begin_write(*dbh);
  if (duplicate())
    return Refusal::RenewalWindow;

  Botan::EC_Group grp =
      Botan::EC_Group::from_name(keyalg::group_of(ca_cfg->ee.key_algorithm));
  Botan::ECDSA_PrivateKey ee_key(rng, grp);

  const std::vector<uint8_t> pub = Botan::X509::BER_encode(ee_key);
  Botan::X509_CA issuer(*sign_cert, *sign_key, signature_digest(*sign_key),
                        rng);
  const auto tp = Clock::now();
  auto ee_cert = Botan::X509_CA::make_cert(
      issuer.signature_op(), rng, issuer.algorithm_identifier(), pub,
      Botan::X509_Time(tp), Botan::X509_Time(tp + validity),
      sign_cert->subject_dn(), subject_dn(config.pki, cn, ca_cfg->ee.simple_dn),
      ee_extensions(config, *ca_cfg, *prof, *sign_cert, sign.slug, pub, an));

  if (!release_ee(ee_cert, *sign_cert, *root_cert))
    return false;
  store.insert_cert(ee_cert);
  index_cert(*dbh, ee_cert, profile, sign.purpose);
  commit_write(*dbh);

  bool ok = write_pem(ee_dir / (stem + ".crt"), ee_cert);
  if (!write_file(ee_dir / (stem + ".key"), Botan::PKCS8::PEM_encode(ee_key)))
    ok = false;
  if (!ok)
    log::warn("could not write EE artifacts under {}", ee_dir.string());

  log::info("issued {} certificate for CN '{}'", profile, cn);
  return true;
}

namespace {

// The enrollment table backs identity validation for CSR signing: one row per
// identity, holding at most one pending nonce. `consumed` defaults to true so
// a row is in the "nothing pending" state until a `get nonce`.
// Resolves the sign --csr argument (see ca::sign_csr). A single-line PEM
// paste works: Botan's PEM decoder ignores line structure.
std::optional<std::string> read_csr_bytes(const std::string &src) {
  if (src.starts_with("-----BEGIN"))
    return src;
  std::string bytes;
  if (src == "-") {
    bytes.assign(std::istreambuf_iterator<char>(std::cin),
                 std::istreambuf_iterator<char>());
  } else {
    std::ifstream in(src, std::ios::binary);
    if (!in) {
      log::error("cannot read CSR file: {}", src);
      return std::nullopt;
    }
    bytes.assign(std::istreambuf_iterator<char>(in),
                 std::istreambuf_iterator<char>());
  }
  if (bytes.empty()) {
    log::error("empty CSR ({})", src == "-" ? "stdin" : src);
    return std::nullopt;
  }
  return bytes;
}

} // namespace

bool enroll(const fs::path &store_dir, const std::string &id) {
  if (id.empty() || id.size() > 256) {
    log::error("--id must be 1..256 characters");
    return false;
  }
  for (char ch : id) {
    const auto c = static_cast<unsigned char>(ch);
    if (c < 0x20 || c == 0x7f) {
      log::error("--id must not contain control characters");
      return false;
    }
  }

  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  auto dbh = open_store(db);
  begin_write(*dbh);
  {
    auto q = dbh->stmt("SELECT 1 FROM enrollment WHERE id=?1");
    q->bind(1, id);
    if (q->step()) {
      log::error("identity '{}' is already enrolled", id);
      return false;
    }
  }
  auto ins = dbh->stmt(
      "INSERT INTO enrollment (id, role, created) VALUES (?1, 'ee', ?2)");
  ins->bind(1, id);
  ins->bind(2, now_epoch());
  ins->spin();
  commit_write(*dbh);

  log::info("enrolled identity '{}'", id);
  return true;
}

bool get_nonce(const fs::path &store_dir, const std::string &id) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  auto dbh = open_store(db);
  begin_write(*dbh);

  auto q = dbh->stmt("SELECT IFNULL(nonce,''), issued, validity, "
                     "consumed FROM enrollment WHERE id=?1");
  q->bind(1, id);
  if (!q->step()) {
    log::error("identity '{}' is not enrolled; run '{} enroll --id ...'", id,
               app::name);
    return false;
  }
  const std::string pending = q->get_str(0);
  const std::size_t issued = q->get_size_t(1);
  const std::size_t validity_min = q->get_size_t(2);
  const bool consumed = q->get_size_t(3) != 0;

  // Rotation is free (nothing references the old nonce), so no
  // grace-period corner cases.
  const std::size_t now = now_epoch();
  const std::size_t expiry = issued + validity_min * 60;
  const std::size_t min_left =
      std::max<std::size_t>(app::nonce_rotate_floor_secs,
                            validity_min * 60 * app::nonce_rotate_pct / 100);
  if (!pending.empty() && !consumed && now < expiry &&
      expiry - now >= min_left) {
    commit_write(*dbh);
    log::to_stdout("{}", pending);
    return true;
  }

  Botan::AutoSeeded_RNG rng;
  std::vector<uint8_t> raw(app::nonce_bytes);
  rng.randomize(raw.data(), raw.size());
  const std::string nonce = Botan::hex_encode(raw, /*uppercase=*/false);
  auto u = dbh->stmt("UPDATE enrollment SET nonce=?1, issued=?2, "
                     "validity=?3, consumed=0 WHERE id=?4");
  u->bind(1, nonce);
  u->bind(2, now);
  u->bind(3, static_cast<std::size_t>(app::max_nonce_validity));
  u->bind(4, id);
  u->spin();
  commit_write(*dbh);

  log::to_stdout("{}", nonce);
  return true;
}

Issuance sign_csr(const cfg::Config &config, const fs::path &store_dir,
                  const Secrets &secrets, const std::string &profile,
                  const std::string &id, const std::string &nonce,
                  const std::string &csr_src,
                  std::optional<std::chrono::seconds> valid_override) {
  const profile::Def *prof = profile_def(profile);
  if (!prof)
    return false;
  const cfg::SigningCa *ca_cfg = issuer_for(config, profile);
  if (!ca_cfg)
    return false;
  if (valid_override && !check_valid_override(*ca_cfg, *valid_override))
    return false;
  // Parse and police the CSR first: cheap failures before any store or key
  // access.
  auto bytes = read_csr_bytes(csr_src);
  if (!bytes)
    return false;
  std::optional<Botan::PKCS10_Request> req;
  try {
    Botan::DataSource_Memory src(*bytes);
    req.emplace(src);
  } catch (const std::exception &e) {
    log::error("invalid CSR (parse or signature): {}", e.what());
    return Refusal::BadCsr;
  }

  // Key policy: the algorithms this CA accepts in a CSR.
  const auto pub = req->subject_public_key();
  const keyalg::Def *csr_alg = keyalg::of_key(*pub);
  const auto &accepted = ca_cfg->ee.csr_key_algorithms;
  if (!csr_alg || std::ranges::find(accepted, csr_alg->id) == accepted.end()) {
    log::error("CSR key algorithm {} is not accepted (accepted: {})",
               csr_alg ? std::string(csr_alg->id) : pub->algo_name(),
               listed(accepted));
    return Refusal::BadCsr;
  }

  // Botan keeps a subjectAltName it cannot decode as an opaque extension
  // and reports no names: every SAN of the request would be dropped.
  using Botan::Cert_Extension::Subject_Alternative_Name;
  if (const auto &exts = req->extensions();
      exts.extension_set(Subject_Alternative_Name::static_oid()) &&
      !exts.get_extension_object_as<Subject_Alternative_Name>()) {
    log::error("CSR subjectAltName does not decode: one of its names is "
               "malformed");
    return Refusal::BadCsr;
  }

  // Modern ACME clients (certbot) send SAN-only CSRs with an empty subject:
  // the CN is derived from the first dns SAN then (deterministic - Botan
  // keeps SANs sorted). More than one CN stays an error.
  const auto cns = req->subject_dn().get_attribute("X520.CommonName");
  if (cns.size() > 1) {
    log::error("CSR subject must contain at most one CN (got {})", cns.size());
    return false;
  }
  std::string cn;
  if (cns.size() == 1) {
    cn = cns[0];
  } else if (!req->subject_alt_name().dns_names().empty()) {
    cn = req->subject_alt_name().dns_names().begin()->to_string();
    log::info("CSR has no subject CN; using dns SAN '{}' as the CN", cn);
  } else {
    log::error("CSR has neither a subject CN nor a dns SAN");
    return false;
  }
  cn = canonical_cn(profile, cn);
  if (has_control(cn)) {
    log::error("CSR CN must not contain control characters: '{}'", cn);
    return false;
  }
  if (utf8_chars(cn) > app::max_cn_chars) {
    log::error("CSR CN{} must be at most {} characters (RFC 5280): '{}'",
               cns.empty() ? ", taken from its first dns SAN," : "",
               app::max_cn_chars, cn);
    return Refusal::BadCsr;
  }
  if (req->subject_dn().count() > 1)
    log::warn("ignoring the CSR's subject attributes other than the CN; the "
              "CA builds the subject DN");

  // SANs: only dns/email/IPv4/URI are honored (same types as --san); the
  // remaining entry types (directoryName, IPv6, otherName) are not
  // implemented and are dropped.
  const auto &csr_san = req->subject_alt_name();
  const std::size_t supported =
      csr_san.dns_names().size() + csr_san.email_addresses().size() +
      csr_san.ipv4_addresses().size() + csr_san.uri_names().size();
  if (csr_san.count() > supported)
    log::warn("ignoring {} SAN entries in the CSR; only dns, email, IPv4 "
              "and URI are implemented",
              csr_san.count() - supported);
  for (const auto &d : csr_san.dns_names())
    if (!dns_safe(d.to_string())) {
      log::error("CSR dns SAN must be an ASCII hostname (IDN: use punycode): "
                 "{}",
                 d.to_string());
      return false;
    }
  for (const auto &m : csr_san.email_addresses())
    if (!ascii_graphic(m.to_string())) {
      log::error("CSR email SAN must be printable ASCII (IA5String): {}",
                 m.to_string());
      return false;
    }
  if (csr_san.uri_names().size() > 1) {
    log::error("CSR carries {} URI SANs; at most one is allowed (an "
               "X509-SVID carries exactly one)",
               csr_san.uri_names().size());
    return false;
  }
  for (const auto &u : csr_san.uri_names())
    if (!valid_uri_san(u.original_input(), *prof))
      return false;

  Botan::AlternativeName an;
  switch (prof->subject) {
  case profile::Subject::DnsCn:
    // The set-backed AlternativeName dedups DNS:CN if the CSR listed it too.
    if (!dns_safe(cn)) {
      log::error("{} CN must be a DNS host name (IDN: use punycode): '{}'",
                 profile, cn);
      return false;
    }
    an.add_dns(cn);
    break;
  case profile::Subject::RequireSan:
    if (supported == 0) {
      log::error("the '{}' profile requires at least one SAN in the CSR",
                 profile);
      return false;
    }
    break;
  case profile::Subject::EmailMatchingCn: {
    const auto &mails = csr_san.email_addresses();
    if (std::none_of(mails.begin(), mails.end(),
                     [&](const Botan::EmailAddress &m) {
                       return m.to_string() == cn;
                     })) {
      log::error("the '{}' profile requires the CSR to carry an rfc822Name "
                 "SAN equal to the CN",
                 profile);
      return false;
    }
    break;
  }
  case profile::Subject::SpiffeId:
    if (csr_san.uri_names().empty()) {
      log::error("the '{}' profile requires the CSR to carry the SPIFFE ID "
                 "as a URI SAN",
                 profile);
      return false;
    }
    break;
  }
  for (const auto &d : csr_san.dns_names())
    an.add_dns(d);
  for (const auto &m : csr_san.email_addresses())
    an.add_email(m);
  for (const auto &ip : csr_san.ipv4_addresses())
    an.add_ipv4_address(ip);
  for (const auto &u : csr_san.uri_names())
    an.add_uri(u);

  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }

  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);

  const CaGen sign = active_ca(*dbh, ca_cfg->purpose);
  if (ca_secret(sign, secrets).empty()) {
    log::error("{} not set (required to sign with the CA)", secret_env(sign));
    return false;
  }
  auto sign_cert = load_ca_cert(store_dir, sign.slug);
  if (!sign_cert) {
    log::error("signing CA cert not found under {}",
               (store_dir / "ca").string());
    return false;
  }
  const std::chrono::seconds validity = valid_override.value_or(
      std::chrono::seconds(std::chrono::days(ca_cfg->ee.valid_days)));
  // The trust anchor of the post-sign validation (see release_ee).
  auto root_cert = load_ca_cert(store_dir, active_ca(*dbh, "root").slug);
  if (!root_cert) {
    log::error("root CA cert not found under {}", (store_dir / "ca").string());
    return false;
  }
  if (outlives_issuer(*sign_cert, validity))
    return false;
  if (!precheck_ee(*sign_cert, an, *ca_cfg, *prof))
    return Refusal::Constraints;

  // Fail fast (see issue_ee): nonce and uniqueness.
  auto nonce_rejected = [&] {
    auto q = dbh->stmt("SELECT IFNULL(nonce,''), issued, validity, "
                       "consumed FROM enrollment WHERE id=?1");
    q->bind(1, id);
    if (!q->step()) {
      log::error("identity '{}' is not enrolled", id);
      return true;
    }
    const std::string want = q->get_str(0);
    const std::size_t issued = q->get_size_t(1);
    const std::size_t validity_min = q->get_size_t(2);
    const bool consumed = q->get_size_t(3) != 0;
    // One combined error: no oracle about which of the checks failed.
    if (want.empty() || consumed || now_epoch() >= issued + validity_min * 60 ||
        nonce != want) {
      log::error("invalid, expired or consumed nonce for id '{}'", id);
      return true;
    }
    return false;
  };
  auto duplicate = [&] { return blocking_duplicate(*dbh, cn, profile); };
  if (nonce_rejected())
    return false;
  if (duplicate())
    return Refusal::RenewalWindow;

  TokenSessions tokens;
  std::shared_ptr<const Botan::Private_Key> sign_key;
  try {
    sign_key = ca_key(config, secrets, store, *sign_cert, sign, tokens);
  } catch (const std::exception &e) {
    log::error("cannot load signing key (wrong {}?): {}", secret_word(sign),
               e.what());
    return false;
  }
  if (!sign_key) {
    log::error("signing key missing from store");
    return false;
  }

  // Nonce check and consumption share the write lock with the uniqueness
  // check and insert (as in issue_ee): a nonce cannot be double-spent.
  begin_write(*dbh);
  if (nonce_rejected())
    return false;
  if (duplicate())
    return Refusal::RenewalWindow;

  // The CA dictates every extension and the whole subject - nothing is
  // copied from the CSR. Botan's X509_CA::sign_request would honor
  // requested extensions (including basicConstraints CA:true) and the
  // request's own DN, so the cert is built via make_cert instead.
  Botan::X509_CA issuer(*sign_cert, *sign_key, signature_digest(*sign_key),
                        rng);
  const auto tp = Clock::now();
  auto ee_cert = Botan::X509_CA::make_cert(
      issuer.signature_op(), rng, issuer.algorithm_identifier(),
      req->raw_public_key(), Botan::X509_Time(tp),
      Botan::X509_Time(tp + validity), sign_cert->subject_dn(),
      subject_dn(config.pki, cn, ca_cfg->ee.simple_dn),
      ee_extensions(config, *ca_cfg, *prof, *sign_cert, sign.slug,
                    req->raw_public_key(), an));

  if (!release_ee(ee_cert, *sign_cert, *root_cert))
    return false;
  store.insert_cert(ee_cert);
  index_cert(*dbh, ee_cert, profile, sign.purpose);
  auto consume = dbh->stmt("UPDATE enrollment SET consumed=1 WHERE id=?1");
  consume->bind(1, id);
  consume->spin();
  commit_write(*dbh);

  // stdout carries just the CN so the output pipes into `get`.
  log::info("issued {} certificate for CN '{}' from CSR (requested by '{}')",
            profile, cn, id);
  log::to_stdout("{}", cn);
  return true;
}

bool revoke(const cfg::Config &config, const fs::path &store_dir,
            const Secrets &secrets, const std::string &target,
            const std::string &cn, const std::string &reason_str,
            const std::string &serial) {
  const auto reason = parse_reason(reason_str);
  if (!reason) {
    log::error("unknown --reason '{}'", reason_str);
    return false;
  }

  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);

  // Fail fast (see issue_ee): whether an active cert exists.
  const std::string &subject_cn = cn;
  const std::string sel = normalize_serial(serial);
  auto lookup = [&](store::Database &d) {
    return sel.empty() ? active_fp(d, subject_cn, target)
                       : active_fp_by_serial(d, sel, target);
  };
  auto not_found = [&] {
    if (sel.empty())
      log::error("no active {} certificate for CN '{}'", target, subject_cn);
    else
      log::error("no active {} certificate with serial {}", target, sel);
  };
  const auto first_fp = lookup(*dbh);
  if (!first_fp) {
    not_found();
    return false;
  }

  // The CRL to rewrite is the ISSUING generation's, not whichever signs
  // today: after a rotation the two differ for everything issued before
  // it, and an entry on the wrong CRL revokes nothing.
  auto issued_by = load_cert(*dbh, *first_fp);
  if (!issued_by) {
    log::error("certificate {} is indexed but missing from the store",
               *first_fp);
    return false;
  }
  const std::string issuer_cn =
      issued_by->issuer_dn().get_first_attribute("X520.CommonName");
  auto issuing = gen_by_cn(*dbh, "signing", issuer_cn);
  if (!issuing) {
    log::error("no CA generation matches the issuer of this certificate "
               "(issuer CN '{}')",
               issuer_cn);
    return false;
  }
  const CaGen sign = *issuing;
  // So it is that generation's key and secret.
  if (ca_secret(sign, secrets).empty()) {
    log::error("{} not set (required to sign the CRL)", secret_env(sign));
    return false;
  }

  auto sign_cert = load_ca_cert(store_dir, sign.slug);
  if (!sign_cert) {
    log::error("CA certificate not found for {} under {}", sign.slug,
               (store_dir / "ca").string());
    return false;
  }

  const fs::path crl_path = store_dir / "ca" / (sign.slug + ".crl");
  if (!fs::exists(crl_path)) {
    log::error("CRL not found at {}", crl_path.string());
    return false;
  }

  TokenSessions tokens;
  std::shared_ptr<const Botan::Private_Key> sign_key;
  try {
    sign_key = ca_key(config, secrets, store, *sign_cert, sign, tokens);
  } catch (const std::exception &e) {
    log::error("cannot load signing key (wrong {}?): {}", secret_word(sign),
               e.what());
    return false;
  }
  if (!sign_key) {
    log::error("signing key missing from store");
    return false;
  }

  // Lock before reading the CRL: concurrent revokes serialize on the DB write
  // lock, so read-CRL -> write-CRL -> update-index cannot lose an entry.
  begin_write(*dbh);
  Botan::X509_CRL prev(crl_path.string());

  auto fp = lookup(*dbh);
  auto target_cert = fp ? load_cert(*dbh, *fp) : std::nullopt;
  if (!target_cert) {
    not_found();
    return false;
  }

  Botan::X509_CA ca(*sign_cert, *sign_key, signature_digest(*sign_key), rng);
  // Carry forward the entries not pruned per crl_entry_prunable, plus the
  // new one.
  auto entries = prune_crl_entries(*dbh, prev);
  const std::size_t pruned = prev.get_revoked().size() - entries.size();
  entries.emplace_back(*target_cert, *reason);
  const auto updated = ca.make_crl(entries, next_crl_number(&prev), rng,
                                   std::chrono::system_clock::now(),
                                   std::chrono::seconds(crl_next_update(
                                       *sign_cert, app::crl_next_update_days)));
  if (!write_der(crl_path, updated)) {
    log::error("could not write CRL {}", crl_path.string());
    return false;
  }

  // Keep the Botan store's own revocation state in sync (its `revoked` table
  // feeds generate_crls()); cert_index stays the query path.
  store.revoke_cert(*target_cert, *reason);
  auto u = dbh->stmt("UPDATE cert_index SET status='revoked', "
                     "revoked_at=?1, reason=?2 WHERE fingerprint=?3");
  u->bind(1, now_epoch());
  u->bind(2, static_cast<std::size_t>(*reason));
  u->bind(3, *fp);
  u->spin();
  commit_write(*dbh);

  log::info("revoked {} certificate for CN '{}' (serial {}, reason: {})",
            target,
            target_cert->subject_dn().get_first_attribute("X520.CommonName"),
            Botan::hex_encode(target_cert->serial_number()), reason_str);
  if (pruned)
    log::info("pruned {} expired entries from CRL {}", pruned,
              crl_tag(updated));
  return true;
}

bool revoke_ca(const cfg::Config &config, const fs::path &store_dir,
               const Secrets &secrets, const std::string &selector,
               const std::string &reason_str) {
  const auto reason = parse_reason(reason_str);
  if (!reason) {
    log::error("unknown --reason '{}'", reason_str);
    return false;
  }
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  if (selector.empty()) {
    log::error("revoke ca needs --cn (an issuing CA generation's name, or "
               "<purpose>-ca for that CA's active generation)");
    return false;
  }

  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);

  const CaGen root = active_ca(*dbh, "root");
  if (ca_secret(root, secrets).empty()) {
    log::error("{} not set (the root key signs its CRL)", secret_env(root));
    return false;
  }

  if (selector == "root-ca" || selector == root.cn) {
    log::error("the root cannot be revoked; remove it from the trust stores "
               "and re-initialize");
    return false;
  }
  const std::string cn = resolve_ca_cn(*dbh, config, selector);
  if (cn.empty())
    return false;
  const auto victim = gen_by_cn(*dbh, "signing", cn);
  if (!victim) {
    log::error("no issuing CA generation named '{}'", cn);
    return false;
  }
  // Only the victim's own lineage matters here.
  const CaGen active = active_ca(*dbh, victim->purpose);
  if (victim->gen == active.gen) {
    log::error("'{}' is the active issuer for '{}'; run '{} renew signing-ca "
               "--purpose {} --new-cn <name>' first, then revoke it",
               cn, victim->purpose, app::name, victim->purpose);
    return false;
  }

  auto root_cert = load_ca_cert(store_dir, root.slug);
  auto victim_cert = load_ca_cert(store_dir, victim->slug);
  if (!root_cert || !victim_cert) {
    log::error("CA certificates not found under {}",
               (store_dir / "ca").string());
    return false;
  }
  const std::string victim_fp = victim_cert->fingerprint("SHA-256");
  auto already = dbh->stmt(
      "SELECT 1 FROM cert_index WHERE fingerprint=?1 AND status='revoked'");
  already->bind(1, victim_fp);
  if (already->step()) {
    log::error("'{}' is already revoked", cn);
    return false;
  }
  const fs::path root_crl_path = store_dir / "ca" / (root.slug + ".crl");
  if (!fs::exists(root_crl_path)) {
    log::error("root CRL not found at {}", root_crl_path.string());
    return false;
  }

  TokenSessions tokens;
  std::shared_ptr<const Botan::Private_Key> root_key;
  try {
    root_key = ca_key(config, secrets, store, *root_cert, root, tokens);
  } catch (const std::exception &e) {
    log::error("cannot load the root key (wrong {}?): {}", secret_word(root),
               e.what());
    return false;
  }
  if (!root_key) {
    log::error("root key missing from store");
    return false;
  }

  // Same lock discipline as revoke. This is the entry that stops the root
  // CRL being structurally empty.
  begin_write(*dbh);
  Botan::X509_CRL prev(root_crl_path.string());
  Botan::X509_CA root_issuer(*root_cert, *root_key, signature_digest(*root_key),
                             rng);
  // Pruned per crl_entry_prunable, as the signing CRL.
  auto entries = prune_crl_entries(*dbh, prev);
  const std::size_t pruned = prev.get_revoked().size() - entries.size();
  entries.emplace_back(*victim_cert, *reason);
  const auto updated = root_issuer.make_crl(
      entries, next_crl_number(&prev), rng, std::chrono::system_clock::now(),
      std::chrono::seconds(
          crl_next_update(*root_cert, app::root_crl_next_update_days)));
  if (!write_der(root_crl_path, updated)) {
    log::error("could not write the root CRL {}", root_crl_path.string());
    return false;
  }

  store.revoke_cert(*victim_cert, *reason);
  auto u = dbh->stmt("UPDATE cert_index SET status='revoked', "
                     "revoked_at=?1, reason=?2 WHERE fingerprint=?3");
  u->bind(1, now_epoch());
  u->bind(2, static_cast<std::size_t>(*reason));
  u->bind(3, victim_fp);
  u->spin();
  auto g = dbh->stmt("UPDATE ca_cert_index SET status='revoked' "
                     "WHERE kind='signing' AND purpose=?1 AND gen=?2");
  g->bind(1, victim->purpose);
  g->bind(2, static_cast<std::size_t>(victim->gen));
  g->spin();
  commit_write(*dbh);

  log::info("revoked signing CA generation {} '{}' (serial {}, reason: {}); "
            "root CRL {} carries it",
            victim->gen, victim->cn,
            Botan::hex_encode(victim_cert->serial_number()), reason_str,
            crl_tag(updated));
  if (pruned)
    log::info("pruned {} expired entries from the root CRL", pruned);
  log::to_stderr("publish the root CRL now: relying parties may keep serving "
                 "a cached one until its nextUpdate ({})",
                 updated.next_update().readable_string());
  return true;
}

bool refresh_crl(const cfg::Config &config, const fs::path &store_dir,
                 const Secrets &secrets, CrlScope scope) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }

  const bool do_root = scope != CrlScope::Signing;
  const bool do_sign = scope != CrlScope::Root;

  Botan::AutoSeeded_RNG rng;
  auto dbh = open_store(db);
  Botan::Certificate_Store_In_SQL store(dbh, secrets.passphrase, rng);
  const fs::path ca_dir = store_dir / "ca";

  // One job per CA whose CRL is re-signed: the scope is a set, not one CA
  // (see detail::live_cas).
  struct Job {
    CaGen ca;
    int horizon;
    Botan::X509_Certificate cert;
    std::shared_ptr<const Botan::Private_Key> key;
  };
  std::vector<Job> jobs;
  const std::size_t now = now_epoch();
  // A scope is a kind ("root" or every issuing CA), so each generation
  // carries the purpose that says which CA's key signs it.
  auto collect = [&](const std::string &kind, int horizon) {
    for (const CaGen &g : live_cas(*dbh, kind)) {
      // Each scope needs only its own generations' secrets; that is the
      // point of the separate cadences (a signing run works with the root
      // token in the safe).
      if (ca_secret(g, secrets).empty()) {
        log::error("{} not set (required to sign the CRL)", secret_env(g));
        return false;
      }
      auto cert = load_ca_cert(store_dir, g.slug);
      const fs::path crl_path = ca_dir / (g.slug + ".crl");
      if (!cert || !fs::exists(crl_path)) {
        log::error("{} CA artifacts not found for {} under {}", g.purpose,
                   g.slug, ca_dir.string());
        return false;
      }
      // An expired CA cannot promise a future publication (crl_next_update
      // clamps to its notAfter), so re-signing would only churn crlNumber.
      if (static_cast<std::size_t>(cert->not_after().time_since_epoch()) <=
          now) {
        log::info("skipping {}: expired {}", g.slug,
                  cert->not_after().readable_string());
        continue;
      }
      jobs.push_back({g, horizon, *cert, nullptr});
    }
    return true;
  };
  if (do_root && !collect("root", app::root_crl_next_update_days))
    return false;
  if (do_sign && !collect("signing", app::crl_next_update_days))
    return false;
  if (jobs.empty()) {
    log::warn("no CA in scope has a CRL to refresh");
    return true;
  }

  // Keys through per-kind token sessions (backend pkcs11), loaded before
  // the write lock: a NK HSM lookup takes seconds.
  TokenSessions tokens;
  try {
    for (Job &j : jobs)
      j.key = ca_key(config, secrets, store, j.cert, j.ca, tokens);
  } catch (const std::exception &e) {
    log::error("cannot load CA key (wrong {}?): {}",
               secret_word_both(jobs.front().ca, jobs.back().ca), e.what());
    return false;
  }
  for (const Job &j : jobs)
    if (!j.key) {
      log::error("CA key missing from store: {}", j.ca.slug);
      return false;
    }

  // Same lock discipline as revoke.
  begin_write(*dbh);
  bool ok = true;
  std::string refreshed;
  for (const Job &j : jobs) {
    const fs::path crl_path = ca_dir / (j.ca.slug + ".crl");
    Botan::X509_CRL prev(crl_path.string());
    Botan::X509_CA ca(j.cert, *j.key, signature_digest(*j.key), rng);
    const auto kept = prune_crl_entries(*dbh, prev);
    const std::size_t pruned = prev.get_revoked().size() - kept.size();
    const auto next = ca.make_crl(
        kept, next_crl_number(&prev), rng, std::chrono::system_clock::now(),
        std::chrono::seconds(crl_next_update(j.cert, j.horizon)));
    ok = write_der(crl_path, next) && ok;
    refreshed += std::format(
        "{}{} {}{}", refreshed.empty() ? "" : ", ", j.ca.slug, crl_tag(next),
        pruned ? std::format(" (pruned {})", pruned) : std::string());
  }
  commit_write(*dbh);
  if (!ok) {
    log::error("could not write CRLs under {}", ca_dir.string());
    return false;
  }

  log::info("refreshed CRLs ({})", refreshed);
  return true;
}

bool get_cert(const cfg::Config &config, const fs::path &store_dir,
              const std::string &target, const std::string &selector,
              const std::string &encoding, bool chain) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }

  // A CRL is a file artifact; the file is named by the CA slug, guaranteed
  // to be ASCII.
  if (target == "crl") {
    auto dbh_crl = open_store(db);
    const std::string cn = resolve_ca_cn(*dbh_crl, config, selector);
    if (cn.empty())
      return false;
    const CaGen root = active_ca(*dbh_crl, "root");
    std::string ca_slug;
    if (cn == root.cn)
      ca_slug = root.slug;
    else if (auto g = gen_by_cn(*dbh_crl, "signing", cn))
      ca_slug = g->slug;
    else {
      log::error("crl --cn must be root-ca, <purpose>-ca, or a CA "
                 "generation's CN");
      return false;
    }
    const fs::path crl_path = store_dir / "ca" / (ca_slug + ".crl");
    if (!fs::exists(crl_path)) {
      log::error("CRL not found: {}", crl_path.string());
      return false;
    }
    emit(Botan::X509_CRL(crl_path.string()), encoding);
    return true;
  }

  auto dbh = open_store(db);

  // Resolve to a single fingerprint via cert_index, then load the DER.
  std::optional<std::string> fp;
  if (target == "ca") {
    std::string cn = resolve_ca_cn(*dbh, config, selector), kind;
    if (cn.empty())
      return false;
    if (selector == "root-ca")
      kind = "root";
    else if (selector != cn)
      kind = "signing"; // an alias resolved to a generation of that purpose
    auto q = dbh->stmt(
        kind.empty()
            ? "SELECT fingerprint FROM cert_index WHERE cn=?1 AND "
              "kind IN ('root','signing') LIMIT 1"
            : "SELECT fingerprint FROM cert_index WHERE cn=?1 AND kind=?2 "
              "LIMIT 1");
    q->bind(1, cn);
    if (!kind.empty())
      q->bind(2, kind);
    if (q->step())
      fp = q->get_str(0);
  } else {
    fp = active_fp(*dbh, selector, target);
  }

  auto found = fp ? load_cert(*dbh, *fp) : std::nullopt;
  if (!found) {
    log::error("no matching {} certificate for '{}'", target, selector);
    return false;
  }

  emit(*found, encoding);
  if (chain)
    for (const auto &issuer : issuers_above(*dbh, *found))
      emit(issuer, encoding);
  return true;
}

bool list_certs(const fs::path &store_dir, const std::string &filter, int days,
                const std::string &cn, bool tsv, int limit) {
  const fs::path db = store_path(store_dir);
  if (!fs::exists(db)) {
    log::error("not initialized; run '{} init'", app::name);
    return false;
  }
  auto dbh = open_store(db);

  const std::size_t now = now_epoch();
  const std::size_t win = util::days_to_seconds(days);
  const std::string cols =
      "SELECT cn,kind,serial,not_after,status FROM cert_index ";
  // One row past the cap detects truncation without a COUNT(*) pass; the
  // ORDER BY of every filter rides an index, so the query stops early.
  const std::string lim = limit > 0 ? std::format(" LIMIT {}", limit + 1) : "";
  std::shared_ptr<store::Statement> q;
  if (filter == "expiring") {
    q = dbh->stmt(cols +
                  "WHERE status='active' AND not_after>?1 AND "
                  "not_after<=?2 ORDER BY not_after DESC" +
                  lim);
    q->bind(1, now);
    q->bind(2, now + win);
  } else if (filter == "expired") {
    q = dbh->stmt(cols +
                  "WHERE status='active' AND not_after<?1 AND "
                  "not_after>=?2 ORDER BY not_after DESC" +
                  lim);
    q->bind(1, now);
    q->bind(2, now - win);
  } else if (filter == "revoked") {
    q = dbh->stmt(cols +
                  "WHERE status='revoked' AND revoked_at>=?1 "
                  "ORDER BY revoked_at DESC" +
                  lim);
    q->bind(1, now - win);
  } else if (filter == "last") {
    q = dbh->stmt(cols +
                  "WHERE not_before<=?1 AND not_before>=?2 "
                  "ORDER BY not_before DESC" +
                  lim);
    q->bind(1, now);
    q->bind(2, now - win);
  } else { // cn
    // A CA alias selects one issuing CA's lineage, so every generation
    // of it is listed; a literal CN selects exactly that name.
    std::string purpose;
    if (cn.ends_with("-ca")) {
      purpose = cn.substr(0, cn.size() - 3);
      auto p = dbh->stmt("SELECT 1 FROM cert_index WHERE kind='signing' AND "
                         "purpose=?1 LIMIT 1");
      p->bind(1, purpose);
      if (!p->step())
        purpose.clear();
    }
    if (cn == "root-ca" || cn == "signing-ca") {
      q = dbh->stmt(cols + "WHERE kind=?1 ORDER BY not_before DESC" + lim);
      q->bind(1, std::string(cn == "root-ca" ? "root" : "signing"));
    } else if (!purpose.empty()) {
      q = dbh->stmt(cols +
                    "WHERE kind='signing' AND purpose=?1 "
                    "ORDER BY not_before DESC" +
                    lim);
      q->bind(1, purpose);
    } else {
      q = dbh->stmt(cols + "WHERE cn_key=?1 ORDER BY not_before DESC" + lim);
      q->bind(1, cn_key(cn));
    }
  }

  struct Row {
    std::string cn, kind, serial, expires, status;
  };
  std::vector<Row> rows;
  while (q->step()) {
    const std::string serial = q->get_str(2);
    const std::size_t na = q->get_size_t(3);
    const std::string st = q->get_str(4);
    rows.push_back(
        {q->get_str(0), q->get_str(1),
         serial.size() > app::list_serial_hex
             ? serial.substr(0, app::list_serial_hex)
             : serial,
         fmt_epoch(na),
         st == "revoked" ? "revoked" : (na < now ? "expired" : "active")});
  }
  bool truncated = false;
  if (limit > 0 && rows.size() > static_cast<std::size_t>(limit)) {
    rows.resize(static_cast<std::size_t>(limit));
    truncated = true;
  }

  if (tsv) {
    std::print("CN\tKIND\tSERIAL\tEXPIRES\tSTATUS\n");
    for (const auto &r : rows)
      std::print("{}\t{}\t{}\t{}\t{}\n", r.cn, r.kind, r.serial, r.expires,
                 r.status);
  } else {
    std::size_t wc = 2, wk = 4, ws = 6, we = 7;
    for (const auto &r : rows) {
      wc = std::max(wc, r.cn.size());
      wk = std::max(wk, r.kind.size());
      ws = std::max(ws, r.serial.size());
      we = std::max(we, r.expires.size());
    }
    std::print("{:<{}}  {:<{}}  {:<{}}  {:<{}}  {}\n", "CN", wc, "KIND", wk,
               "SERIAL", ws, "EXPIRES", we, "STATUS");
    for (const auto &r : rows)
      std::print("{:<{}}  {:<{}}  {:<{}}  {:<{}}  {}\n", r.cn, wc, r.kind, wk,
                 r.serial, ws, r.expires, we, r.status);
  }
  if (truncated)
    log::to_stderr("(truncated at {} rows)", limit);
  return true;
}

} // namespace ca
