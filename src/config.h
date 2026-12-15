/*
 * Copyright 2026 p7cq <707c71@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace cfg {

// The structs mirror the sections of yca.toml one for one.
//
// `cn` fields are DN Common Names (UTF8String), where any script is legal.
// `slug` fields are the declared ASCII identifiers used for file names,
// AIA/CDP URLs and key labels on the token.

// [pki]
struct Pki {
  // The organization name.
  std::string org_name;
  // The two letter country code.
  std::string country_code;
  // The host serving the published artifacts.
  std::string repository_host;
};

// [pkcs11]. Absent unless some CA holds its key on a token.
struct Pkcs11 {
  // Path to the PKCS#11 provider, e.g. /usr/lib/opensc-pkcs11.so.
  std::string module;
  // Default token label for CAs that declare no label of their own.
  std::string token_label;
};

// The fields every CA section carries, [root] as well as [ca.*].
struct CaFields {
  // The CA certificate's Common Name.
  std::string cn;
  // The CA key's algorithm, a keyalg identifier.
  std::string key_algorithm;
  // The CA certificate's validity in days.
  int valid_days = 0;
  // Configured stable part of the slug; the full slug is
  // <prefix><generation> - generation 1 at init, incremented by rotation.
  std::string slug_prefix;
  // Derived (prefix + "1"), never parsed: generation 1's. Later
  // generations have theirs in ca_cert_index.
  std::string slug;
  // "internal" (key encrypted in the store) or "pkcs11" (key on a token).
  std::string key_backend = "internal";
  // The token holding this CA's key; empty unless key_backend is
  // "pkcs11". Defaults to Pkcs11::token_label.
  std::string token_label;
};

// [ca.<purpose>.ee]: how the end-entity certificates of one CA are issued.
struct Ee {
  // The algorithm of the keys `create` generates, a keyalg identifier.
  std::string key_algorithm;
  // The key algorithms a CSR may bring. Never empty once loaded: left out
  // of the file, it is key_algorithm alone.
  std::vector<std::string> csr_key_algorithms;
  // Default and ceiling for EE validity under this CA. Per CA because the
  // ceiling is profile policy, not a property of the deployment.
  int valid_days = 0;
  // Reduce the subject DN of the certificates this CA issues to the CN
  // alone, dropping the organizational attributes (C and O) every DN here
  // otherwise carries. It governs what the CA issues, not its own
  // certificate: a CA DN is always the full C, O, CN.
  //
  // The default is the full DN because that is the shape a directoryName
  // name constraint can contain (see ca::detail::subject_dn). A profile whose
  // subject must be organizational (profile::Def::full_dn) refuses the knob at
  // load.
  bool simple_dn = false;
};

// [ca.<purpose>]: one issuing CA, dedicated to the profiles it lists.
struct SigningCa : CaFields {
  // The section key: a stable identifier for this CA's lineage.
  std::string purpose;
  // The EE profiles this CA issues. Each profile belongs to exactly one
  // CA, which is how issuance routes to an issuer.
  std::vector<std::string> profiles;
  // [ca.<purpose>.ee]
  Ee ee;
  // Optional nameConstraints permitted subtrees. Absent means the CA is
  // bounded only by its EKU, which bounds what a certificate may be used
  // for but not who it may be issued to.
  std::vector<std::string> permitted_dns;
  std::vector<std::string> permitted_email;
  std::vector<std::string> permitted_uri;
  // policies = { <profile> = [...] }: the CertificatePolicies OIDs,
  // verbatim.
  std::map<std::string, std::vector<std::string>> policies;

  // The union of `policies` over `profiles`, in profile order, without
  // duplicates.
  std::vector<std::string> ca_policies() const;
};

struct Config {
  Pki pki;
  Pkcs11 pkcs11;
  CaFields root;
  // Keyed by purpose; TOML enforces the uniqueness of the keys itself.
  std::map<std::string, SigningCa> cas;
  // Keys and sections the loader does not know, one message each.
  std::vector<std::string> unknown;

  // The CA named by `purpose`, or nullptr if none carries that name.
  const SigningCa *ca(const std::string &purpose) const;

  // The CA that issues `profile`, or nullptr if no configured CA claims it.
  const SigningCa *ca_for_profile(const std::string &profile) const;
};

std::expected<Config, std::vector<std::string>>
load(const std::filesystem::path &path);

} // namespace cfg
