// Copyright 2026 p7cq <707c71@gmail.com>
// SPDX-License-Identifier: Apache-2.0

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <botan/botan_all.h>

#include "app.h"
#include "ca.h"
#include "ca_detail.h"
#include "config.h"
#include "keyalg.h"
#include "log.h"
#include "store.h"
#include "util.h"
#include "x509ext.h"

TEST_CASE("cn_key: the form two CNs are compared in") {
  CHECK(util::cn_key("Bob") == "bob");
  // RFC 5280 7.1: case folded, insignificant spaces gone.
  CHECK(util::cn_key("Bob  Smith") == "bob smith");
  CHECK(util::cn_key("  Bob   Smith ") == "bob smith");
  CHECK(util::cn_key("host.example.ca") == "host.example.ca");
  CHECK(util::cn_key("") == "");
  CHECK(util::cn_key("   ") == "");
  // Two names, not one.
  CHECK(util::cn_key("a b") != util::cn_key("a-b"));
  CHECK(util::cn_key("a b") != util::cn_key("ab"));
  // ASCII only: the bytes of any other character stay as they are.
  CHECK(util::cn_key("\xC3\x84RZTE") == "\xC3\x84rzte");
  for (const std::string cn : {"Bob  Smith", " a  B ", "\xC3\x84 X", "x"}) {
    CAPTURE(cn);
    CHECK(util::cn_key(util::cn_key(cn)) == util::cn_key(cn));
  }
}

TEST_CASE("artifact_stem: a file name for every comparison key") {
  CHECK(util::artifact_stem("host.example.ca") == "host.example.ca");
  CHECK(util::artifact_stem("bob smith") == "bob%20smith");
  CHECK(util::artifact_stem("*.example.ca") == "%2a.example.ca");
  CHECK(util::artifact_stem(".hidden") == "%2ehidden");
  CHECK(util::artifact_stem("-rf") == "%2drf");
  CHECK(util::artifact_stem("100%") == "100%25");
  CHECK(util::artifact_stem("a/b") == "a%2fb");
  CHECK(util::artifact_stem("\xC3\xA4") == "%c3%a4");

  // Injective, and nothing a path or a shell trips on.
  std::vector<std::string> stems;
  for (const std::string key :
       {"a b", "a-b", "a%20b", "a_b", "a.b", "ab", "a~b", "a  b", "a/b", "A",
        "a", ".a", "-a", "%2ea", "\xC3\xA4", "%c3%a4"}) {
    CAPTURE(key);
    const std::string stem = util::artifact_stem(key);
    CHECK(std::ranges::find(stems, stem) == stems.end());
    CHECK(stem.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-%") ==
          std::string::npos);
    CHECK(stem.front() != '.');
    CHECK(stem.front() != '-');
    stems.push_back(stem);
  }

  // Over the budget a name is cut and told apart by a hash of the whole
  // key: the same key lands on the same name, another one does not.
  const std::size_t max = app::artifact_stem_max;
  CHECK(util::artifact_stem(std::string(max, 'a')) == std::string(max, 'a'));
  const std::string cut = util::artifact_stem(std::string(max + 1, 'a'));
  CHECK(cut.size() == max);
  CHECK(cut.find('~') == max - 17);
  CHECK(cut == util::artifact_stem(std::string(max + 1, 'a')));
  CHECK(cut != util::artifact_stem(std::string(max + 2, 'a')));
  std::string wide; // 64 characters of four bytes: 768 bytes once encoded
  for (int i = 0; i < 64; ++i)
    wide += "\xF0\x9F\x98\x80";
  CHECK(util::artifact_stem(wide).size() <= max);
  CHECK(util::artifact_stem(wide) != util::artifact_stem(wide + "a"));
  // An escape is never split: the cut backs off to before its '%'.
  const std::string split =
      std::string(max - 18, 'a') + " " + std::string(40, 'a');
  CHECK(util::artifact_stem(split).substr(0, max - 17) ==
        std::string(max - 18, 'a') + "~");
}

TEST_CASE("parse_ipv4 accepts valid addresses") {
  CHECK(util::parse_ipv4("0.0.0.0") == 0u);
  CHECK(util::parse_ipv4("10.0.0.5") == 0x0A000005u);
  CHECK(util::parse_ipv4("192.168.1.1") == 0xC0A80101u);
  CHECK(util::parse_ipv4("255.255.255.255") == 0xFFFFFFFFu);
}

TEST_CASE("parse_ipv4 rejects malformed addresses") {
  CHECK_FALSE(util::parse_ipv4("256.0.0.1"));     // octet > 255
  CHECK_FALSE(util::parse_ipv4("1.2.3"));         // too few octets
  CHECK_FALSE(util::parse_ipv4("1.2.3.4.5"));     // too many octets
  CHECK_FALSE(util::parse_ipv4("1.2.3."));        // empty last octet
  CHECK_FALSE(util::parse_ipv4("1.2..4"));        // empty middle octet
  CHECK_FALSE(util::parse_ipv4("1.2.3.a"));       // non-digit
  CHECK_FALSE(util::parse_ipv4("1.2.3.4444"));    // more than 3 digits
  CHECK_FALSE(util::parse_ipv4(""));              // empty
  CHECK_FALSE(util::parse_ipv4("01.2.3.4"));      // leading zero
  CHECK_FALSE(util::parse_ipv4("192.168.001.1")); // leading zeros
}

TEST_CASE("has_control") {
  CHECK_FALSE(util::has_control(""));
  CHECK_FALSE(util::has_control("Иван Петров")); // UTF-8 is not control
  CHECK(util::has_control("a\nb"));
  CHECK(util::has_control("a\tb"));
  CHECK(util::has_control(std::string_view("a\0b", 3)));
  CHECK(util::has_control("a\x7f"));
}

TEST_CASE("dns_safe / ascii_graphic") {
  CHECK(util::dns_safe("server.ca"));
  CHECK(util::dns_safe("*.wild.ca"));
  CHECK(util::dns_safe("xn--bcher-kva.ca")); // punycode form is fine
  CHECK_FALSE(util::dns_safe(""));
  CHECK_FALSE(util::dns_safe("has space.ca"));
  CHECK_FALSE(util::dns_safe("株.ca")); // raw IDN
  // Structure, not just the charset: the ACME frontend's hostSafe rule.
  CHECK(util::dns_safe("localhost")); // single label
  CHECK(util::dns_safe("Server.CA")); // case carries no meaning
  CHECK(util::dns_safe("a1.ca"));
  CHECK_FALSE(util::dns_safe("a..ca")); // empty label
  CHECK_FALSE(util::dns_safe(".ca"));   // leading dot
  CHECK_FALSE(util::dns_safe("ca."));   // trailing dot
  CHECK_FALSE(util::dns_safe("-a.ca")); // edge hyphens
  CHECK_FALSE(util::dns_safe("a-.ca"));
  CHECK_FALSE(util::dns_safe(std::string(64, 'a') + ".ca"));  // label > 63
  CHECK_FALSE(util::dns_safe(std::string(250, 'a') + ".ca")); // name > 253
  CHECK_FALSE(util::dns_safe("10.0.0.5")); // IPv4 belongs in --san ip
  CHECK_FALSE(util::dns_safe("1.2.3"));    // all-numeric last label
  CHECK_FALSE(util::dns_safe("foo.*.ca")); // '*' only as the whole
  CHECK_FALSE(util::dns_safe("**.ca"));    // leftmost label
  CHECK_FALSE(util::dns_safe("*"));
  CHECK_FALSE(util::dns_safe("*."));
  CHECK_FALSE(util::dns_safe("*.ca")); // a wildcard over a TLD
  CHECK_FALSE(util::dns_safe("*.localhost"));
  CHECK(util::dns_safe("*.in.wild.ca"));
  CHECK(util::ascii_graphic("p@example.ca"));
  CHECK_FALSE(util::ascii_graphic("p @example.ca")); // space
  CHECK_FALSE(util::ascii_graphic("пример@example.ca"));
  CHECK_FALSE(util::ascii_graphic(""));
}

TEST_CASE("uri_safe: absolute, IA5-safe URIs") {
  CHECK(util::uri_safe("spiffe://td.example.ca/workload"));
  CHECK(util::uri_safe("https://example.ca/a?b=c#d"));
  CHECK(util::uri_safe("urn:example:1"));
  CHECK(util::uri_safe("x+y-z.1:v")); // full RFC 3986 scheme charset
  CHECK_FALSE(util::uri_safe(""));
  CHECK_FALSE(util::uri_safe("//example.ca/a"));   // relative: no scheme
  CHECK_FALSE(util::uri_safe("example.ca/a"));     // no scheme
  CHECK_FALSE(util::uri_safe(":value"));           // empty scheme
  CHECK_FALSE(util::uri_safe("https:"));           // empty remainder
  CHECK_FALSE(util::uri_safe("1https://x"));       // scheme starts with digit
  CHECK_FALSE(util::uri_safe("ht tps://example")); // space
  CHECK_FALSE(util::uri_safe("https://exämple"));  // non-ASCII
}

TEST_CASE("spiffe_id_safe: the SPIFFE-ID rules") {
  CHECK(util::spiffe_id_safe("spiffe://example.ca/workload"));
  CHECK(util::spiffe_id_safe("spiffe://example.ca/ns/prod/sa/web"));
  CHECK(util::spiffe_id_safe("spiffe://example.ca"));     // trust domain ID
  CHECK(util::spiffe_id_safe("spiffe://ex-1_2.ca/Wl.1")); // full charsets

  CHECK_FALSE(util::spiffe_id_safe("SPIFFE://example.ca/wl"));  // scheme case
  CHECK_FALSE(util::spiffe_id_safe("spiffe://Example.ca/wl"));  // TD case
  CHECK_FALSE(util::spiffe_id_safe("spiffe:///wl"));            // empty TD
  CHECK_FALSE(util::spiffe_id_safe("spiffe://u@example.ca/w")); // userinfo
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca:8443/w")); // port
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/wl/"));    // trailing
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca//wl"));    // empty seg
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/./wl"));   // relative
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/../wl"));  // relative
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/wl?q=1")); // query
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/wl#f"));   // fragment
  CHECK_FALSE(util::spiffe_id_safe("spiffe://example.ca/wl%20x")); // '%' not
                                                                   // in charset
  // Length caps: 255-byte trust domain, 2048-byte ID.
  CHECK(util::spiffe_id_safe("spiffe://" + std::string(255, 'a')));
  CHECK_FALSE(util::spiffe_id_safe("spiffe://" + std::string(256, 'a')));
  const std::string base = "spiffe://example.ca/";
  CHECK(util::spiffe_id_safe(base + std::string(2048 - base.size(), 'a')));
  CHECK_FALSE(
      util::spiffe_id_safe(base + std::string(2049 - base.size(), 'a')));
}

TEST_CASE("parse_duration") {
  using std::chrono::seconds;
  CHECK(util::parse_duration("30s") == seconds(30));
  CHECK(util::parse_duration("5m") == seconds(300));
  CHECK(util::parse_duration("1h") == seconds(3600));
  CHECK(util::parse_duration("7d") == seconds(7 * 86400));
  CHECK_FALSE(util::parse_duration(""));
  CHECK_FALSE(util::parse_duration("5"));     // no unit
  CHECK_FALSE(util::parse_duration("h"));     // no number
  CHECK_FALSE(util::parse_duration("5x"));    // unknown unit
  CHECK_FALSE(util::parse_duration("-5m"));   // negative
  CHECK_FALSE(util::parse_duration("0s"));    // zero
  CHECK_FALSE(util::parse_duration("1h30m")); // single unit only
}

// --- store (SQLite wrapper) ---

TEST_CASE("store::Database: create_table, insert, select round-trip") {
  const auto path = std::filesystem::temp_directory_path() / "yca_store_ut.db";
  std::filesystem::remove(path);
  store::Database db(path.string());
  db.create_table(
      "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL)");

  auto ins = db.stmt("INSERT INTO t (id, name) VALUES (?1, ?2)");
  ins->bind(1, static_cast<std::size_t>(1));
  ins->bind(2, std::string_view("alice"));
  ins->spin();

  auto sel = db.stmt("SELECT id, name FROM t WHERE id=?1");
  sel->bind(1, static_cast<std::size_t>(1));
  REQUIRE(sel->step());
  CHECK(sel->get_size_t(0) == 1u);
  CHECK(sel->get_str(1) == "alice");
  CHECK_FALSE(sel->step()); // exhausted after the one row

  std::filesystem::remove(path);
}

TEST_CASE("store::Statement::get_blob round-trips binary data") {
  const auto path =
      std::filesystem::temp_directory_path() / "yca_store_blob_ut.db";
  std::filesystem::remove(path);
  store::Database db(path.string());
  db.create_table("CREATE TABLE b (id INTEGER PRIMARY KEY, data BLOB)");

  // No blob bind overload on store::Statement (yca's own tables never write
  // one directly - Botan::Certificate_Store_In_SQL does, through
  // Database::new_statement() below); insert the blob literal instead.
  db.stmt("INSERT INTO b (id, data) VALUES (1, x'00ff10')")->spin();
  db.stmt("INSERT INTO b (id, data) VALUES (2, NULL)")->spin();

  auto sel = db.stmt("SELECT data FROM b WHERE id=1");
  REQUIRE(sel->step());
  const auto [data, len] = sel->get_blob(0);
  REQUIRE(len == 3u);
  CHECK(data[0] == 0x00);
  CHECK(data[1] == 0xff);
  CHECK(data[2] == 0x10);

  auto null_sel = db.stmt("SELECT data FROM b WHERE id=2");
  REQUIRE(null_sel->step());
  const auto [null_data, null_len] = null_sel->get_blob(0);
  CHECK(null_data == nullptr);
  CHECK(null_len == 0u);

  std::filesystem::remove(path);
}

TEST_CASE("store::Database: malformed SQL throws") {
  const auto path =
      std::filesystem::temp_directory_path() / "yca_store_err_ut.db";
  std::filesystem::remove(path);
  store::Database db(path.string());
  CHECK_THROWS_AS(db.create_table("NOT VALID SQL"), store::Error);
  CHECK_THROWS_AS(db.stmt("SELECT * FROM nonexistent_table"), store::Error);
  std::filesystem::remove(path);
}

TEST_CASE("store::Statement: a failed write throws instead of reading as "
          "done") {
  const auto path =
      std::filesystem::temp_directory_path() / "yca_store_step_ut.db";
  std::filesystem::remove(path);
  store::Database db(path.string());
  db.create_table("CREATE TABLE u (k TEXT PRIMARY KEY)");
  db.stmt("INSERT INTO u (k) VALUES ('a')")->spin();
  // A duplicate key: SQLITE_CONSTRAINT used to be indistinguishable from
  // SQLITE_DONE, so the insert "succeeded" with nothing written.
  CHECK_THROWS_AS(db.stmt("INSERT INTO u (k) VALUES ('a')")->spin(),
                  store::Error);
  std::filesystem::remove(path);
}

TEST_CASE("store::Statement: BEGIN IMMEDIATE on a locked store throws") {
  const auto path =
      std::filesystem::temp_directory_path() / "yca_store_lock_ut.db";
  std::filesystem::remove(path);
  store::Database holder(path.string());
  store::Database waiter(path.string()); // busy_timeout 0: fails at once
  holder.stmt("BEGIN IMMEDIATE")->spin();
  // The second writer must not proceed outside a transaction, which is
  // what the check-then-insert sequences in ca.cpp rely on.
  CHECK_THROWS_AS(waiter.stmt("BEGIN IMMEDIATE")->spin(), store::Error);
  holder.stmt("COMMIT")->spin();
  waiter.stmt("BEGIN IMMEDIATE")->spin(); // free again
  waiter.stmt("COMMIT")->spin();
  std::filesystem::remove(path);
}

TEST_CASE("store::Database: new_statement backs a Botan certificate store "
          "over the same connection") {
  const auto path =
      std::filesystem::temp_directory_path() / "yca_store_botan_ut.db";
  std::filesystem::remove(path);
  auto db = std::make_shared<store::Database>(path.string());
  Botan::AutoSeeded_RNG rng;
  Botan::Certificate_Store_In_SQL botan_store(db, "unit-test-pass", rng);

  // The custom tables (via store::Database::stmt) and Botan's own tables
  // (via Certificate_Store_In_SQL, through new_statement) share one
  // connection/file - both must be visible.
  db->create_table("CREATE TABLE IF NOT EXISTS marker (k TEXT PRIMARY KEY)");
  db->stmt("INSERT INTO marker (k) VALUES ('present')")->spin();
  auto q = db->stmt("SELECT k FROM marker");
  REQUIRE(q->step());
  CHECK(q->get_str(0) == "present");

  auto found = botan_store.find_all_certs(Botan::X509_DN(), {});
  CHECK(found.empty());

  std::filesystem::remove(path);
}

// --- hand-encoded X.509 extensions (x509ext) ---

TEST_CASE("x509ext: nameConstraints encode and read back through Botan") {
  // Botan cannot emit this extension but decodes it correctly, so the
  // encoder is checked against Botan's own parser: build a certificate
  // carrying the extension, then read the constraints back off it.
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));
  Botan::X509_Cert_Options o("", 86400);
  o.common_name = "NC Test CA";
  o.CA_key(0);
  o.extensions.add_new(
      std::make_unique<x509ext::Name_Constraints>(x509ext::NameConstraints{
          {"example.ca", "b.test"}, {"mail.example.ca"}, {}}),
      true);
  const auto cert =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);

  const auto &nc = cert.name_constraints();
  const auto &permitted = nc.permitted();
  REQUIRE(permitted.size() == 3);
  // Order is the encoder's: dNSName subtrees, then rfc822Name.
  CHECK(permitted[0].base().type_code() == Botan::GeneralName::NameType::DNS);
  CHECK(permitted[1].base().type_code() == Botan::GeneralName::NameType::DNS);
  CHECK(permitted[2].base().type_code() ==
        Botan::GeneralName::NameType::RFC822);
  // The values arrive intact, checked through the matcher rather than a
  // deprecated accessor: RFC 5280 dNSName matching is by label suffix.
  CHECK(permitted[0].base().matches_dns("example.ca"));
  CHECK(permitted[0].base().matches_dns("www.example.ca"));
  CHECK_FALSE(permitted[0].base().matches_dns("notexample.ca"));
  CHECK(permitted[1].base().matches_dns("b.test"));
  CHECK(nc.excluded().empty());

  // RFC 5280 requires the extension to be critical: a verifier that cannot
  // apply the limit must reject the chain, not ignore it.
  const auto nc_oid = Botan::OID::from_string("X509v3.NameConstraints");
  CHECK(cert.v3_extensions().critical_extension_set(nc_oid));
}

TEST_CASE("x509ext: exclude_all_ip excludes every IPv4 and IPv6 address") {
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));
  Botan::X509_Cert_Options o("", 86400);
  o.common_name = "NC IP CA";
  o.CA_key(0);
  o.extensions.add_new(
      std::make_unique<x509ext::Name_Constraints>(
          x509ext::NameConstraints{{"example.ca"}, {}, {}, true}),
      true);
  const auto cert =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);

  const auto &nc = cert.name_constraints();
  CHECK(nc.permitted().size() == 1);
  const auto &excluded = nc.excluded();
  REQUIRE(excluded.size() == 2);
  CHECK(excluded[0].base().type_code() == Botan::GeneralName::NameType::IPv4);
  CHECK(excluded[1].base().type_code() == Botan::GeneralName::NameType::IPv6);
  CHECK(excluded[0].base().matches_ipv4(*util::parse_ipv4("10.81.12.2")));
  CHECK(excluded[0].base().matches_ipv4(0));
  CHECK(excluded[1].base().matches_ipv6(
      *Botan::IPv6Address::from_string("2001:db8::1")));
}

TEST_CASE("x509ext: URI subtrees encode and read back through Botan") {
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));
  Botan::X509_Cert_Options o("", 86400);
  o.common_name = "NC URI CA";
  o.CA_key(0);
  o.extensions.add_new(
      std::make_unique<x509ext::Name_Constraints>(
          x509ext::NameConstraints{{}, {}, {"example.ca", ".b.test"}, true}),
      true);
  const auto cert =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);

  const auto &nc = cert.name_constraints();
  const auto &permitted = nc.permitted();
  REQUIRE(permitted.size() == 2);
  CHECK(permitted[0].base().type_code() == Botan::GeneralName::NameType::URI);
  CHECK(permitted[1].base().type_code() == Botan::GeneralName::NameType::URI);
  auto uri = [](std::string_view s) { return *Botan::URI::from_string(s); };
  // RFC 5280 URI matching is on the host: a bare one is that host alone,
  // a leading full stop the hosts below it and not the host itself.
  CHECK(permitted[0].base().matches_uri(uri("spiffe://example.ca/wl")));
  CHECK_FALSE(permitted[0].base().matches_uri(uri("spiffe://a.example.ca/wl")));
  CHECK_FALSE(permitted[0].base().matches_uri(uri("spiffe://example.com/wl")));
  CHECK(permitted[1].base().matches_uri(uri("spiffe://a.b.test/wl")));
  CHECK_FALSE(permitted[1].base().matches_uri(uri("spiffe://b.test/wl")));
  // The IP exclusions come with any permitted subtree.
  CHECK(nc.excluded().size() == 2);
  const auto nc_oid = Botan::OID::from_string("X509v3.NameConstraints");
  CHECK(cert.v3_extensions().critical_extension_set(nc_oid));
}

TEST_CASE("x509ext: an empty nameConstraints emits nothing") {
  // A SEQUENCE with no subtrees would permit everything while looking like
  // a constraint, so the extension is omitted instead.
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));
  Botan::X509_Cert_Options o("", 86400);
  o.common_name = "NC Empty CA";
  o.CA_key(0);
  o.extensions.add_new(
      std::make_unique<x509ext::Name_Constraints>(x509ext::NameConstraints{}),
      true);
  const auto cert =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);
  CHECK(cert.name_constraints().permitted().empty());
}

namespace {

const std::string VALID = R"([pki]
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

[ca.tls.ee]
key_algorithm = "ecdsa-p256"
valid_days = 397
)";

// Replaces the FIRST occurrence, so a key spelled the same in two sections
// ("key_algorithm") reaches [root]; the CA's own are anchored on values
// unique to it.
std::string with(const std::string &from, const std::string &to,
                 std::string s = VALID) { // nest calls for multi-field edits
  const auto p = s.find(from);
  if (p != std::string::npos)
    s.replace(p, from.size(), to);
  return s;
}

// Insert a line into a section, anchored on that section's unique cn.
std::string in_root(const std::string &line, const std::string &s = VALID) {
  return with("cn = \"ETS Root E1\"", line + "\ncn = \"ETS Root E1\"", s);
}
std::string in_ca(const std::string &line, const std::string &s = VALID) {
  return with("cn = \"CA E1\"", line + "\ncn = \"CA E1\"", s);
}
std::string in_ee(const std::string &line, const std::string &s = VALID) {
  return with("valid_days = 397", line + "\nvalid_days = 397", s);
}

std::expected<cfg::Config, std::vector<std::string>>
parse(const std::string &toml) {
  const auto path = std::filesystem::temp_directory_path() / "yca_unit.toml";
  std::ofstream(path) << toml;
  auto c = cfg::load(path);
  std::filesystem::remove(path);
  return c;
}

bool loads(const std::string &toml) { return parse(toml).has_value(); }

// Rejection alone is a weak assertion once a file can break several rules at
// once: this pins which rule fired.
bool rejected_for(const std::string &toml, std::string_view needle) {
  const auto c = parse(toml);
  if (c)
    return false;
  for (const auto &e : c.error())
    if (e.find(needle) != std::string::npos)
      return true;
  return false;
}

} // namespace

TEST_CASE("cfg::load accepts a valid config") { CHECK(loads(VALID)); }

TEST_CASE("cfg::load: [ca.<purpose>] policies is optional and verbatim") {
  // Absent: no profile carries policies.
  const auto none = parse(VALID);
  REQUIRE(none.has_value());
  CHECK(none->cas.at("tls").policies.empty());
  CHECK(none->cas.at("tls").ca_policies().empty());

  // Any structure, any depth, several per profile; an empty list is an
  // explicit "none" for that profile.
  const auto c = parse(in_ca("policies = { server = "
                             "[\"1.3.6.1.4.1.32473.1.1\", \"2.23.140.1.2.1\"], "
                             "client = [] }"));
  REQUIRE(c.has_value());
  const auto &pol = c->cas.at("tls").policies;
  CHECK(pol.at("server") ==
        std::vector<std::string>{"1.3.6.1.4.1.32473.1.1", "2.23.140.1.2.1"});
  CHECK(pol.at("client").empty());

  // A [ca.<purpose>.policies] sub-table is the same table to TOML.
  const auto sub = parse(VALID + R"(
[ca.tls.policies]
server = ["1.3.6.1.4.1.32473.1.1", "2.23.140.1.2.1"]
client = []
)");
  REQUIRE(sub.has_value());
  CHECK(sub->cas.at("tls").policies == pol);
}

TEST_CASE("cfg::load: [ca.<purpose>] policies rejects bad entries") {
  auto pol = [](const std::string &body) {
    return in_ca("policies = { " + body + " }");
  };
  CHECK(rejected_for(in_ca("policies = 1"),
                     "[ca.tls] policies: must be a table"));
  CHECK(rejected_for(pol("email = [\"1.2.3\"]"),
                     "[ca.tls] policies.email: not a profile this CA lists"));
  CHECK(rejected_for(pol("server = \"1.2.3\""),
                     "policies.server: must be an array"));
  CHECK(rejected_for(pol("server = [1]"),
                     "policies.server: entries must be strings"));
  CHECK(rejected_for(pol("server = [\"1.2.x\"]"),
                     "policies.server: invalid OID"));
  CHECK(rejected_for(pol("server = [\"1.02.3\"]"),
                     "policies.server: invalid OID"));
  CHECK(rejected_for(pol("server = [\"\"]"), "policies.server: invalid OID"));
  CHECK(rejected_for(pol("server = [\"2.5.29.32.0\"]"), "anyPolicy"));
  CHECK(rejected_for(pol("server = [\"1.2.3\", \"1.2.3\"]"),
                     "policies.server: duplicate OID '1.2.3'"));
}

TEST_CASE("cfg::SigningCa::ca_policies is the union in profile order") {
  cfg::SigningCa ca;
  ca.profiles = {"server", "client"};
  ca.policies = {{"client", {"1.2.3", "1.2.4"}},
                 {"server", {"1.2.5", "1.2.3"}}};
  CHECK(ca.ca_policies() ==
        std::vector<std::string>{"1.2.5", "1.2.3", "1.2.4"});
}

TEST_CASE("cfg::load parses values") {
  const auto c = parse(VALID);
  REQUIRE(c.has_value());
  CHECK(c->pki.repository_host == "pki.example.ca");
  CHECK(c->root.key_algorithm == "ecdsa-p384");
  CHECK(c->cas.at("tls").purpose == "tls");
  CHECK(c->cas.at("tls").profiles ==
        std::vector<std::string>{"server", "client"});
  CHECK(c->cas.at("tls").ee.valid_days == 397);
  CHECK(c->cas.at("tls").ee.key_algorithm == "ecdsa-p256");
  // Slugs derive from the prefixes at generation 1; never parsed.
  CHECK(c->root.slug == "ets-root-e1");
  CHECK(c->cas.at("tls").slug == "ca-e1");
}

TEST_CASE("cfg::load: only Botan curve names, no prime256v1 alias") {
  CHECK_FALSE(loads(with("key_algorithm = \"ecdsa-p256\"",
                         "key_algorithm = \"prime256v1\"")));
}

TEST_CASE("cfg::load rejects invalid configs") {
  // Bare "key_algorithm" hits [root]: it is the first section spelling it.
  CHECK_FALSE(loads(
      with("key_algorithm = \"ecdsa-p384\"", "key_algorithm = \"rsa-2048\"")));
  // The old spellings are not identifiers.
  CHECK(rejected_for(
      with("key_algorithm = \"ecdsa-p384\"", "key_algorithm = \"secp384r1\""),
      "[root] key_algorithm: unknown key algorithm 'secp384r1' "
      "(supported: ecdsa-p256, ecdsa-p384, ecdsa-p521)"));
  // In the vocabulary, not in this build.
  CHECK(rejected_for(
      with("key_algorithm = \"ecdsa-p384\"", "key_algorithm = \"ml-dsa-65\""),
      "yca does not support the key algorithm 'ml-dsa-65'"));
  CHECK_FALSE(loads(with("country_code = \"CA\"", "country_code = \"CAN\"")));
  // An integer is never truncated into range: 2^32 + 8192 is not 8192.
  CHECK(rejected_for(with("valid_days = 8192", "valid_days = 4294975488"),
                     "[root] valid_days: out of range"));
  CHECK(rejected_for(with("valid_days = 8192", "valid_days = 9133"),
                     "[root] valid_days: must be in [1, 9132]"));
  CHECK_FALSE(loads(with("valid_days = 397", "valid_days = 500")));
  CHECK_FALSE(loads(with("org_name = \"Example\"", "org_name = \"\"")));
  CHECK_FALSE(loads(with("cn = \"CA E1\"\n", "")));

  // The EE validity must sit under its own CA's lifetime.
  const std::string short_ca =
      with("valid_days = 397", "valid_days = 20",
           with("valid_days = 8112", "valid_days = 30"));
  CHECK(loads(short_ca)); // ee 20 < 30: fine
  CHECK_FALSE(loads(with("valid_days = 20", "valid_days = 30",
                         short_ca))); // no longer under its CA
  CHECK_FALSE(loads(with("valid_days = 397", "valid_days = 8112")));
  // ...and the CA's under the root's.
  CHECK(rejected_for(with("valid_days = 8192", "valid_days = 8000"),
                     "must be < [root] valid_days"));
}

TEST_CASE("cfg::load: sections are required") {
  CHECK(rejected_for(with("[pki]\n", ""), "missing section [pki]"));
  CHECK(rejected_for(with("[root]\n", ""), "missing section [root]"));
  // No issuing CA at all: nothing could ever be issued. Truncating rather
  // than dropping the header, which would fold the CA's keys into [root].
  CHECK(rejected_for(VALID.substr(0, VALID.find("[ca.tls]")), "no issuing CA"));
}

TEST_CASE("cfg::load: the purpose names the [ca.*] section") {
  CHECK(loads(with("[ca.tls.ee]", "[ca.email-sign.ee]",
                   with("[ca.tls]", "[ca.email-sign]"))));
  // 'root' names the anchor, declared in its own section.
  CHECK(rejected_for(with("[ca.tls]", "[ca.root]"), "[ca.root]"));
  // The purpose ends up in messages and selectors: same charset as a slug.
  CHECK(
      rejected_for(with("[ca.tls]", "[ca.\"TLS Certs\"]"), "lowercase ASCII"));
}

TEST_CASE("cfg::load: profiles are declared, known and owned by one CA") {
  CHECK(rejected_for(with("profiles = [\"server\", \"client\"]\n", ""),
                     "profiles: missing"));
  CHECK(
      rejected_for(with("profiles = [\"server\", \"client\"]", "profiles = []"),
                   "at least one profile"));
  CHECK(
      rejected_for(with("\"client\"", "\"smoke-signals\""), "unknown profile"));
  // A second CA claiming a profile the first already owns: the profile
  // decides the issuer, so two owners would make issuance ambiguous.
  const std::string second = R"(
[ca.other]
profiles = ["server"]
cn = "Other CA E1"
key_algorithm = "ecdsa-p384"
valid_days = 8112
slug_prefix = "other-e"

[ca.other.ee]
key_algorithm = "ecdsa-p256"
valid_days = 397
)";
  CHECK(rejected_for(VALID + second, "belongs to exactly one CA"));

  // Split across two CAs it loads, and each profile routes to its own.
  const auto split = parse(
      with("profiles = [\"server\", \"client\"]", "profiles = [\"client\"]") +
      second);
  REQUIRE(split.has_value());
  CHECK(split->cas.size() == 2);
  REQUIRE(split->ca_for_profile("server"));
  REQUIRE(split->ca_for_profile("client"));
  CHECK(split->ca_for_profile("server")->purpose == "other");
  CHECK(split->ca_for_profile("client")->purpose == "tls");
  // A profile nobody claims is not a config error: that PKI simply does
  // not issue it, and issuance says so.
  CHECK_FALSE(split->ca_for_profile("email"));
}

TEST_CASE("cfg::load: a CA listing svid declares its trust domains") {
  const std::string svid = with(
      "valid_days = 397", "valid_days = 30",
      with("profiles = [\"server\", \"client\"]", "profiles = [\"svid\"]"));
  const std::string bound = in_ca("permitted_uri = [\"example.ca\"]", svid);
  CHECK(loads(bound));
  CHECK(rejected_for(svid,
                     "[ca.tls] permitted_uri: required by the 'svid' profile"));
  // An SVID is short-lived: the profile's ceiling binds the EE valid_days.
  CHECK(rejected_for(with("valid_days = 30", "valid_days = 31", bound),
                     "cannot exceed 30, the ceiling of the 'svid' profile"));
}

TEST_CASE("cfg::load: a CA cn is at most 64 characters") {
  auto ca_cn = [](const std::string &cn) {
    return with("cn = \"CA E1\"", "cn = \"" + cn + "\"");
  };
  CHECK(loads(ca_cn(std::string(64, 'a'))));
  CHECK(rejected_for(ca_cn(std::string(65, 'a')),
                     "[ca.tls] cn: must be at most 64 characters"));
  CHECK(rejected_for(
      with("cn = \"ETS Root E1\"", "cn = \"" + std::string(65, 'a') + "\""),
      "[root] cn: must be at most 64 characters"));
  // Characters, not bytes: 64 two-byte characters are 128 bytes.
  std::string wide;
  for (int i = 0; i < 64; ++i)
    wide += "\xC3\xA4";
  CHECK(loads(ca_cn(wide)));
  CHECK(rejected_for(ca_cn(wide + "\xC3\xA4"),
                     "[ca.tls] cn: must be at most 64 characters"));
}

TEST_CASE("cfg::load: names are free-form UTF-8, slugs are strict ASCII") {
  // cn fields are DN-only (UTF8String): any script is legal.
  CHECK(loads(with("org_name = \"Example\"", "org_name = \"Компания 株\"")));
  CHECK(loads(with("cn = \"ETS Root E1\"", "cn = \"ETS 株 Root E1\"")));
  CHECK(loads(with("cn = \"CA E1\"", "cn = \"CA ﺵﺮﻛﺓ\"")));
  // Declared slug prefixes go verbatim into URLs/file names (as
  // <prefix><generation>): lowercase ASCII only.
  CHECK_FALSE(
      loads(with("slug_prefix = \"ets-root-e\"", "slug_prefix = \"ets-株\"")));
  CHECK_FALSE(loads(with("slug_prefix = \"ets-root-e\"",
                         "slug_prefix = \"ETS Root E\""))); // case + spaces
  CHECK_FALSE(loads(with("slug_prefix = \"ets-root-e\"",
                         "slug_prefix = \"ets_root_e\""))); // kebab-case only
  CHECK(rejected_for(
      with("slug_prefix = \"ca-e\"", "slug_prefix = \"ets-root-e\""),
      "share the same slug_prefix"));
  CHECK(rejected_for(
      with("slug_prefix = \"ca-e\"", "slug_prefix = \"ets-root-e1\""),
      "differ only by digits"));
  CHECK_FALSE(loads(with("slug_prefix = \"ca-e\"\n", ""))); // required
  // Two CAs must not share a CN either: it identifies a generation in
  // cert_index and in a CRL's issuer field.
  CHECK(rejected_for(with("cn = \"CA E1\"", "cn = \"ETS Root E1\""),
                     "share the same cn"));
}

TEST_CASE("cfg::load: csr_key_algorithms, the key algorithms a CSR may bring") {
  using V = std::vector<std::string>;
  // Left out, it is key_algorithm alone: one policy for create and sign.
  const auto plain = parse(VALID);
  REQUIRE(plain.has_value());
  CHECK(plain->cas.at("tls").ee.csr_key_algorithms == V{"ecdsa-p256"});

  const auto both =
      parse(in_ee("csr_key_algorithms = [\"ecdsa-p256\", \"ecdsa-p384\"]"));
  REQUIRE(both.has_value());
  CHECK(both->cas.at("tls").ee.csr_key_algorithms ==
        V{"ecdsa-p256", "ecdsa-p384"});

  // A key the CA generates is a key it accepts.
  CHECK(rejected_for(in_ee("csr_key_algorithms = [\"ecdsa-p384\"]"),
                     "[ca.tls.ee] csr_key_algorithms: must include "
                     "key_algorithm ('ecdsa-p256')"));
  CHECK(rejected_for(in_ee("csr_key_algorithms = []"),
                     "at least one key algorithm"));
  CHECK(rejected_for(
      in_ee("csr_key_algorithms = [\"ecdsa-p256\", \"ecdsa-p256\"]"),
      "csr_key_algorithms: duplicate 'ecdsa-p256'"));
  CHECK(
      rejected_for(in_ee("csr_key_algorithms = [\"ecdsa-p256\", \"rsa-2048\"]"),
                   "csr_key_algorithms: unknown key algorithm 'rsa-2048'"));
  CHECK(rejected_for(
      in_ee("csr_key_algorithms = [\"ecdsa-p256\", \"ed25519\"]"),
      "csr_key_algorithms: yca does not support the key algorithm 'ed25519'"));
  CHECK(rejected_for(in_ee("csr_key_algorithms = \"ecdsa-p256\""),
                     "csr_key_algorithms: must be an array"));
  CHECK(rejected_for(in_ee("csr_key_algorithms = [\"ecdsa-p256\", 384]"),
                     "csr_key_algorithms: entries must be strings"));
}

TEST_CASE("cfg::load: simple_dn is a preference the profile may veto") {
  // Absent means the organizational DN: the shape a directoryName name
  // constraint can contain. Defaulting the other way would leave an S/MIME
  // CA silently unconstrainable.
  const auto plain = parse(VALID);
  REQUIRE(plain.has_value());
  CHECK_FALSE(plain->cas.at("tls").ee.simple_dn);

  // Honored on a CA whose profiles all tolerate a bare CN.
  const auto simple = parse(in_ee("simple_dn = true"));
  REQUIRE(simple.has_value());
  CHECK(simple->cas.at("tls").ee.simple_dn);
  CHECK(loads(in_ee("simple_dn = false")));

  // Refused, not silently dropped, on a CA carrying a profile whose subject
  // must be organizational: the store would otherwise hold a knob it does
  // not honor.
  CHECK(rejected_for(
      in_ee("simple_dn = true", with("profiles = [\"server\", \"client\"]",
                                     "profiles = [\"server\", \"email\"]")),
      "simple_dn: the 'email' profile"));
  CHECK(rejected_for(in_ee("simple_dn = \"yes\""), "must be a boolean"));
}

TEST_CASE("ca::detail::subject_dn encodes C, O, CN") {
  cfg::Pki pki;
  pki.org_name = "Example";
  pki.country_code = "CA";

  // The sequence is the assertion: a directoryName constraint is compared
  // position by position, so C=CA, O=Example contains this DN only in this
  // order (RFC 5280 4.2.1.10, docs/multi-ca-blueprint.md 9.2.2).
  const auto full = ca::detail::subject_dn(pki, "p@example.ca", false);
  REQUIRE(full.rdns().size() == 3);
  CHECK(full.rdns()[0][0].first == Botan::OID::from_string("X520.Country"));
  CHECK(full.rdns()[0][0].second.value() == "CA");
  CHECK(full.rdns()[1][0].first ==
        Botan::OID::from_string("X520.Organization"));
  CHECK(full.rdns()[1][0].second.value() == "Example");
  CHECK(full.rdns()[2][0].first == Botan::OID::from_string("X520.CommonName"));
  CHECK(full.rdns()[2][0].second.value() == "p@example.ca");

  const auto simple = ca::detail::subject_dn(pki, "www.example.ca", true);
  REQUIRE(simple.rdns().size() == 1);
  CHECK(simple.rdns()[0][0].first ==
        Botan::OID::from_string("X520.CommonName"));
  CHECK(simple.rdns()[0][0].second.value() == "www.example.ca");

  // Round-trips through Botan's own decoder in the same order: the encoding
  // is what a verifier compares, not the in-memory vector.
  std::vector<uint8_t> der;
  Botan::DER_Encoder(der).encode(full);
  Botan::X509_DN back;
  Botan::BER_Decoder(der).decode(back);
  REQUIRE(back.rdns().size() == 3);
  CHECK(back.rdns()[0][0].first == Botan::OID::from_string("X520.Country"));
  CHECK(back.rdns()[2][0].first == Botan::OID::from_string("X520.CommonName"));
}

TEST_CASE("cfg::load: key_backend defaults to internal per CA") {
  const auto c = parse(VALID);
  REQUIRE(c.has_value());
  CHECK(c->root.key_backend == "internal");
  CHECK(c->cas.at("tls").key_backend == "internal");
  CHECK(c->root.token_label.empty());
}

TEST_CASE("cfg::load: pkcs11 layouts") {
  const std::string P11 =
      "\n[pkcs11]\nmodule = \"/usr/lib/opensc-pkcs11.so\"\n";
  const std::string LABEL = "token_label = \"ets\"\n";
  const std::string ON_TOKEN = "key_backend = \"pkcs11\"";

  // Single token: both CAs on the shared default label.
  const auto single = parse(in_ca(ON_TOKEN, in_root(ON_TOKEN)) + P11 + LABEL);
  REQUIRE(single.has_value());
  CHECK(single->root.token_label == "ets");
  CHECK(single->cas.at("tls").token_label == "ets");

  // Split tokens: the root declares a label of its own.
  const auto split = parse(
      in_ca(ON_TOKEN, in_root(ON_TOKEN + "\ntoken_label = \"ets-root\"")) +
      P11 + LABEL);
  REQUIRE(split.has_value());
  CHECK(split->root.token_label == "ets-root");
  CHECK(split->cas.at("tls").token_label == "ets");

  // Hybrid: only the root on a token. No [pkcs11] token_label is needed,
  // since the root carries its own and no other CA asks for one.
  const auto hybrid =
      parse(in_root(ON_TOKEN + "\ntoken_label = \"ets-root\"") + P11);
  REQUIRE(hybrid.has_value());
  CHECK(hybrid->cas.at("tls").key_backend == "internal");

  // A token-held CA with no label anywhere to fall back on.
  CHECK(rejected_for(in_root(ON_TOKEN) + P11, "sets no default"));
  // The module is required as soon as any key is on a token.
  CHECK(
      rejected_for(in_ca(ON_TOKEN, in_root(ON_TOKEN)) + "\n[pkcs11]\n" + LABEL,
                   "module: required"));
  // The rejected layout: an internal root under a token-held issuing key
  // would protect the replaceable key better than the anchor.
  CHECK(rejected_for(in_ca(ON_TOKEN) + P11 + LABEL, "misplaced trust"));
  // Unknown backend, orphan label, orphan section, oversized label.
  CHECK(rejected_for(in_root("key_backend = \"tpm\""), "key_backend"));
  CHECK(rejected_for(in_root("token_label = \"ets\""),
                     "key_backend is not \"pkcs11\""));
  CHECK(rejected_for(VALID + P11 + LABEL, "no CA key uses the pkcs11"));
  CHECK(
      rejected_for(in_root(ON_TOKEN) + P11 +
                       "token_label = \"012345678901234567890123456789012\"\n",
                   "PKCS#11"));
}

TEST_CASE("cfg::load: permitted_uri entries are URI name constraints") {
  auto uri = [](const std::string &entries) {
    return in_ca("permitted_uri = [" + entries + "]");
  };
  const auto c = parse(uri("\"example.ca\", \".example.ca\""));
  REQUIRE(c.has_value());
  CHECK(c->cas.at("tls").permitted_uri ==
        std::vector<std::string>{"example.ca", ".example.ca"});

  // Anything Botan would not decode back as written is refused at load: a
  // CA certificate carrying it could not be read again.
  for (const std::string bad :
       {"Example.ca", "ca", ".ca", "ex_1.ca", "example.ca.", "*.example.ca",
        "spiffe://example.ca", "10.81.12.2", ""}) {
    CAPTURE(bad);
    CHECK(rejected_for(uri(std::format("\"{}\"", bad)),
                       "is not a lowercase DNS host name"));
  }
  CHECK(rejected_for(uri(""), "must list at least one subtree"));
  CHECK(rejected_for(in_ca("permitted_uri = \"example.ca\""),
                     "must be an array"));
}

TEST_CASE("cfg::load: a subtree has to decode back as written") {
  // Botan lowercases what it decodes, so an uppercase entry never matches
  // the file again in `config diff`; an all-numeric one it does not decode
  // at all, and the CA certificate carrying it validates nothing.
  for (const std::string field : {"permitted_dns", "permitted_email"})
    for (const std::string bad : {"Example.ca", "1.2", "10.81.12.2"}) {
      CAPTURE(field);
      CAPTURE(bad);
      CHECK(rejected_for(in_ca(std::format("{} = [\"{}\"]", field, bad)),
                         "is not a lowercase DNS host name"));
    }
  CHECK(rejected_for(in_ca("permitted_email = [\".Example.ca\"]"),
                     "is not a lowercase DNS host name"));
  CHECK(loads(in_ca("permitted_dns = [\"example.ca\"]\n"
                    "permitted_email = [\"example.ca\", \".example.ca\"]")));
  // The forms each field takes are unchanged.
  CHECK(rejected_for(in_ca("permitted_dns = [\".example.ca\"]"),
                     "is not a lowercase DNS host name"));
  CHECK(rejected_for(in_ca("permitted_email = [\"user@example.ca\"]"),
                     "is a mailbox"));
}

TEST_CASE("cfg::load: unknown keys are collected, not load errors") {
  auto unknown = [](const std::string &toml) {
    const auto c = parse(toml);
    REQUIRE(c.has_value());
    return c->unknown;
  };
  using V = std::vector<std::string>;

  // Every key the loader reads is known, in every section.
  const std::string ON_TOKEN = "key_backend = \"pkcs11\"";
  CHECK(
      unknown(in_ee("simple_dn = true",
                    in_ca("permitted_dns = [\"example.ca\"]\n"
                          "permitted_email = [\"example.ca\"]\n"
                          "permitted_uri = [\"example.ca\"]\n"
                          "policies = { server = [\"1.2.3\"] }\n" +
                              ON_TOKEN,
                          in_root(ON_TOKEN + "\ntoken_label = \"ets-root\""))) +
              "\n[pkcs11]\nmodule = \"/usr/lib/opensc-pkcs11.so\"\n"
              "token_label = \"ets\"\n")
          .empty());

  CHECK(unknown(with("country_code = \"CA\"",
                     "contry = \"CA\"\ncountry_code = \"CA\"")) ==
        V{"[pki] contry: unknown key"});
  // A key valid in [ca.*] only is unknown in [root].
  CHECK(unknown(in_root("simple_dn = true")) ==
        V{"[root] simple_dn: unknown key"});
  // The EE settings moved to [ca.<purpose>.ee].
  CHECK(unknown(in_ca("simple_dn = true")) ==
        V{"[ca.tls] simple_dn: unknown key"});
  CHECK(unknown(in_ca("ee_valid_days = 90")) ==
        V{"[ca.tls] ee_valid_days: unknown key"});
  CHECK(unknown(in_ee("stray = 1")) == V{"[ca.tls.ee] stray: unknown key"});
  CHECK(rejected_for(with("[ca.tls.ee]\nkey_algorithm = \"ecdsa-p256\"\n"
                          "valid_days = 397\n",
                          ""),
                     "missing section [ca.tls.ee]"));
  CHECK(unknown(in_ca("permited_dns = [\"example.ca\"]")) ==
        V{"[ca.tls] permited_dns: unknown key"});
  // The digest follows the signing key; it is not config any more.
  CHECK(unknown(in_root("digest = \"SHA-384\"")) ==
        V{"[root] digest: unknown key"});
  // key_algorithm replaced it.
  CHECK(unknown(in_root("curve = \"secp384r1\"")) ==
        V{"[root] curve: unknown key"});
  CHECK(unknown(in_ca("ee_digest = \"SHA-256\"")) ==
        V{"[ca.tls] ee_digest: unknown key"});
  CHECK(unknown(in_root(ON_TOKEN + "\ntoken_label = \"ets-root\"") +
                "\n[pkcs11]\nmodule = \"/usr/lib/opensc-pkcs11.so\"\n"
                "modul = \"x\"\n") == V{"[pkcs11] modul: unknown key"});
  CHECK(unknown(VALID + "\n[pkcs1l]\nmodule = \"x\"\n") ==
        V{"[pkcs1l]: unknown section"});
  CHECK(unknown("stray = true\n" + VALID) ==
        V{"stray: unknown key outside any section"});

  // A file that fails anyway lists them with its errors.
  CHECK(rejected_for(in_ca("stray = 1", with("key_algorithm = \"ecdsa-p384\"",
                                             "key_algorithm = \"rsa-2048\"")),
                     "[ca.tls] stray: unknown key"));
}

TEST_CASE("cfg::load validates repository_host as a DNS host, optional :port") {
  auto url = [](const char *v) {
    return loads(with("repository_host = \"pki.example.ca\"",
                      std::string("repository_host = \"") + v + "\""));
  };
  CHECK(url("pki.example.ca"));
  CHECK(url("pki.example.ca:8080"));
  CHECK(url("localhost"));
  CHECK_FALSE(url("pki.example_light.ca"));  // underscore: not a DNS name
  CHECK_FALSE(url("pki.白.ca"));             // raw IDN
  CHECK_FALSE(url("pki..example.ca"));       // empty label
  CHECK_FALSE(url("-pki.example.ca"));       // leading hyphen
  CHECK_FALSE(url("pki.example.ca-"));       // trailing hyphen
  CHECK_FALSE(url("pki.example.ca/pki"));    // no path
  CHECK_FALSE(url("http://pki.example.ca")); // no scheme
  CHECK_FALSE(url("pki.example.ca:0"));      // bad port
  CHECK_FALSE(url("pki.example.ca:65536"));  // bad port
  CHECK_FALSE(url("pki.example.ca:"));       // empty port
}

// --- ca API tests: a real (tiny) PKI in a temp dir, secp256r1 for speed ---

namespace {

constexpr std::string_view kPass = "unit-test-pass";

struct TempPki {
  std::filesystem::path dir;
  cfg::Config config;

  TempPki() {
    log::config().default_level = log::Level::OFF; // keep test output clean
    dir = std::filesystem::temp_directory_path() / "yca_ca_ut";
    std::filesystem::remove_all(dir);
    config.pki.org_name = "Example";
    config.pki.country_code = "CA";
    config.pki.repository_host = "pki.unit.ca";
    config.root.cn = "UT Root E1";
    config.root.key_algorithm = "ecdsa-p256"; // (Config built by hand,
                                              // no cfg::load validation here)
    config.root.valid_days = 3650;
    config.root.slug_prefix = "ut-root-e";
    config.root.slug = "ut-root-e1";
    cfg::SigningCa ca;
    ca.purpose = "tls";
    ca.profiles = {"server", "client"};
    ca.cn = "UT CA E1";
    ca.key_algorithm = "ecdsa-p256";
    ca.valid_days = 3000;
    ca.slug_prefix = "ut-ca-e";
    ca.slug = "ut-ca-e1";
    ca.ee.key_algorithm = "ecdsa-p256";
    ca.ee.csr_key_algorithms = {"ecdsa-p256"};
    ca.ee.valid_days = 90;
    ca.policies = {{"server", {"1.3.6.1.4.1.32473.1.1"}},
                   {"client", {"1.3.6.1.4.1.32473.1.2"}}};
    config.cas.emplace(ca.purpose, std::move(ca));
  }
  ~TempPki() { std::filesystem::remove_all(dir); }
};

} // namespace

TEST_CASE("ca::load_config on an uninitialized dir returns nullopt") {
  TempPki t;
  CHECK_FALSE(ca::load_config(t.dir).has_value());
}

TEST_CASE("ca::detail::active_ca resolves the generation from the store") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto db = t.dir / "ca-store.db";

  {
    // init records generation 1 of both CAs.
    auto h = ca::detail::open_store(db);
    const auto root = ca::detail::active_ca(*h, "root");
    const auto sign = ca::detail::active_ca(*h, eff->cas.at("tls").purpose);
    CHECK(root.gen == 1);
    CHECK(root.slug == t.config.root.slug);
    CHECK(root.cn == t.config.root.cn);
    CHECK(sign.gen == 1);
    CHECK(sign.slug == t.config.cas.at("tls").slug);
  }
  {
    // A later generation wins over the config: the store is the answer.
    store::Database h(db.string());
    h.stmt("UPDATE ca_cert_index SET status='retiring' "
           "WHERE kind='signing' AND gen=1")
        ->spin();
    h.stmt("INSERT INTO ca_cert_index "
           "(kind,purpose,gen,cn,slug,status,key_backend,token_label) "
           "VALUES ('signing','tls',2,'UT CA "
           "E2','ut-ca-e2','active','internal','')")
        ->spin();
    const auto sign = ca::detail::active_ca(h, eff->cas.at("tls").purpose);
    CHECK(sign.gen == 2);
    CHECK(sign.cn == "UT CA E2");
    CHECK(sign.slug == "ut-ca-e2");
    // The root is untouched by a signing rotation.
    CHECK(ca::detail::active_ca(h, "root").gen == 1);
  }
  {
    // No fallback to the config: a CA without an active row is a broken
    // store, not generation 1.
    store::Database h(db.string());
    h.stmt("DELETE FROM ca_cert_index WHERE kind='signing'")->spin();
    CHECK_THROWS(ca::detail::active_ca(h, eff->cas.at("tls").purpose));
  }
}

TEST_CASE("a store of another schema version is refused, not initialized") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  const auto db = (t.dir / "ca-store.db").string();
  auto set_version = [&](int v) {
    store::Database(db)
        .stmt(std::format("PRAGMA user_version = {}", v))
        ->spin();
  };
  CHECK(ca::is_initialized(t.dir));

  // A 0.7.x store: tables, no version.
  set_version(0);
  CHECK_THROWS_AS(ca::is_initialized(t.dir), ca::StoreVersionError);
  CHECK_THROWS_AS(ca::init(t.config, t.dir, kPass), ca::StoreVersionError);
  CHECK_THROWS_AS(ca::load_config(t.dir), ca::StoreVersionError);

  // A 0.8 store, from before cert_index had cn_key.
  set_version(1);
  CHECK_THROWS_AS(ca::is_initialized(t.dir), ca::StoreVersionError);

  // Written by a newer yca.
  set_version(static_cast<int>(app::schema_version) + 1);
  CHECK_THROWS_AS(ca::is_initialized(t.dir), ca::StoreVersionError);

  set_version(static_cast<int>(app::schema_version));
  CHECK(ca::is_initialized(t.dir));
}

TEST_CASE("an existing generation's key is found from the facts") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "f1.ut.ca", {}));

  // The config now describes another generation altogether: a different
  // key algorithm, and keys on a token that does not exist.
  eff->root.key_algorithm = "ecdsa-p521";
  eff->root.key_backend = "pkcs11";
  eff->root.token_label = "nowhere";
  auto &tls = eff->cas.at("tls");
  tls.key_algorithm = "ecdsa-p521";
  tls.key_backend = "pkcs11";
  tls.token_label = "nowhere";

  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "f2.ut.ca", {}));
  CHECK(ca::revoke(*eff, t.dir, kPass, "server", "f1.ut.ca", "superseded"));
  CHECK(ca::refresh_crl(*eff, t.dir, kPass));

  auto h = ca::detail::open_store(t.dir / "ca-store.db");
  for (const char *purpose : {"root", "tls"}) {
    const auto g = ca::detail::active_ca(*h, purpose);
    CHECK(g.key_backend == "internal");
    CHECK(g.token_label.empty());
  }
}

TEST_CASE(
    "renew mints what the file describes; the predecessor keeps its own") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "old.ut.ca", {}));

  // yca.toml as edited since init.
  cfg::Config file = t.config;
  auto &tls = file.cas.at("tls");
  tls.key_algorithm = "ecdsa-p384";
  tls.valid_days = 1000;
  tls.slug_prefix = "ut-next-e";
  tls.permitted_dns = {"ut.ca"};
  REQUIRE(ca::renew_signing_ca(file, t.dir, kPass, "tls", "UT CA E2"));

  const auto ca_dir = t.dir / "ca";
  const Botan::X509_Certificate gen2((ca_dir / "ut-next-e2.pem").string());
  CHECK(gen2.subject_public_key()->key_length() == 384);
  CHECK(gen2.not_after().time_since_epoch() -
            gen2.not_before().time_since_epoch() ==
        1000ULL * 24 * 60 * 60);
  CHECK_FALSE(gen2.name_constraints().permitted().empty());

  auto sig = [](const Botan::X509_Object &o) {
    return o.signature_algorithm().oid().human_name_or_empty();
  };
  // The new generation issues, with its own key.
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "new.ut.ca", {}));
  CHECK(sig(Botan::X509_Certificate(
            (t.dir / "ee" / "server" / "new.ut.ca.crt").string())) ==
        "ECDSA/SHA-384");
  // The retiring one still answers for what it issued, with its P-256 key.
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "server", "old.ut.ca", "superseded"));
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass));
  const Botan::X509_CRL old_crl((ca_dir / "ut-ca-e1.crl").string());
  CHECK(old_crl.get_revoked().size() == 1);
  CHECK(sig(old_crl) == "ECDSA/SHA-256");
  CHECK(sig(Botan::X509_CRL((ca_dir / "ut-next-e2.crl").string())) ==
        "ECDSA/SHA-384");
}

TEST_CASE("a ceremony refuses a slug another generation already carries") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  // The file moved tls to another prefix and hands its old one to a new CA:
  // valid as a file, but ut-ca-e1 is generation 1 of tls.
  cfg::Config file = t.config;
  cfg::SigningCa mail = file.cas.at("tls");
  file.cas.at("tls").slug_prefix = "ut-moved-e";
  mail.purpose = "mail";
  mail.cn = "UT Mail E1";
  mail.profiles = {"email"};
  mail.policies.clear();
  file.cas.emplace(mail.purpose, mail);
  CHECK_FALSE(ca::add_signing_ca(file, t.dir, kPass, "mail"));
  // Only the slug stood in the way.
  auto &fixed = file.cas.at("mail");
  fixed.slug_prefix = "ut-mail-e";
  fixed.slug = "ut-mail-e1";
  CHECK(ca::add_signing_ca(file, t.dir, kPass, "mail"));
  // tls generation 1 is untouched.
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "still.ut.ca", {}));
}

TEST_CASE("a profile needs its EKU in the CA certificate") {
  TempPki t;
  // tls issues server only; mail carries email, whose CA certificate also
  // holds clientAuth as the companion EKU.
  t.config.cas.at("tls").profiles = {"server"};
  t.config.cas.at("tls").policies.erase("client");
  cfg::SigningCa mail = t.config.cas.at("tls");
  mail.purpose = "mail";
  mail.cn = "UT Mail E1";
  mail.slug_prefix = "ut-mail-e";
  mail.slug = "ut-mail-e1";
  mail.profiles = {"email"};
  mail.policies.clear();
  t.config.cas.emplace(mail.purpose, mail);
  REQUIRE(ca::init(t.config, t.dir, kPass));

  const Botan::X509_Certificate tls_cert(
      (t.dir / "ca" / "ut-ca-e1.pem").string());
  const Botan::X509_Certificate mail_cert(
      (t.dir / "ca" / "ut-mail-e1.pem").string());
  const Botan::AlternativeName no_names;
  const cfg::SigningCa &tls = t.config.cas.at("tls");
  const profile::Def &server = *profile::find("server");
  const profile::Def &client = *profile::find("client");
  CHECK(ca::detail::precheck_ee(tls_cert, no_names, tls, server));
  CHECK_FALSE(ca::detail::precheck_ee(tls_cert, no_names, tls, client));
  // The check reads the certificate, so the companion counts.
  CHECK(ca::detail::precheck_ee(mail_cert, no_names, mail, client));

  // Issuance refuses with the constraints status once the applied policy
  // routes client to a CA whose certificate predates it.
  store::Database((t.dir / "ca-store.db").string())
      .stmt("UPDATE ca_purpose SET profiles='server,client' "
            "WHERE purpose='tls'")
      ->spin();
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto refused = ca::issue_ee(*eff, t.dir, kPass, "client", "c.ut.ca",
                                    {{ca::San::Type::Dns, "c.ut.ca"}});
  CHECK_FALSE(refused);
  CHECK(refused.refusal == ca::Refusal::Constraints);
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "s.ut.ca", {}));
}

TEST_CASE("a CA carries each EKU of its profiles once") {
  TempPki t;
  // clientAuth is client's own EKU and email's companion.
  auto &tls = t.config.cas.at("tls");
  tls.profiles = {"client", "email"};
  tls.policies.clear();
  REQUIRE(ca::init(t.config, t.dir, kPass));
  const Botan::X509_Certificate cert((t.dir / "ca" / "ut-ca-e1.pem").string());
  CHECK(cert.extended_key_usage() ==
        std::vector<Botan::OID>{Botan::OID("1.3.6.1.5.5.7.3.2"),
                                Botan::OID("1.3.6.1.5.5.7.3.4")});
}

TEST_CASE("ca: every indexed row carries the purpose of its CA") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "p.ut.ca", {}));
  store::Database h((t.dir / "ca-store.db").string());

  auto one = [&](const std::string &sql) {
    auto q = h.stmt(sql);
    REQUIRE(q->step());
    return q->get_str(0);
  };
  // The anchor is its own purpose; the issuing CA and the leaf it signed
  // both carry the issuing CA's, so a leaf is attributable to its issuer
  // without walking the chain.
  CHECK(one("SELECT purpose FROM ca_cert_index WHERE kind='root'") == "root");
  CHECK(one("SELECT purpose FROM ca_cert_index WHERE kind='signing'") == "tls");
  CHECK(one("SELECT purpose FROM cert_index WHERE kind='root'") == "root");
  CHECK(one("SELECT purpose FROM cert_index WHERE kind='signing'") == "tls");
  CHECK(one("SELECT purpose FROM cert_index WHERE cn='p.ut.ca'") == "tls");
  auto blanks = h.stmt("SELECT COUNT(*) FROM cert_index "
                       "WHERE purpose=''");
  REQUIRE(blanks->step());
  CHECK(blanks->get_size_t(0) == 0);
}

TEST_CASE("ca::detail::live_cas selects the generations that publish CRLs") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto db = t.dir / "ca-store.db";
  store::Database h(db.string());

  auto slugs = [&](const char *kind) {
    std::vector<std::string> v;
    for (const auto &g : ca::detail::live_cas(h, kind))
      v.push_back(g.slug);
    return v;
  };
  CHECK(slugs("signing") ==
        std::vector<std::string>{t.config.cas.at("tls").slug});

  // A retiring predecessor keeps publishing: both generations, oldest first.
  h.stmt("UPDATE ca_cert_index SET status='retiring' "
         "WHERE kind='signing' AND gen=1")
      ->spin();
  h.stmt("INSERT INTO ca_cert_index "
         "(kind,purpose,gen,cn,slug,status,key_backend,token_label) "
         "VALUES ('signing','tls',2,'UT CA "
         "E2','ut-ca-e2','active','internal','')")
      ->spin();
  CHECK(slugs("signing") ==
        std::vector<std::string>{t.config.cas.at("tls").slug, "ut-ca-e2"});

  // A revoked generation drops out: its CRL is moot.
  h.stmt("UPDATE ca_cert_index SET status='revoked' "
         "WHERE kind='signing' AND gen=1")
      ->spin();
  CHECK(slugs("signing") == std::vector<std::string>{"ut-ca-e2"});
  // The root is untouched by any of it.
  CHECK(slugs("root") == std::vector<std::string>{t.config.root.slug});
}

namespace {
std::vector<std::string> policies_of(const std::filesystem::path &pem) {
  std::vector<std::string> out;
  for (const auto &oid :
       Botan::X509_Certificate(pem.string()).certificate_policy_oids())
    out.push_back(oid.to_string());
  return out;
}
} // namespace

TEST_CASE("ca::renew_signing_ca rotates the issuer, keeping the predecessor") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "old.ut.ca", {}));

  REQUIRE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", "UT CA E2"));
  const auto gen2 = t.dir / "ca" / "ut-ca-e2.pem";
  CHECK(std::filesystem::exists(gen2));
  CHECK(std::filesystem::exists(t.dir / "ca" / "ut-ca-e2.crt"));
  CHECK(std::filesystem::exists(t.dir / "ca" / "ut-ca-e2.crl"));

  {
    auto h = ca::detail::open_store(t.dir / "ca-store.db");
    const auto active = ca::detail::active_ca(*h, eff->cas.at("tls").purpose);
    CHECK(active.gen == 2);
    CHECK(active.cn == "UT CA E2");
    CHECK(active.slug == "ut-ca-e2");
    // The predecessor stays an issuer of record: still refreshing a CRL.
    CHECK(ca::detail::live_cas(*h, "signing").size() == 2);
  }

  // The successor is a CA under the same root, with a fresh key.
  Botan::X509_Certificate e1((t.dir / "ca" / "ut-ca-e1.pem").string());
  Botan::X509_Certificate e2(gen2.string());
  Botan::X509_Certificate root((t.dir / "ca" / "ut-root-e1.pem").string());
  CHECK(e2.is_CA_cert());
  CHECK(e2.issuer_dn() == root.subject_dn());
  CHECK(e2.subject_public_key_bits() != e1.subject_public_key_bits());
  CHECK(e2.check_signature(*root.subject_public_key()));
  CHECK(policies_of(gen2) == policies_of(t.dir / "ca" / "ut-ca-e1.pem"));

  // New issuance chains to the successor; the old leaf still names E1.
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "new.ut.ca", {}));
  Botan::X509_Certificate fresh(
      (t.dir / "ee" / "server" / "new.ut.ca.crt").string());
  CHECK(fresh.issuer_dn() == e2.subject_dn());
  Botan::X509_Certificate old(
      (t.dir / "ee" / "server" / "old.ut.ca.crt").string());
  CHECK(old.issuer_dn() == e1.subject_dn());

  // Revoking the old leaf must land on E1's CRL, not the active one's.
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "server", "old.ut.ca", "superseded"));
  Botan::X509_CRL e1_crl((t.dir / "ca" / "ut-ca-e1.crl").string());
  Botan::X509_CRL e2_crl((t.dir / "ca" / "ut-ca-e2.crl").string());
  CHECK(e1_crl.get_revoked().size() == 1);
  CHECK(e2_crl.get_revoked().empty());

  // A generation's name is taken, and so is the root's.
  CHECK_FALSE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", "UT CA E2"));
  CHECK_FALSE(
      ca::renew_signing_ca(t.config, t.dir, kPass, "tls", t.config.root.cn));
  CHECK_FALSE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", ""));

  // Generation 3 follows generation 2.
  REQUIRE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", "UT CA E3"));
  auto h = ca::detail::open_store(t.dir / "ca-store.db");
  CHECK(ca::detail::active_ca(*h, eff->cas.at("tls").purpose).slug ==
        "ut-ca-e3");
  CHECK(ca::detail::live_cas(*h, "signing").size() == 3);
}

TEST_CASE("ca::revoke_ca puts a signing generation on the root CRL") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto root_crl = (t.dir / "ca" / "ut-root-e1.crl").string();

  // Nothing may be revoked while it is the only issuer.
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "signing-ca", "cacompromise"));
  CHECK(Botan::X509_CRL(root_crl).get_revoked().empty());

  REQUIRE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", "UT CA E2"));
  // The root is not revocable, and neither is a name nobody carries.
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "root-ca", "cacompromise"));
  CHECK_FALSE(
      ca::revoke_ca(*eff, t.dir, kPass, t.config.root.cn, "cacompromise"));
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "UT CA E9", "cacompromise"));
  // Nor is the successor, now that it is the active issuer.
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "signing-ca", "cacompromise"));
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "UT CA E2", "cacompromise"));
  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "UT CA E1", "nosuchreason"));

  // The retiring predecessor is the legitimate target.
  const Botan::X509_CRL before(root_crl);
  Botan::X509_Certificate e1((t.dir / "ca" / "ut-ca-e1.pem").string());
  REQUIRE(ca::revoke_ca(*eff, t.dir, kPass, "UT CA E1", "cacompromise"));

  const Botan::X509_CRL after(root_crl);
  REQUIRE(after.get_revoked().size() == 1);
  CHECK(after.get_revoked()[0].serial().magnitude() == e1.serial_number());
  CHECK(after.crl_number() > before.crl_number());
  // The entry rides on a CRL that is fresh by construction: no separate
  // root refresh is owed, only publication.
  CHECK(after.this_update().time_since_epoch() >=
        before.this_update().time_since_epoch());
  CHECK(after.next_update().time_since_epoch() -
            after.this_update().time_since_epoch() ==
        static_cast<uint64_t>(app::root_crl_next_update_days) * 24 * 60 * 60);

  CHECK_FALSE(ca::revoke_ca(*eff, t.dir, kPass, "UT CA E1", "cacompromise"));

  // A revoked generation stops publishing a CRL, and the store still
  // answers "initialized" although the config's own anchor is now revoked.
  auto h = ca::detail::open_store(t.dir / "ca-store.db");
  const auto live = ca::detail::live_cas(*h, "signing");
  REQUIRE(live.size() == 1);
  CHECK(live[0].slug == "ut-ca-e2");
  CHECK(ca::is_initialized(t.dir));
  // Issuance is unaffected: the active generation never moved.
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "after.ut.ca", {}));
}

TEST_CASE("ca::issue_ee refuses a dNSName that is not a host name") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  // The CN of a server certificate becomes a dNSName SAN.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "10.0.0.5", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "a..ut.ca", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "ok.ut.ca",
                           {{ca::San::Type::Dns, "-bad.ut.ca"}}));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "ok.ut.ca",
                     {{ca::San::Type::Ip, "10.0.0.5"}}));
}

TEST_CASE("ca: a constrained CA issues only inside its name constraints") {
  TempPki t;
  t.config.cas.at("tls").permitted_dns = {"unit.ca"};
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());

  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "a.unit.ca", {}));
  // Outside the permitted subtree, label boundary included.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "a.other.ca", {}));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "a.other.ca", {}).refusal ==
        ca::Refusal::Constraints);
  // Already issued above: the renewal window is a refusal of its own.
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "a.unit.ca", {}).refusal ==
        ca::Refusal::RenewalWindow);
  // Any other failure is not a policy refusal.
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "10.0.0.5", {}).refusal ==
        ca::Refusal::None);
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "a.badunit.ca", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "b.unit.ca",
                           {{ca::San::Type::Dns, "b.other.ca"}}));
  // Excluded: the CA certificate excludes every iPAddress.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "c.unit.ca",
                           {{ca::San::Type::Ip, "10.0.0.5"}}));
  // Name types the CA does not constrain.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "wl",
                           {{ca::San::Type::Uri, "https://unit.ca/wl"}}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "user",
                           {{ca::San::Type::Email, "user@unit.ca"}}));

  // A refusal leaves nothing behind.
  auto h = ca::detail::open_store(t.dir / "ca-store.db");
  auto q = h->stmt("SELECT COUNT(*) FROM cert_index WHERE kind IN "
                   "('server','client')");
  REQUIRE(q->step());
  CHECK(q->get_size_t(0) == 1);
}

TEST_CASE("ca: a CN is at most 64 characters") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  using T = ca::San::Type;
  auto client = [&](const std::string &cn) {
    return ca::issue_ee(*eff, t.dir, kPass, "client", cn,
                        {{T::Dns, "c.ut.ca"}});
  };
  auto server = [&](const std::string &cn, const std::vector<ca::San> &sans) {
    return ca::issue_ee(*eff, t.dir, kPass, "server", cn, sans);
  };
  auto repeat = [](std::string_view unit, int n) {
    std::string s;
    while (n-- > 0)
      s += unit;
    return s;
  };

  // RFC 5280 ub-common-name.
  CHECK(client(repeat("a", 64)));
  CHECK_FALSE(client(repeat("a", 65)));
  // Characters, not bytes: 64 two-byte characters are 128 bytes.
  CHECK(client(repeat("\xC3\xA4", 64)));
  CHECK_FALSE(client(repeat("\xC3\xA4", 65)));
  // A host name is no exception; a longer one is still issued as a SAN.
  const std::string h64 = repeat("h", 58) + ".ut.ca";
  const std::string h65 = repeat("h", 59) + ".ut.ca";
  CHECK(server(h64, {}));
  CHECK_FALSE(server(h65, {}));
  CHECK(server("short.ut.ca", {{T::Dns, h65}}));

  // A refusal signs nothing.
  store::Database db((t.dir / "ca-store.db").string());
  auto q = db.stmt("SELECT COUNT(*) FROM cert_index WHERE kind IN "
                   "('server','client')");
  REQUIRE(q->step());
  CHECK(q->get_size_t(0) == 4);

  // The CN of a CA generation is bounded the same way.
  CHECK_FALSE(
      ca::renew_signing_ca(t.config, t.dir, kPass, "tls", repeat("n", 65)));
  CHECK(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", repeat("n", 64)));
}

TEST_CASE("ca: an artifact pair per profile and comparison key") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  namespace fs = std::filesystem;
  const fs::path ee = t.dir / "ee";
  auto slurp = [](const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  auto client = [&](const std::string &cn) {
    return ca::issue_ee(*eff, t.dir, kPass, "client", cn,
                        {{ca::San::Type::Dns, "c.ut.ca"}});
  };

  // The same CN under two profiles: a key each.
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "foo.ut.ca", {}));
  const std::string server_key = slurp(ee / "server" / "foo.ut.ca.key");
  REQUIRE_FALSE(server_key.empty());
  REQUIRE(client("foo.ut.ca"));
  CHECK(slurp(ee / "server" / "foo.ut.ca.key") == server_key);
  CHECK(fs::exists(ee / "client" / "foo.ut.ca.key"));
  CHECK_FALSE(fs::exists(ee / "foo.ut.ca.key"));
  CHECK(fs::status(ee / "client").permissions() == fs::perms::owner_all);

  // Two names that used to share one file.
  REQUIRE(client("a b"));
  REQUIRE(client("a-b"));
  REQUIRE(fs::exists(ee / "client" / "a%20b.key"));
  CHECK(slurp(ee / "client" / "a%20b.key") != slurp(ee / "client" / "a-b.key"));

  // A successor takes its predecessor's place.
  const std::string first = slurp(ee / "client" / "a-b.key");
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "client", "a-b", "superseded"));
  REQUIRE(client("a-b"));
  CHECK(slurp(ee / "client" / "a-b.key") != first);

  // A name too long for a file is cut, and stays the name of its subject.
  std::string wide;
  for (int i = 0; i < 64; ++i)
    wide += "\xC3\xA4";
  const std::string stem = util::artifact_stem(util::cn_key(wide));
  REQUIRE(stem.contains('~'));
  REQUIRE(client(wide));
  CHECK(fs::exists(ee / "client" / (stem + ".key")));
  CHECK(fs::exists(ee / "client" / (stem + ".crt")));

  // Nothing is signed for a pair that could not be delivered.
  auto issued = [&] {
    store::Database db((t.dir / "ca-store.db").string());
    auto q = db.stmt("SELECT COUNT(*) FROM cert_index WHERE kind='server'");
    REQUIRE(q->step());
    return q->get_size_t(0);
  };
  const auto before = issued();
  fs::remove_all(ee / "server");
  std::ofstream(ee / "server") << "not a directory";
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "blocked.ut.ca", {}));
  CHECK(issued() == before);
}

TEST_CASE("ca: a server CN is a DNS name, issued and matched in lowercase") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  auto server = [&](const std::string &cn) {
    return ca::issue_ee(*eff, t.dir, kPass, "server", cn, {});
  };
  store::Database db((t.dir / "ca-store.db").string());
  auto indexed = [&](const std::string &kind) {
    auto q = db.stmt("SELECT cn FROM cert_index WHERE kind=?1 AND "
                     "status='active' ORDER BY cn");
    q->bind(1, kind);
    std::vector<std::string> cns;
    while (q->step())
      cns.push_back(q->get_str(0));
    return cns;
  };
  using V = std::vector<std::string>;

  // The subject CN is the dNSName Botan put in the SAN, letter for letter.
  REQUIRE(server("Up.UT.ca"));
  const Botan::X509_Certificate leaf(
      (t.dir / "ee" / "server" / "up.ut.ca.crt").string());
  CHECK(leaf.subject_dn().get_attribute("X520.CommonName") == V{"up.ut.ca"});
  CHECK(leaf.subject_alt_name().dns_names().begin()->to_string() == "up.ut.ca");
  CHECK(indexed("server") == V{"up.ut.ca"});

  // Another spelling is the same name: one active certificate, one key.
  CHECK(server("up.ut.ca").refusal == ca::Refusal::RenewalWindow);
  CHECK(server("UP.UT.CA").refusal == ca::Refusal::RenewalWindow);
  CHECK(indexed("server") == V{"up.ut.ca"});
  CHECK(ca::revoke(*eff, t.dir, kPass, "server", "UP.ut.ca", "superseded"));
  CHECK(indexed("server").empty());

  // A free-form CN keeps its case.
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "client", "Bob",
                       {{ca::San::Type::Dns, "b.ut.ca"}}));
  CHECK(indexed("client") == V{"Bob"});
}

TEST_CASE("ca: one active certificate per comparison key") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  auto client = [&](const std::string &cn) {
    return ca::issue_ee(*eff, t.dir, kPass, "client", cn,
                        {{ca::San::Type::Dns, "c.ut.ca"}});
  };
  store::Database db((t.dir / "ca-store.db").string());
  auto active = [&] {
    auto q = db.stmt("SELECT cn FROM cert_index WHERE kind='client' AND "
                     "status='active' ORDER BY cn");
    std::vector<std::string> cns;
    while (q->step())
      cns.push_back(q->get_str(0));
    return cns;
  };
  using V = std::vector<std::string>;

  // RFC 5280 7.1 compares names without case or insignificant spaces: by
  // that rule these are one subject, which has its active certificate.
  REQUIRE(client("Bob Smith"));
  for (const std::string same :
       {"bob smith", "BOB SMITH", "Bob  Smith", " Bob Smith "}) {
    CAPTURE(same);
    CHECK(client(same).refusal == ca::Refusal::RenewalWindow);
  }
  // The certificate and the index keep the CN as it was requested.
  CHECK(active() == V{"Bob Smith"});
  const Botan::X509_Certificate leaf(
      (t.dir / "ee" / "client" / "bob%20smith.crt").string());
  CHECK(leaf.subject_dn().get_attribute("X520.CommonName") == V{"Bob Smith"});
  // Another name is another subject.
  CHECK(client("Bob-Smith"));
  CHECK(client("BobSmith"));
  // Any spelling finds it.
  CHECK(ca::revoke(*eff, t.dir, kPass, "client", "bob  SMITH", "superseded"));
  CHECK(active() == V{"Bob-Smith", "BobSmith"});
}

TEST_CASE("ca: a CA constrained on URI names issues only for its hosts") {
  TempPki t;
  std::optional<cfg::Config> eff;
  auto start = [&](const std::string &subtree) {
    t.config.cas.at("tls").permitted_uri = {subtree};
    REQUIRE(ca::init(t.config, t.dir, kPass));
    eff = ca::load_config(t.dir);
    REQUIRE(eff.has_value());
  };
  auto issue = [&](const std::string &profile, const std::string &cn,
                   ca::San san) {
    return ca::issue_ee(*eff, t.dir, kPass, profile, cn, {std::move(san)});
  };
  using T = ca::San::Type;

  SUBCASE("a bare entry is that host alone") {
    start("unit.ca");
    CHECK(issue("client", "wl", {T::Uri, "https://unit.ca/wl"}));
    for (const std::string outside :
         {"https://other.ca/wl", "https://sub.unit.ca/wl",
          "https://badunit.ca/wl", "https://unit/wl"}) {
      CAPTURE(outside);
      CHECK(issue("client", "out", {T::Uri, outside}).refusal ==
            ca::Refusal::Constraints);
    }
    // Name types the CA does not constrain, and the excluded IPs.
    CHECK_FALSE(issue("client", "dn", {T::Dns, "a.unit.ca"}));
    CHECK_FALSE(issue("client", "em", {T::Email, "user@unit.ca"}));
    CHECK_FALSE(issue("client", "ip", {T::Ip, "10.0.0.5"}));
    CHECK_FALSE(issue("server", "a.unit.ca", {T::Uri, "https://unit.ca/a"}));
  }
  SUBCASE("a leading full stop is the hosts below it") {
    start(".unit.ca");
    CHECK(issue("client", "wl", {T::Uri, "https://sub.unit.ca/wl"}));
    CHECK(issue("client", "out", {T::Uri, "https://unit.ca/wl"}).refusal ==
          ca::Refusal::Constraints);
  }
}

TEST_CASE("ca: the svid profile issues X509-SVIDs for the CA's trust domain") {
  TempPki t;
  cfg::SigningCa spiffe = t.config.cas.at("tls");
  spiffe.purpose = "spiffe";
  spiffe.profiles = {"svid"};
  spiffe.cn = "UT SVID E1";
  spiffe.slug_prefix = "ut-svid-e";
  spiffe.slug = "ut-svid-e1";
  spiffe.policies.clear();
  spiffe.permitted_uri = {"unit.ca"};
  spiffe.ee.valid_days = 30;
  t.config.cas.emplace(spiffe.purpose, std::move(spiffe));
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  using T = ca::San::Type;
  auto svid = [&](const std::string &cn, const std::vector<ca::San> &sans) {
    return ca::issue_ee(*eff, t.dir, kPass, "svid", cn, sans);
  };

  REQUIRE(svid("web", {{T::Uri, "spiffe://unit.ca/ns/prod/sa/web"}}));
  const Botan::X509_Certificate leaf(
      (t.dir / "ee" / "svid" / "web.crt").string());
  // X509-SVID 4.4: both purposes when the extension is present.
  CHECK(leaf.extended_key_usage() ==
        std::vector<Botan::OID>{Botan::OID("1.3.6.1.5.5.7.3.1"),
                                Botan::OID("1.3.6.1.5.5.7.3.2")});
  // 4.3: keyUsage critical, digitalSignature and nothing a CA would hold.
  CHECK(leaf.constraints() ==
        Botan::Key_Constraints(Botan::Key_Constraints::DigitalSignature));
  CHECK(leaf.is_critical("X509v3.KeyUsage"));
  CHECK_FALSE(leaf.is_CA_cert());
  // 2: the SPIFFE ID is the only name.
  const auto &san = leaf.subject_alt_name();
  CHECK(san.count() == 1);
  REQUIRE(san.uri_names().size() == 1);
  CHECK(san.uri_names().begin()->original_input() ==
        "spiffe://unit.ca/ns/prod/sa/web");

  // Not an SVID: no SPIFFE ID, two of them, another scheme, a trust domain
  // ID (X509-SVID 3.1), a trust domain that is not a DNS name.
  CHECK_FALSE(svid("none", {}));
  CHECK_FALSE(svid("dns", {{T::Dns, "a.unit.ca"}}));
  CHECK_FALSE(svid(
      "two", {{T::Uri, "spiffe://unit.ca/a"}, {T::Uri, "spiffe://unit.ca/b"}}));
  CHECK_FALSE(svid("https", {{T::Uri, "https://unit.ca/x"}}));
  CHECK_FALSE(svid("td", {{T::Uri, "spiffe://unit.ca"}}));
  CHECK_FALSE(svid("us", {{T::Uri, "spiffe://un_it.ca/wl"}}));
  // The SPIFFE-ID grammar: lowercase scheme and trust domain, no trailing /.
  CHECK_FALSE(svid("scheme", {{T::Uri, "SPIFFE://unit.ca/wl"}}));
  CHECK_FALSE(svid("upper", {{T::Uri, "spiffe://UNIT.ca/wl"}}));
  CHECK_FALSE(svid("slash", {{T::Uri, "spiffe://unit.ca/wl/"}}));
  CHECK(svid("td", {{T::Uri, "spiffe://unit.ca"}}).refusal ==
        ca::Refusal::None);

  // Outside what the CA certificate allows.
  CHECK(svid("far", {{T::Uri, "spiffe://other.ca/wl"}}).refusal ==
        ca::Refusal::Constraints);
  CHECK(svid("mix", {{T::Uri, "spiffe://unit.ca/mix"}, {T::Dns, "m.unit.ca"}})
            .refusal == ca::Refusal::Constraints);
}

TEST_CASE("svid needs a URI subtree in the CA certificate") {
  TempPki t; // tls issues server and client: its certificate has both EKUs
  REQUIRE(ca::init(t.config, t.dir, kPass));
  const Botan::X509_Certificate tls_cert(
      (t.dir / "ca" / "ut-ca-e1.pem").string());
  cfg::Config file = t.config;
  auto &tls = file.cas.at("tls");
  tls.profiles.push_back("svid");
  tls.permitted_uri = {"unit.ca"};
  using V = std::vector<std::string>;

  // All that stands between this CA and SVIDs for any trust domain.
  CHECK(ca::detail::not_covered(tls_cert, tls, *profile::find("svid")) ==
        V{"carries no URI name constraint for the svid profile"});
  ca::ConfigDiff d;
  CHECK_FALSE(ca::config_apply(file, t.dir, d));
  CHECK(d.blocked == V{"[ca.tls] the active CA certificate carries no URI "
                       "name constraint for the svid profile"});

  // Issuance reads the certificate, whatever the applied policy says.
  store::Database((t.dir / "ca-store.db").string())
      .stmt("UPDATE ca_purpose SET profiles='server,client,svid' "
            "WHERE purpose='tls'")
      ->spin();
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const std::vector<ca::San> id{{ca::San::Type::Uri, "spiffe://unit.ca/wl"}};
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "svid", "wl", id).refusal ==
        ca::Refusal::Constraints);

  // The next generation carries the subtree.
  REQUIRE(ca::renew_signing_ca(file, t.dir, kPass, "tls", "UT CA E2"));
  CHECK(ca::config_diff(file, *eff, t.dir).blocked.empty());
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "svid", "wl", id));
}

TEST_CASE("ca::detail::release_ee refuses what its chain does not validate") {
  TempPki t;
  t.config.cas.at("tls").permitted_dns = {"unit.ca"};
  t.config.cas.at("tls").permitted_uri = {"unit.ca"};
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto root = ca::detail::load_ca_cert(t.dir, "ut-root-e1");
  const auto sign = ca::detail::load_ca_cert(t.dir, "ut-ca-e1");
  REQUIRE(root.has_value());
  REQUIRE(sign.has_value());

  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "ok.unit.ca", {}));
  const Botan::X509_Certificate ok(
      (t.dir / "ee" / "server" / "ok.unit.ca.crt").string());
  CHECK(ca::detail::release_ee(ok, *sign, *root));

  // Leaves signed here directly, past the pre-sign check: the safety net
  // has to hold on its own.
  Botan::AutoSeeded_RNG rng;
  auto leaf = [&](const Botan::Private_Key &issuer_key,
                  const Botan::AlternativeName &san) {
    const Botan::ECDSA_PrivateKey key(rng,
                                      Botan::EC_Group::from_name("secp256r1"));
    auto signer =
        Botan::X509_Object::choose_sig_format(issuer_key, rng, "SHA-256", "");
    Botan::Extensions ext;
    ext.add_new(
        std::make_unique<Botan::Cert_Extension::Basic_Constraints>(false),
        true);
    ext.add_new(
        std::make_unique<Botan::Cert_Extension::Subject_Alternative_Name>(san));
    const auto now = std::chrono::system_clock::now();
    return Botan::X509_CA::make_cert(
        *signer, rng, signer->algorithm_identifier(),
        Botan::X509::BER_encode(key), Botan::X509_Time(now),
        Botan::X509_Time(now + std::chrono::hours(1)), sign->subject_dn(),
        ca::detail::subject_dn(t.config.pki, "leaf.unit.ca", true), ext);
  };
  auto db = ca::detail::open_store(t.dir / "ca-store.db");
  Botan::Certificate_Store_In_SQL store(db, kPass, rng);
  const auto sign_key = store.find_key(*sign);
  REQUIRE(sign_key);

  Botan::AlternativeName inside;
  inside.add_dns("leaf.unit.ca");
  CHECK(ca::detail::release_ee(leaf(*sign_key, inside), *sign, *root));

  // An IP SAN under the CA's own key: stopped by the excluded subtrees.
  Botan::AlternativeName ip;
  ip.add_ipv4_address(Botan::IPv4Address(0x0A000005));
  CHECK_FALSE(ca::detail::release_ee(leaf(*sign_key, ip), *sign, *root));

  Botan::AlternativeName outside;
  outside.add_dns("leaf.other.ca");
  CHECK_FALSE(ca::detail::release_ee(leaf(*sign_key, outside), *sign, *root));

  // URI names: the host has to be inside a URI subtree.
  Botan::AlternativeName uri_inside;
  uri_inside.add_uri("spiffe://unit.ca/wl");
  CHECK(ca::detail::release_ee(leaf(*sign_key, uri_inside), *sign, *root));
  Botan::AlternativeName uri_outside;
  uri_outside.add_uri("spiffe://other.ca/wl");
  CHECK_FALSE(
      ca::detail::release_ee(leaf(*sign_key, uri_outside), *sign, *root));

  // A signature from a key outside the chain.
  const Botan::ECDSA_PrivateKey stranger(
      rng, Botan::EC_Group::from_name("secp256r1"));
  CHECK_FALSE(ca::detail::release_ee(leaf(stranger, inside), *sign, *root));
}

TEST_CASE("ca: a policy OID the CA certificate lacks is refused") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());

  auto wider = *eff;
  wider.cas.at("tls").policies["server"].push_back("1.3.6.1.4.1.32473.1.9");
  CHECK_FALSE(ca::issue_ee(wider, t.dir, kPass, "server", "p.ut.ca", {}));
  CHECK(ca::issue_ee(wider, t.dir, kPass, "server", "p.ut.ca", {}).refusal ==
        ca::Refusal::Constraints);
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "p.ut.ca", {}));
}

TEST_CASE("ca::revoke_ca touches only the victim's own lineage") {
  TempPki t;
  // A second issuing CA: generation numbers repeat across purposes, so a
  // revocation keyed on the generation alone would reach both.
  t.config.cas.at("tls").profiles = {"server"};
  t.config.cas.at("tls").policies.erase("client");
  cfg::SigningCa cli = t.config.cas.at("tls");
  cli.purpose = "cli";
  cli.profiles = {"client"};
  cli.cn = "UT CLI E1";
  cli.slug_prefix = "ut-cli-e";
  cli.slug = "ut-cli-e1";
  cli.policies = {{"client", {"1.3.6.1.4.1.32473.1.2"}}};
  t.config.cas.emplace(cli.purpose, std::move(cli));
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());

  // Rotate cli, then revoke its generation 1; tls generation 1 stays the
  // active server issuer.
  REQUIRE(ca::renew_signing_ca(t.config, t.dir, kPass, "cli", "UT CLI E2"));
  REQUIRE(ca::revoke_ca(*eff, t.dir, kPass, "UT CLI E1", "cacompromise"));

  {
    auto h = ca::detail::open_store(t.dir / "ca-store.db");
    auto st = h->stmt("SELECT status FROM ca_cert_index "
                      "WHERE purpose='tls' AND gen=1");
    REQUIRE(st->step());
    CHECK(st->get_str(0) == "active");
    std::vector<std::string> live;
    for (const auto &g : ca::detail::live_cas(*h, "signing"))
      live.push_back(g.slug);
    CHECK(live == std::vector<std::string>{"ut-cli-e2", "ut-ca-e1"});
  }

  // tls's CRL keeps being re-signed; before the fix the refresh skipped it
  // and it went stale at its nextUpdate.
  const auto tls_crl = (t.dir / "ca" / "ut-ca-e1.crl").string();
  const auto before = Botan::X509_CRL(tls_crl).crl_number();
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Signing));
  CHECK(Botan::X509_CRL(tls_crl).crl_number() > before);
}

TEST_CASE("ca::is_initialized: the ceremony recorded its generations") {
  TempPki t;
  CHECK_FALSE(ca::is_initialized(t.dir)); // absent store
  REQUIRE(ca::init(t.config, t.dir, kPass));
  CHECK(ca::is_initialized(t.dir));

  const auto db = t.dir / "ca-store.db";
  {
    // A ceremony that never recorded an issuing CA did not finish. The
    // config tables have no say: the generations are the record.
    store::Database h(db.string());
    h.stmt("UPDATE ca_config SET value='Other CN' WHERE key='root.cn'")->spin();
    CHECK(ca::is_initialized(t.dir));
    h.stmt("DELETE FROM ca_cert_index WHERE kind='signing'")->spin();
  }
  CHECK_FALSE(ca::is_initialized(t.dir));

  {
    std::ofstream wipe(db, std::ios::trunc);
  } // `:> ca-store.db`
  CHECK_FALSE(ca::is_initialized(t.dir));
  std::ofstream(db) << "garbage, not a SQLite file";
  CHECK_FALSE(ca::is_initialized(t.dir));
}

TEST_CASE("ca::init wants an absent or empty store_dir") {
  TempPki t;

  std::filesystem::create_directories(t.dir); // pre-existing but empty: fine
  REQUIRE(ca::init(t.config, t.dir, kPass));
  CHECK(ca::is_initialized(t.dir));
  CHECK_FALSE(ca::init(t.config, t.dir, kPass)); // healthy store: rejected

  {
    std::ofstream wipe(t.dir / "ca-store.db", std::ios::trunc);
  } // dead store
  CHECK_FALSE(ca::init(t.config, t.dir, kPass)); // refused, not repaired
  CHECK(std::filesystem::exists(t.dir / "ca-store.db")); // left untouched

  // Moving the remains away is the user's call; init then starts clean.
  const auto aside = std::filesystem::temp_directory_path() / "yca_ca_ut.dead";
  std::filesystem::remove_all(aside);
  std::filesystem::rename(t.dir, aside);
  REQUIRE(ca::init(t.config, t.dir, kPass));
  CHECK(ca::is_initialized(t.dir));
  CHECK(std::filesystem::exists(aside / "ca-store.db")); // post-mortem intact
  std::filesystem::remove_all(aside);
}

TEST_CASE("ca: CertificatePolicies follow [ca.<purpose>] policies") {
  {
    // The CA carries the union over its profiles, the leaf its own list.
    TempPki t;
    REQUIRE(ca::init(t.config, t.dir, kPass));
    CHECK(policies_of(t.dir / "ca" / "ut-ca-e1.pem") ==
          std::vector<std::string>{"1.3.6.1.4.1.32473.1.1",
                                   "1.3.6.1.4.1.32473.1.2"});
    auto eff = ca::load_config(t.dir);
    REQUIRE(eff.has_value());
    CHECK(eff->cas.at("tls").policies == t.config.cas.at("tls").policies);
    REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "pol.ut.ca", {}));
    CHECK(policies_of(t.dir / "ee" / "server" / "pol.ut.ca.crt") ==
          std::vector<std::string>{"1.3.6.1.4.1.32473.1.1"});
    // The root is the trust anchor: no policies of its own.
    CHECK(policies_of(t.dir / "ca" / "ut-root-e1.pem").empty());
  }
  {
    // Several OIDs on one profile, none on the other.
    TempPki t;
    t.config.cas.at("tls").policies = {
        {"server", {"1.2.3.4", "2.23.140.1.2.1"}}, {"client", {}}};
    REQUIRE(ca::init(t.config, t.dir, kPass));
    CHECK(policies_of(t.dir / "ca" / "ut-ca-e1.pem") ==
          std::vector<std::string>{"1.2.3.4", "2.23.140.1.2.1"});
    auto eff = ca::load_config(t.dir);
    REQUIRE(eff.has_value());
    CHECK(eff->cas.at("tls").policies == t.config.cas.at("tls").policies);
    REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "two.ut.ca", {}));
    CHECK(policies_of(t.dir / "ee" / "server" / "two.ut.ca.crt") ==
          std::vector<std::string>{"1.2.3.4", "2.23.140.1.2.1"});
  }
  {
    // None declared: no extension anywhere.
    TempPki t;
    t.config.cas.at("tls").policies.clear();
    REQUIRE(ca::init(t.config, t.dir, kPass));
    CHECK(policies_of(t.dir / "ca" / "ut-ca-e1.pem").empty());
    auto eff = ca::load_config(t.dir);
    REQUIRE(eff.has_value());
    REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "none.ut.ca", {}));
    CHECK(policies_of(t.dir / "ee" / "server" / "none.ut.ca.crt").empty());
  }
}

TEST_CASE("ca: revocation is CRL-only - no OCSP pointers anywhere") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());

  // AIA carries only caIssuers; the status channel is the CDP (root CRL
  // for the signing CA, signing CRL for leaves).
  Botan::X509_Certificate sign((t.dir / "ca" / "ut-ca-e1.pem").string());
  CHECK(sign.ocsp_responder_uris().empty());
  CHECK(sign.ca_issuer_uris().size() == 1);
  CHECK_FALSE(sign.crl_distribution_point_uris().empty());

  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "aia.ut.ca", {}));
  Botan::X509_Certificate ee(
      (t.dir / "ee" / "server" / "aia.ut.ca.crt").string());
  CHECK(ee.ocsp_responder_uris().empty());
  CHECK(ee.ca_issuer_uris().size() == 1);
  CHECK_FALSE(ee.crl_distribution_point_uris().empty());
}

TEST_CASE("ca: init + issuance + revocation rules") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  CHECK(std::filesystem::exists(t.dir / "ca-store.db")); // fixed store name
  CHECK_FALSE(ca::init(t.config, t.dir, kPass));         // re-init rejected

  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  // The store returns the policy it applies, and only that.
  CHECK(eff->cas.at("tls").ee.valid_days == 90);
  CHECK(eff->cas.at("tls").profiles == t.config.cas.at("tls").profiles);
  CHECK(eff->cas.at("tls").policies == t.config.cas.at("tls").policies);
  CHECK(eff->pki.repository_host == "pki.unit.ca");
  CHECK(eff->cas.at("tls").cn.empty());
  CHECK(eff->root.cn.empty());

  // Server: issue; duplicate active rejected; same CN other profile fine.
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "s.ut.ca", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "s.ut.ca", {}));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "client", "s.ut.ca",
                     {{ca::San::Type::Dns, "s.ut.ca"}}));

  // Client requires a SAN; a malformed IPv4 SAN is rejected.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "c.ut.ca", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "ip.ut.ca",
                           {{ca::San::Type::Ip, "999.1.1.1"}}));

  // Signing requires the right passphrase.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, "wrong", "server", "w.ut.ca", {}));

  // Revoke: unknown reason rejected; reason names are case-insensitive;
  // nothing left active afterwards; re-issue is then allowed.
  CHECK_FALSE(ca::revoke(*eff, t.dir, kPass, "server", "s.ut.ca", "bogus"));
  CHECK(ca::revoke(*eff, t.dir, kPass, "server", "s.ut.ca", "KeyCompromise"));
  CHECK_FALSE(
      ca::revoke(*eff, t.dir, kPass, "server", "s.ut.ca", "superseded"));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "s.ut.ca", {}));

  // ASCII rules at issuance: server CN feeds a dNSName SAN (IA5), so it must
  // be a hostname; dns/email SANs likewise. A client CN is DN-only: UTF-8 ok.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "srv★.ut.ca", {}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "u.ut.ca",
                           {{ca::San::Type::Dns, "株.ca"}}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "Ivan",
                           {{ca::San::Type::Email, "иван@ut.ca"}}));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "client", "Иван Петров",
                     {{ca::San::Type::Email, "ivan@ut.ca"}}));

  // The CN names the artifacts under ee/ and is logged: no '/', no control
  // characters. The CA's published certificate is what the first would hit.
  const auto ca_crt = t.dir / "ca" / "ut-ca-e1.crt";
  const auto ca_crt_size = std::filesystem::file_size(ca_crt);
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "../ca/ut-ca-e1",
                           {{ca::San::Type::Dns, "p.ut.ca"}}));
  CHECK(std::filesystem::file_size(ca_crt) == ca_crt_size);
  CHECK_FALSE(std::filesystem::exists(t.dir / "ca" / "ut-ca-e1.key"));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "bob\nforged",
                           {{ca::San::Type::Dns, "p.ut.ca"}}));

  // uri SANs: both profiles, and a lone uri satisfies the client rule.
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "client", "workload",
                     {{ca::San::Type::Uri, "https://ut.ca/app"}}));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "svc.ut.ca",
                     {{ca::San::Type::Uri, "https://ut.ca/svc"}}));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "bad-uri",
                           {{ca::San::Type::Uri, "not-absolute"}}));
  // At most one URI SAN.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "two-uris",
                           {{ca::San::Type::Uri, "https://ut.ca/a"},
                            {ca::San::Type::Uri, "https://ut.ca/b"}}));
  // A SPIFFE ID is issued by svid alone, whatever the case of the scheme:
  // a validator may read "SPIFFE:" as one (RFC 3986 3.1).
  for (const std::string id : {"spiffe://ut.ca/ns/prod/sa/web",
                               "SPIFFE://ut.ca/wl", "Spiffe://UT.ca/wl"}) {
    CAPTURE(id);
    CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "sid",
                             {{ca::San::Type::Uri, id}}));
    CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "sid.ut.ca",
                             {{ca::San::Type::Uri, id}}));
  }
  // A name Botan cannot encode is a request error, not an exception.
  using T = ca::San::Type;
  for (const ca::San &bad :
       {ca::San{T::Uri, "https://ut_x.ca/app"},
        ca::San{T::Uri, "https://ut.ca/a|b"}, ca::San{T::Email, "nodomain"}}) {
    CAPTURE(bad.value);
    CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "client", "bad-san", {bad}));
  }

  // --valid override: [5m, the EE valid_days] - the policy is the ceiling,
  // shorter is always allowed (here: 90).
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "short.ut.ca", {},
                     std::chrono::hours(1)));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "min.ut.ca", {},
                     std::chrono::minutes(5)));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "month.ut.ca", {},
                     std::chrono::days(30)));
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "cap.ut.ca", {},
                     std::chrono::days(90))); // exactly the ceiling
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "fast.ut.ca", {},
                           std::chrono::minutes(4)));
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "over.ut.ca", {},
                           std::chrono::days(91)));
}

TEST_CASE("ca::config_diff: nothing differs right after init") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  const auto d = ca::config_diff(t.config, *eff, t.dir);
  CHECK(d.pending.empty());
  CHECK(d.mismatched.empty());
  CHECK(d.next_gen.empty());
  CHECK(d.not_created.empty());
  CHECK_FALSE(d.differs());
}

TEST_CASE("ca::config_diff sorts a changed file into its four classes") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  using V = std::vector<std::string>;

  SUBCASE("issuance policy is pending, and nothing was applied") {
    cfg::Config file = t.config;
    file.pki.org_name = "Other";
    file.cas.at("tls").ee.valid_days = 45;
    file.cas.at("tls").ee.simple_dn = true;
    const auto d = ca::config_diff(file, *eff, t.dir);
    CHECK(d.pending == V{"[pki] org_name: Example -> Other",
                         "[ca.tls.ee] valid_days: 90 -> 45",
                         "[ca.tls.ee] simple_dn: false -> true"});
    CHECK(d.differs());
    CHECK(ca::load_config(t.dir)->cas.at("tls").ee.valid_days == 90);
  }
  SUBCASE("a longer lifetime is marked") {
    cfg::Config file = t.config;
    file.cas.at("tls").ee.valid_days = 120;
    CHECK(ca::config_diff(file, *eff, t.dir).pending ==
          V{"[ca.tls.ee] valid_days: 90 -> 120 (widens)"});
  }
  SUBCASE("a CSR key list that grows is marked, one that shrinks is not") {
    cfg::Config file = t.config;
    file.cas.at("tls").ee.csr_key_algorithms = {"ecdsa-p256", "ecdsa-p384"};
    CHECK(ca::config_diff(file, *eff, t.dir).pending ==
          V{"[ca.tls.ee] csr_key_algorithms: ecdsa-p256 -> "
            "ecdsa-p256,ecdsa-p384 (widens)"});
    ca::ConfigDiff d;
    REQUIRE(ca::config_apply(file, t.dir, d));
    const auto wide = ca::load_config(t.dir);
    CHECK(wide->cas.at("tls").ee.csr_key_algorithms ==
          V{"ecdsa-p256", "ecdsa-p384"});
    CHECK(ca::config_diff(t.config, *wide, t.dir).pending ==
          V{"[ca.tls.ee] csr_key_algorithms: ecdsa-p256,ecdsa-p384 -> "
            "ecdsa-p256"});
  }
  SUBCASE("fields no ceremony reads must repeat the facts") {
    cfg::Config file = t.config;
    file.root.cn = "Other Root";
    file.root.valid_days = 1;
    file.cas.at("tls").cn = "Other CA";
    const auto d = ca::config_diff(file, *eff, t.dir);
    CHECK(d.mismatched ==
          V{"[root] cn: Other Root in yca.toml, UT Root E1 in the root "
            "certificate",
            "[root] valid_days: 1 in yca.toml, 3650 in the root certificate",
            "[ca.tls] cn: Other CA in yca.toml, UT CA E1 in generation 1"});
    CHECK(d.differs());
  }
  SUBCASE("the CN is compared with generation 1, not the active one") {
    REQUIRE(ca::renew_signing_ca(t.config, t.dir, kPass, "tls", "UT CA E2"));
    CHECK_FALSE(ca::config_diff(t.config, *eff, t.dir).differs());
  }
  SUBCASE("the next generation's parameters are information only") {
    cfg::Config file = t.config;
    auto &tls = file.cas.at("tls");
    tls.key_algorithm = "ecdsa-p384";
    tls.valid_days = 1000;
    tls.slug_prefix = "ut-next-e";
    tls.permitted_dns = {"ut.ca"};
    tls.permitted_uri = {"ut.ca", ".ut.ca"};
    const auto d = ca::config_diff(file, *eff, t.dir);
    CHECK(d.next_gen == V{"[ca.tls] key_algorithm: ecdsa-p256 -> ecdsa-p384",
                          "[ca.tls] valid_days: 3000 -> 1000",
                          "[ca.tls] slug_prefix: ut-ca-e -> ut-next-e",
                          "[ca.tls] permitted_dns: none -> ut.ca",
                          "[ca.tls] permitted_uri: none -> .ut.ca,ut.ca"});
    CHECK_FALSE(d.differs());
    // Once that generation exists, the file describes it.
    REQUIRE(ca::renew_signing_ca(file, t.dir, kPass, "tls", "UT CA E2"));
    CHECK(ca::config_diff(file, *eff, t.dir).next_gen.empty());
  }
  SUBCASE("sections: declared but not created, and removed while live") {
    cfg::Config file = t.config;
    cfg::SigningCa added = file.cas.at("tls");
    added.purpose = "mail";
    file.cas.erase("tls");
    file.cas.emplace("mail", std::move(added));
    const auto d = ca::config_diff(file, *eff, t.dir);
    CHECK(d.not_created == V{"[ca.mail]"});
    CHECK(d.mismatched ==
          V{"[ca.tls]: not in yca.toml, but ut-ca-e1 is not expired"});
  }
}

TEST_CASE("ca::config_apply moves the file's policy into the store") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  cfg::Config file = t.config;
  file.pki.repository_host = "pki2.unit.ca";
  file.cas.at("tls").ee.valid_days = 120;
  file.cas.at("tls").ee.simple_dn = true;

  ca::ConfigDiff d;
  REQUIRE(ca::config_apply(file, t.dir, d));
  CHECK(d.pending.size() == 3);
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  CHECK(eff->pki.repository_host == "pki2.unit.ca");
  CHECK(eff->cas.at("tls").ee.valid_days == 120);
  CHECK(eff->cas.at("tls").ee.simple_dn);
  CHECK_FALSE(ca::config_diff(file, *eff, t.dir).differs());

  // Issuance runs on it at once.
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "ap.ut.ca", {}));
  const Botan::X509_Certificate leaf(
      (t.dir / "ee" / "server" / "ap.ut.ca.crt").string());
  CHECK(leaf.not_after().time_since_epoch() -
            leaf.not_before().time_since_epoch() ==
        120ULL * 24 * 60 * 60);
  CHECK(leaf.subject_dn().get_attribute("X520.Organization").empty());

  // One history row per change, the widening marked there too.
  store::Database h((t.dir / "ca-store.db").string());
  CHECK(h.row_count("config_history") == 3);
  auto q = h.stmt("SELECT old,new FROM config_history WHERE "
                  "section='ca.tls.ee' AND key='valid_days'");
  REQUIRE(q->step());
  CHECK(q->get_str(0) == "90");
  CHECK(q->get_str(1) == "120 (widens)");

  // Applying again finds nothing to do.
  REQUIRE(ca::config_apply(file, t.dir, d));
  CHECK(d.pending.empty());
  CHECK(h.row_count("config_history") == 3);
}

TEST_CASE("ca::config_apply applies everything or nothing") {
  TempPki t;
  // Two issuing CAs, so that one can leave the file.
  t.config.cas.at("tls").profiles = {"server"};
  t.config.cas.at("tls").policies.erase("client");
  cfg::SigningCa cli = t.config.cas.at("tls");
  cli.purpose = "cli";
  cli.profiles = {"client"};
  cli.cn = "UT CLI E1";
  cli.slug_prefix = "ut-cli-e";
  cli.slug = "ut-cli-e1";
  cli.policies.clear();
  t.config.cas.emplace(cli.purpose, std::move(cli));
  REQUIRE(ca::init(t.config, t.dir, kPass));
  const auto db = (t.dir / "ca-store.db").string();
  auto untouched = [&] {
    return ca::load_config(t.dir)->cas.at("tls").ee.valid_days == 90 &&
           store::Database(db).row_count("config_history") == 0;
  };
  cfg::Config file = t.config;
  file.cas.at("tls").ee.valid_days = 45; // would apply on its own
  ca::ConfigDiff d;

  SUBCASE("a field fixed in the store stops it") {
    file.root.cn = "Other Root";
    CHECK_FALSE(ca::config_apply(file, t.dir, d));
    CHECK(d.mismatched.size() == 1);
    CHECK(untouched());
  }
  SUBCASE("policy the CA certificate cannot back waits for a generation") {
    file.cas.at("tls").policies["server"].push_back("1.2.3.4");
    CHECK_FALSE(ca::config_apply(file, t.dir, d));
    REQUIRE(d.blocked.size() == 1);
    CHECK(d.blocked[0] == "[ca.tls] the active CA certificate does not assert "
                          "the server policy 1.2.3.4");
    CHECK(untouched());
    // The next generation carries it.
    REQUIRE(ca::renew_signing_ca(file, t.dir, kPass, "tls", "UT CA E2"));
    CHECK(ca::config_apply(file, t.dir, d));
    CHECK(ca::load_config(t.dir)->cas.at("tls").ee.valid_days == 45);
  }
  SUBCASE("the last issuing CA never leaves the store") {
    // Nothing of either is live, and the file names only a CA not created.
    store::Database(db)
        .stmt("UPDATE ca_cert_index SET status='revoked' WHERE kind='signing'")
        ->spin();
    cfg::SigningCa next = file.cas.at("cli");
    next.purpose = "next";
    file.cas.clear();
    file.cas.emplace(next.purpose, std::move(next));
    CHECK_FALSE(ca::config_apply(file, t.dir, d));
    CHECK(d.mismatched.size() == 2);
    CHECK(untouched());
  }
  SUBCASE("a section leaves the store only once nothing of it is live") {
    file.cas.erase("cli");
    CHECK_FALSE(ca::config_apply(file, t.dir, d));
    CHECK(untouched());
    store::Database(db)
        .stmt("UPDATE ca_cert_index SET status='revoked' WHERE purpose='cli'")
        ->spin();
    REQUIRE(ca::config_apply(file, t.dir, d));
    const auto eff = ca::load_config(t.dir);
    CHECK_FALSE(eff->cas.contains("cli"));
    CHECK(eff->cas.at("tls").ee.valid_days == 45);
    store::Database h(db);
    auto q = h.stmt("SELECT new FROM config_history WHERE section='ca.cli'");
    REQUIRE(q->step());
    CHECK(q->get_str(0) == "removed");
    // Its generations stay on record.
    auto g = h.stmt("SELECT 1 FROM ca_cert_index WHERE purpose='cli'");
    CHECK(g->step());
  }
}

TEST_CASE("a leaf may not outlive its issuer") {
  log::config().default_level = log::Level::OFF; // helper logs the refusal
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));
  Botan::X509_Cert_Options o("UT Short CA", 24 * 60 * 60); // one day
  o.CA_key();
  const auto issuer =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);
  CHECK(ca::detail::outlives_issuer(issuer, std::chrono::days(2)));
  CHECK_FALSE(ca::detail::outlives_issuer(issuer, std::chrono::hours(12)));
}

TEST_CASE("cert_index records the key identifiers a chain walk follows") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "ski.ut.ca", {}));

  store::Database h((t.dir / "ca-store.db").string());
  auto id = [&](const std::string &kind, int col) {
    auto q = h.stmt("SELECT ski,aki FROM cert_index WHERE kind=?1 "
                    "AND status='active' LIMIT 1");
    q->bind(1, kind);
    REQUIRE(q->step());
    return q->get_str(col);
  };

  CHECK_FALSE(id("root", 0).empty());
  // The self-signed root is its own issuer: a walk's stop condition.
  CHECK(id("root", 0) == id("root", 1));
  // Every other certificate's aki resolves to its issuer's ski.
  CHECK(id("signing", 1) == id("root", 0));
  CHECK(id("server", 1) == id("signing", 0));
  CHECK(id("server", 0) != id("signing", 0));
}

TEST_CASE("keyalg: one identifier per key algorithm and parameter set") {
  Botan::AutoSeeded_RNG rng;
  struct Case {
    const char *group, *id, *digest;
  };
  for (const Case &c : {Case{"secp256r1", "ecdsa-p256", "SHA-256"},
                        Case{"secp384r1", "ecdsa-p384", "SHA-384"},
                        Case{"secp521r1", "ecdsa-p521", "SHA-512"}}) {
    const Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name(c.group));
    const keyalg::Def *alg = keyalg::of_key(key);
    REQUIRE(alg);
    CHECK(alg->id == c.id);
    CHECK(alg->digest == c.digest);
    // And back: the identifier names the group the key is on.
    CHECK(keyalg::find(c.id)->group == c.group);
  }
  // In the vocabulary, not in this build.
  for (const char *id : {"ed25519", "ml-dsa-65", "slh-dsa-sha2-128s"}) {
    REQUIRE(keyalg::find(id));
    CHECK_FALSE(keyalg::find(id)->supported);
  }
  CHECK(keyalg::find("rsa-2048") == nullptr);
  CHECK(keyalg::find("secp384r1") == nullptr);
}

TEST_CASE("the signature digest follows the signing key") {
  struct Chain {
    const char *root, *ca, *root_sig, *ca_sig;
  };
  for (const Chain &c :
       {Chain{"ecdsa-p384", "ecdsa-p256", "ECDSA/SHA-384", "ECDSA/SHA-256"},
        Chain{"ecdsa-p521", "ecdsa-p384", "ECDSA/SHA-512", "ECDSA/SHA-384"}}) {
    TempPki t;
    t.config.root.key_algorithm = c.root;
    auto &tls = t.config.cas.at("tls");
    tls.key_algorithm = c.ca;
    tls.ee.key_algorithm = "ecdsa-p521"; // the leaf key has no say
    REQUIRE(ca::init(t.config, t.dir, kPass));
    auto eff = ca::load_config(t.dir);
    REQUIRE(eff.has_value());
    REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "md.ut.ca", {}));
    REQUIRE(ca::refresh_crl(*eff, t.dir, kPass));

    auto sig = [](const Botan::X509_Object &o) {
      return o.signature_algorithm().oid().human_name_or_empty();
    };
    const auto ca_dir = t.dir / "ca";
    // Signed by the root key.
    CHECK(sig(Botan::X509_Certificate((ca_dir / "ut-root-e1.pem").string())) ==
          c.root_sig);
    CHECK(sig(Botan::X509_Certificate((ca_dir / "ut-ca-e1.pem").string())) ==
          c.root_sig);
    CHECK(sig(Botan::X509_CRL((ca_dir / "ut-root-e1.crl").string())) ==
          c.root_sig);
    // Signed by the issuing CA key.
    CHECK(sig(Botan::X509_Certificate(
              (t.dir / "ee" / "server" / "md.ut.ca.crt").string())) ==
          c.ca_sig);
    CHECK(sig(Botan::X509_CRL((ca_dir / "ut-ca-e1.crl").string())) == c.ca_sig);
  }
}

TEST_CASE("subjectKeyIdentifier is one fixed hash, whatever signs") {
  TempPki t;
  // A P-384 chain, signing with SHA-384: nothing here would yield SHA-256
  // unless the identifier ignores the signature digest.
  t.config.root.key_algorithm = "ecdsa-p384";
  auto &tls = t.config.cas.at("tls");
  tls.key_algorithm = "ecdsa-p384";
  tls.ee.key_algorithm = "ecdsa-p384";
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "skid.ut.ca", {}));

  const Botan::X509_Certificate root(
      (t.dir / "ca" / "ut-root-e1.pem").string());
  const Botan::X509_Certificate sign((t.dir / "ca" / "ut-ca-e1.pem").string());
  const Botan::X509_Certificate leaf(
      (t.dir / "ee" / "server" / "skid.ut.ca.crt").string());
  for (const auto *c : {&root, &sign, &leaf}) {
    auto id = Botan::HashFunction::create_or_throw(app::skid_hash)
                  ->process<std::vector<uint8_t>>(c->subject_public_key_info());
    id.resize(24); // Botan keeps 192 bits
    CHECK(c->subject_key_id() == id);
  }
  CHECK(app::skid_hash == "SHA-256");
  CHECK(sign.authority_key_id() == root.subject_key_id());
  CHECK(leaf.authority_key_id() == sign.subject_key_id());
}

TEST_CASE("renewal window: a near-expiry active cert may be superseded") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "rw.ut.ca", {}));
  // Fresh cert (100% of its life left): the singleton rule holds.
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "rw.ut.ca", {}));

  // Age the active cert via cert_index (the uniqueness source of truth):
  // pretend a 90-day cert with `left` days remaining.
  const auto db = (t.dir / "ca-store.db").string();
  auto age = [&](int left) {
    store::Database h(db);
    auto u = h.stmt("UPDATE cert_index SET not_before=?1, "
                    "not_after=?2 WHERE cn='rw.ut.ca' AND "
                    "status='active'");
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    u->bind(1, static_cast<std::size_t>(now - (90 - left) * 86400));
    u->bind(2, static_cast<std::size_t>(now + left * 86400));
    u->spin();
  };
  age(40); // 44% left: not yet renewable
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "rw.ut.ca", {}));
  age(10); // 11% < 33%: the overlapping successor issues
  CHECK(ca::issue_ee(*eff, t.dir, kPass, "server", "rw.ut.ca", {}));
  // The fresh successor blocks a third one (no runaway chain).
  CHECK_FALSE(ca::issue_ee(*eff, t.dir, kPass, "server", "rw.ut.ca", {}));

  // --serial picks the EXACT cert: revoke the old one, the successor stays.
  auto serial_of = [&](bool oldest) {
    store::Database h(db);
    auto q = h.stmt(
        std::string("SELECT serial FROM cert_index WHERE cn='rw.ut.ca' AND "
                    "status='active' ORDER BY not_before ") +
        (oldest ? "ASC" : "DESC") + " LIMIT 1");
    REQUIRE(q->step());
    return q->get_str(0);
  };
  const std::string old_serial = serial_of(true);
  const std::string new_serial = serial_of(false);
  REQUIRE(old_serial != new_serial);
  // Friendly input: lowercase + ':' separators + leading zeros normalize.
  std::string sloppy = "00";
  for (std::size_t i = 0; i < old_serial.size(); i += 2) {
    sloppy += ':';
    sloppy += static_cast<char>(std::tolower(old_serial[i]));
    if (i + 1 < old_serial.size())
      sloppy += static_cast<char>(std::tolower(old_serial[i + 1]));
  }
  CHECK(ca::revoke(*eff, t.dir, kPass, "server", "", "superseded", sloppy));
  CHECK(serial_of(false) == new_serial); // successor untouched
  CHECK_FALSE(ca::revoke(*eff, t.dir, kPass, "server", "", "superseded",
                         old_serial)); // already revoked
  CHECK_FALSE(ca::revoke(*eff, t.dir, kPass, "server", "", "superseded",
                         "DEADBEEF")); // no such serial
  // By-CN still revokes the (only remaining) active cert.
  CHECK(ca::revoke(*eff, t.dir, kPass, "server", "rw.ut.ca", "superseded"));
  CHECK_FALSE(
      ca::revoke(*eff, t.dir, kPass, "server", "rw.ut.ca", "superseded"));
}

TEST_CASE("the first CRL of a generation is numbered from the clock") {
  TempPki t;
  const auto before = ca::detail::now_epoch();
  REQUIRE(ca::init(t.config, t.dir, kPass));
  // Not 1: after a re-init over the same CA name and key, a relying party
  // compares this number with the one it has cached.
  for (const char *slug : {"ut-root-e1", "ut-ca-e1"}) {
    const Botan::X509_CRL crl(
        (t.dir / "ca" / (std::string(slug) + ".crl")).string());
    CHECK(crl.crl_number() >= before);
    CHECK(crl.crl_number() <= ca::detail::now_epoch());
  }
}

TEST_CASE("ca::refresh_crl re-signs the scoped CRLs in place") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "r.ut.ca", {}));
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "server", "r.ut.ca", "superseded"));

  const auto root_path = (t.dir / "ca" / "ut-root-e1.crl").string();
  const auto sign_path = (t.dir / "ca" / "ut-ca-e1.crl").string();
  const Botan::X509_CRL root_before(root_path), sign_before(sign_path);

  CHECK_FALSE(ca::refresh_crl(*eff, t.dir, "wrong")); // bad passphrase
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass));       // default scope: all

  const Botan::X509_CRL root_after(root_path), sign_after(sign_path);
  CHECK(root_after.crl_number() > root_before.crl_number());
  CHECK(sign_after.crl_number() > sign_before.crl_number());
  // Same revocation sets: the revoked entry survives, none appears on root.
  CHECK(sign_after.get_revoked().size() == sign_before.get_revoked().size());
  CHECK(root_after.get_revoked().empty());
  CHECK(sign_after.next_update().time_since_epoch() >=
        sign_before.next_update().time_since_epoch());

  // Separate cadences: each CRL promises its own horizon (neither CA is
  // near notAfter here, so no clamping).
  CHECK(sign_after.next_update().time_since_epoch() -
            sign_after.this_update().time_since_epoch() ==
        static_cast<uint64_t>(app::crl_next_update_days) * 24 * 60 * 60);
  CHECK(root_after.next_update().time_since_epoch() -
            root_after.this_update().time_since_epoch() ==
        static_cast<uint64_t>(app::root_crl_next_update_days) * 24 * 60 * 60);

  // Signing scope: signing CRL advances, root CRL stays byte-identical.
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Signing));
  const Botan::X509_CRL root_s(root_path), sign_s(sign_path);
  CHECK(sign_s.crl_number() > sign_after.crl_number());
  CHECK(root_s.crl_number() == root_after.crl_number());

  // Root scope: the mirror image.
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Root));
  const Botan::X509_CRL root_r(root_path), sign_r(sign_path);
  CHECK(root_r.crl_number() > root_s.crl_number());
  CHECK(sign_r.crl_number() == sign_s.crl_number());
}

TEST_CASE("crl_entry_prunable: strictly-beyond-expiry rule") {
  CHECK(ca::crl_entry_prunable(100, 99));
  // Boundary: the final CRL must be issued strictly beyond the validity.
  CHECK_FALSE(ca::crl_entry_prunable(100, 100));
  CHECK_FALSE(ca::crl_entry_prunable(100, 101));
  // A serial unknown to cert_index is kept forever (conservative).
  CHECK_FALSE(ca::crl_entry_prunable(100, std::nullopt));
}

TEST_CASE("CRL pruning: an expired entry leaves after its final appearance") {
  TempPki t;
  REQUIRE(ca::init(t.config, t.dir, kPass));
  auto eff = ca::load_config(t.dir);
  REQUIRE(eff.has_value());
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "p1.ut.ca", {}));
  REQUIRE(ca::issue_ee(*eff, t.dir, kPass, "server", "p2.ut.ca", {}));
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "server", "p1.ut.ca", "superseded"));
  REQUIRE(ca::revoke(*eff, t.dir, kPass, "server", "p2.ut.ca", "superseded"));

  const auto sign_path = (t.dir / "ca" / "ut-ca-e1.crl").string();
  REQUIRE(Botan::X509_CRL(sign_path).get_revoked().size() == 2);

  auto dbh = ca::detail::open_store(ca::detail::store_path(t.dir));
  auto serial_of = [&](const std::string &cn) {
    auto q = dbh->stmt("SELECT serial FROM cert_index WHERE cn=?1");
    q->bind(1, cn);
    REQUIRE(q->step());
    return q->get_str(0);
  };
  auto backdate = [&](const std::string &cn, std::size_t not_after) {
    auto u = dbh->stmt("UPDATE cert_index SET not_after=?1 WHERE cn=?2");
    u->bind(1, not_after);
    u->bind(2, cn);
    u->spin();
  };
  const std::string s2 = serial_of("p2.ut.ca");

  // p1 expired long before the current CRL's thisUpdate: that CRL was its
  // one post-expiry appearance, so the next refresh drops it; p2 stays.
  backdate("p1.ut.ca", 1);
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Signing));
  {
    const Botan::X509_CRL crl(sign_path);
    REQUIRE(crl.get_revoked().size() == 1);
    CHECK(Botan::hex_encode(crl.get_revoked()[0].serial().magnitude()) == s2);
  }

  // Boundary: expiry exactly at the previous CRL's thisUpdate is kept (the
  // final CRL must be issued strictly beyond the validity period); the
  // refresh after that one, issued past the expiry, is the final
  // appearance, and the next refresh drops the entry.
  const auto tu = static_cast<std::size_t>(
      Botan::X509_CRL(sign_path).this_update().time_since_epoch());
  backdate("p2.ut.ca", tu);
  // X509 time has 1s resolution: let the next thisUpdate move strictly
  // past not_after before refreshing.
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Signing));
  CHECK(Botan::X509_CRL(sign_path).get_revoked().size() == 1); // kept
  REQUIRE(ca::refresh_crl(*eff, t.dir, kPass, ca::CrlScope::Signing));
  CHECK(Botan::X509_CRL(sign_path).get_revoked().empty()); // dropped
}

TEST_CASE("CRL nextUpdate is clamped to the issuer's notAfter") {
  Botan::AutoSeeded_RNG rng;
  Botan::ECDSA_PrivateKey key(rng, Botan::EC_Group::from_name("secp256r1"));

  Botan::X509_Cert_Options o("UT Short CA", 24 * 60 * 60); // one day
  o.CA_key();
  const auto short_ca =
      Botan::X509::create_self_signed_cert(o, key, "SHA-256", rng);
  const uint32_t nu =
      ca::detail::crl_next_update(short_ca, app::crl_next_update_days);
  CHECK(nu <= 24u * 60 * 60); // clamped to the issuer's remaining life...
  CHECK(nu > 23u * 60 * 60);  // ...not floored away
  // The clamp also caps the root horizon on a short-lived issuer.
  CHECK(ca::detail::crl_next_update(short_ca, app::root_crl_next_update_days) <=
        24u * 60 * 60);

  Botan::X509_Cert_Options o2("UT Long CA", 3650 * 24 * 60 * 60);
  o2.CA_key();
  const auto long_ca =
      Botan::X509::create_self_signed_cert(o2, key, "SHA-256", rng);
  CHECK(ca::detail::crl_next_update(long_ca, app::crl_next_update_days) ==
        static_cast<uint32_t>(app::crl_next_update_days) * 24u * 60 * 60);
  CHECK(ca::detail::crl_next_update(long_ca, app::root_crl_next_update_days) ==
        static_cast<uint32_t>(app::root_crl_next_update_days) * 24u * 60 * 60);
}
