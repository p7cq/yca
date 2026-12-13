// Copyright 2026 p7cq <707c71@gmail.com>
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <botan/botan_all.h>

namespace keyalg {

// One key algorithm with its parameter set, named `family-param`. The
// table is the whole vocabulary, so enabling an algorithm in the build
// later renames nothing.
struct Def {
  std::string_view id;
  // Botan's algo_name(), and for ECDSA the group name.
  std::string_view algo;
  std::string_view group;
  // The digest a signature by such a key uses (TLS BR 7.1.3.2); empty
  // where the algorithm takes none.
  std::string_view digest;
  // Whether this build can generate and verify it.
  bool supported;
};

inline constexpr Def kDefs[] = {
    {"ecdsa-p256", "ECDSA", "secp256r1", "SHA-256", true},
    {"ecdsa-p384", "ECDSA", "secp384r1", "SHA-384", true},
    {"ecdsa-p521", "ECDSA", "secp521r1", "SHA-512", true},
    {"ed25519", "Ed25519", "", "", false},
    {"ml-dsa-44", "ML-DSA", "", "", false},
    {"ml-dsa-65", "ML-DSA", "", "", false},
    {"ml-dsa-87", "ML-DSA", "", "", false},
    {"slh-dsa-sha2-128s", "SLH-DSA", "", "", false},
    {"slh-dsa-sha2-128f", "SLH-DSA", "", "", false},
    {"slh-dsa-sha2-192s", "SLH-DSA", "", "", false},
    {"slh-dsa-sha2-192f", "SLH-DSA", "", "", false},
    {"slh-dsa-sha2-256s", "SLH-DSA", "", "", false},
    {"slh-dsa-sha2-256f", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-128s", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-128f", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-192s", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-192f", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-256s", "SLH-DSA", "", "", false},
    {"slh-dsa-shake-256f", "SLH-DSA", "", "", false},
};

inline std::span<const Def> all() { return kDefs; }

inline const Def *find(std::string_view id) {
  const auto it = std::ranges::find(kDefs, id, &Def::id);
  return it == std::end(kDefs) ? nullptr : it;
}

// The supported algorithm `key` is of, or nullptr. A token-held private
// key is not an EC_PublicKey, hence the second cast.
inline const Def *of_key(const Botan::Public_Key &key) {
  const Botan::EC_Group *group = nullptr;
  if (const auto *ec = dynamic_cast<const Botan::EC_PublicKey *>(&key))
    group = &ec->domain();
  else if (const auto *p11 =
               dynamic_cast<const Botan::PKCS11::PKCS11_EC_PrivateKey *>(&key))
    group = &p11->domain();
  for (const Def &d : kDefs)
    if (d.supported && d.algo == key.algo_name() && group &&
        *group == Botan::EC_Group::from_name(d.group))
      return &d;
  return nullptr;
}

// The EC group a configured identifier generates on, by Botan's name.
// Throws for one this build cannot use.
inline std::string group_of(std::string_view id) {
  const Def *alg = find(id);
  if (!alg || !alg->supported)
    throw std::runtime_error("no supported key algorithm '" + std::string(id) +
                             "'");
  return std::string(alg->group);
}

} // namespace keyalg
