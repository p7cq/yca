/*
 * Copyright 2026 p7cq <707c71@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <algorithm>
#include <span>
#include <string_view>

namespace profile {

// The subject rules a profile imposes on the certificate it shapes.
enum class Subject {
  // The CN is a hostname and is always added as DNS:CN.
  DnsCn,
  // At least one SAN of any supported type; the CN stays free-form.
  RequireSan,
  // At least one rfc822Name, one of which must equal the CN.
  EmailMatchingCn,
  // Exactly one URI SAN, a SPIFFE ID with a path; the CN stays free-form.
  // The issuing CA certificate must carry a URI name constraint.
  SpiffeId,
};

// One end-entity certificate shape. This table is the only place that says
// what a profile means: which EKU it carries, which key usage bits, what it
// demands of the subject, and how long it may live.
//
// Before adding one, see ca_companion_eku below: not every EKU leaves a CA
// that Botan still accepts as one.
struct Def {
  std::string_view name;
  // extendedKeyUsage. An issuing CA carries the union of the EKUs of the
  // profiles it lists, so it can never be broader than what it may sign.
  std::span<const std::string_view> ekus;
  // keyUsage is digitalSignature, plus keyAgreement when this is set: an
  // ECDH recipient key needs it, an ECDSA signing key must not have it.
  bool key_agreement;
  Subject subject;
  // Whether the subject must carry the organizational attributes (C and O)
  // beside the CN. Set for any profile whose standards put organizational
  // identity in the subject, and for any profile that has to fit inside a
  // directoryName name constraint (see ca::detail::subject_dn).
  bool full_dn;
  // Ceiling on this profile's certificates. 398 days is the TLS Baseline
  // Requirements number; the S/MIME BR cap the Strict and Multipurpose
  // profiles at 825. The TLS profiles keep the historic CA/Browser Forum
  // limit deliberately - private trust is exempt from the SC-081
  // reductions (200 days from 2026, 100 from 2027, 47 from 2029).
  int max_valid_days;
  // Not available through `create`: the CA must never hold the private key.
  bool csr_only;
  // An EKU the issuing CA carries in addition to this profile's own.
  //
  // Botan treats a certificate whose EKU extension is present but names
  // none of serverAuth, clientAuth, OCSPSigning or anyExtendedKeyUsage as
  // not being a CA at all, so an emailProtection-only CA cannot sign, or
  // even put out its own CRL. Adding clientAuth is not a workaround for
  // that: S/MIME BR 7.1.2.2 requires id-kp-emailProtection on a subordinate
  // CA, forbids serverAuth, codeSigning, timeStamping and anyEKU, and
  // permits any other value, and the publicly trusted S/MIME intermediates
  // carry exactly this pair - Sectigo's are even named "Client
  // Authentication and Secure Email CA". The subscriber certificate keeps
  // emailProtection alone, which is what the Strict generation requires of
  // a leaf (7.1.2.3); the generation split does not reach the CA.
  //
  // The cost is that this CA could also mint client-auth leaves. What
  // bounds that is nameConstraints, which 7.1.5 makes the definition of a
  // technically constrained S/MIME subordinate CA.
  std::string_view ca_companion_eku;
};

// The id-kp purposes (RFC 5280 4.2.1.12) a leaf carries, one set per shape.
inline constexpr std::string_view kServerAuth[] = {"1.3.6.1.5.5.7.3.1"};
inline constexpr std::string_view kClientAuth[] = {"1.3.6.1.5.5.7.3.2"};
inline constexpr std::string_view kEmailProtection[] = {"1.3.6.1.5.5.7.3.4"};
inline constexpr std::string_view kServerAndClientAuth[] = {
    "1.3.6.1.5.5.7.3.1", "1.3.6.1.5.5.7.3.2"};

inline constexpr Def kDefs[] = {
    // The TLS profiles are the only ones with no use for an organizational
    // subject: a server is named by its dNSName SANs and a client by the
    // SAN its relying party matches, so [ca.*.ee] simple_dn may reduce them.
    {"server", kServerAuth, false, Subject::DnsCn, false, 398, false, ""},
    {"client", kClientAuth, false, Subject::RequireSan, false, 398, false, ""},
    // S/MIME, as one dual-use certificate carrying both signing and ECDH key
    // agreement rather than a separate signing and encryption pair. There is
    // no key escrow and nonRepudiation is deliberately not asserted.
    // full_dn: an S/MIME subordinate CA counts as technically constrained
    // only with a directoryName subtree beside the rfc822Name one (S/MIME BR
    // 7.1.5), and a bare CN cannot sit inside any non-empty such subtree.
    {"email", kEmailProtection, true, Subject::EmailMatchingCn, true, 825, true,
     "1.3.6.1.5.5.7.3.2"}, // + clientAuth on the CA, see ca_companion_eku
    // X509-SVID: a workload is both ends of a connection, so the leaf
    // carries both purposes (4.4). 30 days is a ceiling for rotation by
    // automation, not a recommended lifetime.
    {"svid", kServerAndClientAuth, false, Subject::SpiffeId, false, 30, false,
     ""},
};

inline std::span<const Def> all() { return kDefs; }

inline const Def *find(std::string_view name) {
  const auto it = std::ranges::find(kDefs, name, &Def::name);
  return it == std::end(kDefs) ? nullptr : it;
}

// The longest life any profile allows, which is what a `list` day window
// must be able to span for an expiring certificate to show up in time.
inline constexpr int max_valid_days() {
  int m = 0;
  for (const Def &d : kDefs)
    m = d.max_valid_days > m ? d.max_valid_days : m;
  return m;
}

} // namespace profile
