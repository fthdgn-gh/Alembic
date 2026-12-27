// SPDX-License-Identifier: GPL-3.0-or-later
// The engine's JSON value, folder rules and output naming.
#include "json_value.hpp"
#include "l10n.hpp"
#include "name_formats.hpp"
#include "keys.hpp"
#include "pairing.hpp"
#include "peers.hpp"
#include "runner.hpp"
#include "smp.hpp"
#include "streamed_package.hpp"
#include "test.hpp"
#include "text_file.hpp"
#include "update.hpp"

#include "alembic/io.hpp"
#include "alembic/sha256.hpp"

using namespace alembic;
using namespace alembic::engine;

#include <atomic>
#include <cctype>
#include <chrono>
#include <mutex>
#include <thread>
#include <cstring>

TEST_CASE(engine_json_round_trips) {
    auto v = parse_json(R"({"a":[1,-2,3.5,true,null],"s":"x\"\u00e9\ud83d\ude00","big":159723618304,"o":{}})");
    REQUIRE_OK(v);
    CHECK_EQ((*v)["a"].items().size(), 5u);
    CHECK_EQ((*v)["a"].items()[1].integer(), -2);
    CHECK((*v)["a"].items()[2].number() == 3.5);
    CHECK((*v)["s"].str() == "x\"\xC3\xA9\xF0\x9F\x98\x80");
    CHECK_EQ((*v)["big"].integer(), 159723618304);
    CHECK((*v)["missing"].is_null());
    CHECK(v->dump() == R"({"a":[1,-2,3.5,true,null],"s":"x\"é😀","big":159723618304,"o":{}})");
    CHECK(!parse_json("{\"a\":1,}").ok());
    CHECK(!parse_json("[1] x").ok());
    CHECK(!parse_json("\"\\ud800\"").ok());
    CHECK(!parse_json("01").ok());
    CHECK(json_quote("a\x01\xFF") == "\"a\\u0001\xEF\xBF\xBD\"");
}

TEST_CASE(engine_paths_stay_inside_the_roots) {
#ifdef _WIN32
    const std::string d = "C:"; // absolute paths start with a drive there
#else
    const std::string d;
#endif
    std::vector<std::string> roots{d + "/data", d + "/mnt/usb0/"};
    CHECK(path_allowed(d + "/data", roots));
    CHECK(path_allowed(d + "/data/homebrew/x.pkg", roots));
    CHECK(path_allowed(d + "/mnt/usb0/game", roots));
    CHECK(!path_allowed(d + "/database", roots));
    CHECK(!path_allowed(d + "/data/../etc", roots));
    CHECK(!path_allowed(d + "/data/./x", roots));
    CHECK(!path_allowed("data/x", roots));
    CHECK(!path_allowed(d + "/system/x", roots));
    CHECK(!path_allowed("", roots));
#ifdef _WIN32
    CHECK(path_allowed("c:/DATA/x", roots));       // no case on Windows
    CHECK(!path_allowed("C:/data\\..\\x", roots)); // '\\' is turned into '/' before this
    CHECK(!path_allowed("/data", roots));          // drive-relative
    CHECK(path_allowed("D:/x", {"D:/"}));          // a drive root
#endif
}

TEST_CASE(engine_names_outputs_next_to_the_input) {
    JobSpec s;
    s.input = "/data/games/A.pkg";
    s.to = "ffpfsc";
    auto out = resolve_output(s);
    REQUIRE_OK(out);
    CHECK(*out == "/data/games/A.ffpfsc");
    s.lz4 = true;
    s.to = "exfat";
    CHECK(*resolve_output(s) == "/data/games/A-lz4.exfat");
    s.lz4 = false;
    s.input = "/data/games/A.exfat";
    CHECK(!resolve_output(s).ok()); // would replace the input
    s.output = "/data/other.exfat";
    CHECK(*resolve_output(s) == "/data/other.exfat");
    JobSpec other;
    other.input = "/mnt/usb0/games/A.pkg";
    other.to = "ffpfsc";
    other.output_dir = "/data/homebrew/";
    CHECK(*resolve_output(other) == "/data/homebrew/A.ffpfsc"); // another drive, default name
    other.output_name = "B.ffpfsc";
    CHECK(*resolve_output(other) == "/data/homebrew/B.ffpfsc");
    other.to = "folder";
    other.output_name = "";
    CHECK(*resolve_output(other) == "/data/homebrew/A/");
    other.output_dir = "/";
    CHECK(*resolve_output(other) == "/A/");
    // A hidden source gives a visible output (ShadowMount+ skips ".name").
    JobSpec hidden;
    hidden.input = "/data/games/.A.exfat";
    hidden.to = "fpkg";
    CHECK(*resolve_output(hidden) == "/data/games/A.pkg");
    hidden.input = "/data/games/.A.pkg";
    hidden.to = "exfat";
    CHECK(*resolve_output(hidden) == "/data/games/A.exfat");
    JsonValue bad = JsonValue::object();
    bad.set("input", "/data/x.pkg");
    bad.set("output_name", "../x");
    CHECK(!JobSpec::from_json(bad).ok());
    // ShadowMount+'s mount point limit: 58 characters for .ffpfsc, 63 for .exfat.
    CHECK_EQ(mount_name_limit("/data/x.ffpfsc"), 58u);
    CHECK_EQ(mount_name_limit("/data/x.EXFAT"), 63u);
    CHECK_EQ(mount_name_limit("/data/x/"), 0u);
    JobSpec longname;
    longname.input = "/data/XX0000-ABCD12345_00-0123456789ABCDEFG-A0100-V0100.pkg"; // 54 characters
    longname.to = "ffpfsc";
    longname.lz4 = true;
    CHECK(*resolve_output(longname) == "/data/XX0000-ABCD12345_00-0123456789ABCDEFG-A0100-V0100-lz4.ffpfsc"); // 58: fits
    longname.input = "/data/XX0000-ABCD12345_00-0123456789ABCDEFGHIJKLMN-A0100-V0100.pkg"; // + -lz4 = 60
    CHECK(*resolve_output(longname) == "/data/ABCD12345-A0100-V0100-lz4.ffpfsc");
    longname.to = "exfat";
    CHECK(*resolve_output(longname) == "/data/XX0000-ABCD12345_00-0123456789ABCDEFGHIJKLMN-A0100-V0100-lz4.exfat"); // 60 <= 63
    CHECK(shorten_name(std::string(70, 'x') + "-lz4", 58) == std::string(54, 'x') + "-lz4");
    CHECK(shorten_name("short", 58) == "short");
    CHECK(mount_name_warning("/data/" + std::string(59, 'a') + ".ffpfsc") != "");
    CHECK(mount_name_warning("/data/" + std::string(58, 'a') + ".ffpfsc") == "");
    // A game with its update merged in: its own name, so it never replaces the game.
    JobSpec updated;
    updated.input = "/data/games/A.exfat";
    updated.to = "exfat";
    updated.update = "/data/games/A-patch";
    CHECK(*resolve_output(updated) == "/data/games/A-updated.exfat");
    JsonValue up = updated.to_json();
    auto back = JobSpec::from_json(up);
    CHECK(back.ok() && back->update == "/data/games/A-patch");
    up.set("delete_source", true); // the source is never deleted after a merge
    CHECK(!JobSpec::from_json(up).ok());
    up.set("delete_source", false);
    up.set("game", "PPSA01234"); // a dump's tree has its update already
    CHECK(!JobSpec::from_json(up).ok());
    up.set("game", "");
    up.set("kind", "copy");
    up.set("output", "/data/y");
    CHECK(!JobSpec::from_json(up).ok());
    JobSpec none;
    none.input = "/data/x.pkg";
    CHECK(!resolve_target(none).ok()); // no output and no target
    none.output = "/data/x.ffpfsc";
    CHECK(*resolve_target(none) == "ffpfsc");
}

// The engine's translations come from the page's i18n.<name>.json files.
TEST_CASE(engine_l10n_messages) {
    for (const char* name : {"messages", "es", "fr", "de", "ja", "tr", "ru", "hu", "zh"}) {
        std::vector<std::uint8_t> js = test::read_file(test::source_dir() + "/src/engine/web/i18n." + name + ".json");
        CHECK(!js.empty());
        l10n::load(name, std::string_view(reinterpret_cast<const char*>(js.data()), js.size()));
    }
    CHECK(l10n::has_language("tr") && l10n::has_language("ja") && !l10n::has_language("xx"));

    l10n::Vars v;
    CHECK(l10n::match("cannot write '{path}': {reason}", "cannot write '/mnt/usb0/a b.exfat': No space left on device", v));
    CHECK(v.size() == 2 && v[0].second == "/mnt/usb0/a b.exfat" && v[1].second == "No space left on device");
    CHECK(!l10n::match("cannot write '{path}': {reason}", "cannot read '/x': y", v));
    CHECK(!l10n::match("Copied {name}", "Copied ", v)); // a part is never empty

    l10n::set_language("en");
    CHECK(l10n::t("Converted {name}", {{"name", "A"}}) == "Converted A");
    CHECK(l10n::message("cancel the job first") == "cancel the job first");
    l10n::set_language("tr");
    CHECK(l10n::t("Converted {name}", {{"name", "A"}}) == "A dönüştürüldü");
    // The pattern, and the system reason inside it.
    CHECK(l10n::message("cannot write '/x': No space left on device") == "'/x' yazılamıyor: Aygıtta boş yer kalmadı");
    CHECK(l10n::message("the output does not match the source (differs: eboot.bin); the source was kept") ==
          "çıktı kaynakla eşleşmiyor (farklı: eboot.bin); kaynak korundu");
    CHECK(l10n::message("something nobody translated") == "something nobody translated");
    l10n::set_language("xx");
    CHECK(l10n::language() == "en");
}

TEST_CASE(engine_rename_formats) {
    const NameValues v = name_values("Echo: Arden\tDeluxe ", "ABCD12345", "UP0000-ABCD12345_00-X", "01.004.000", "ps5",
                                     ".Old Name.exfat", "exfat");
    CHECK(v.name == "Old Name" && v.format == "EXFAT" && v.platform == "PS5");
    auto name = [&](const std::string& pattern, const std::string& spaces = "keep", const std::string& letters = "keep") {
        return render_name(NameFormat{pattern, spaces, letters}, v).value_or("<none>");
    };
    CHECK(name("{title} [{titleid}]") == "Echo - Arden Deluxe [ABCD12345]");
    CHECK(name("[titleid] {Title_ID}") == "ABCD12345 ABCD12345");      // both forms, any case
    CHECK(name("{title} [USA]") == "Echo - Arden Deluxe [USA]");          // [word] that is no field stays
    CHECK(name("{id} v{version:short} {kind} {platform}") == "ABCD12345 v1.4 EXFAT PS5");
    CHECK(name("{title:upper:nospace:8}") == "ECHO-ARD");
    CHECK(name("{title:under}") == "Echo_-_Arden_Deluxe");
    CHECK(name("{name} {{x}}") == "Old Name {x}");
    CHECK(name("{title} [{titleid}]", "none", "lower") == "echo-ardendeluxe[abcd12345]");
    CHECK(name("{title} [{titleid}]", ".", "upper") == "ECHO.-.ARDEN.DELUXE.[ABCD12345]");
    // A missing value: the format does not apply, unless it is in < >.
    NameValues none = v;
    none.version.clear();
    CHECK(!render_name(NameFormat{"{title} v{version}"}, none));
    CHECK(render_name(NameFormat{"{title}< [v{version}]>"}, none).value_or("") == "Echo - Arden Deluxe");
    CHECK(render_name(NameFormat{"{title}< [v{version}]>"}, v).value_or("") == "Echo - Arden Deluxe [v01.004.000]");
    // Names keep a leading dot and the extension; folders have none.
    CHECK(suggested_name(NameFormat{"{titleid}"}, v, ".Old Name.exfat", false).value_or("") == ".ABCD12345.exfat");
    CHECK(suggested_name(NameFormat{"{titleid}"}, v, "Game.v2", true).value_or("") == "ABCD12345");
    // Problems.
    CHECK(!check_name_format(NameFormat{""}).ok());
    CHECK(!check_name_format(NameFormat{"{nope}"}).ok());
    CHECK(!check_name_format(NameFormat{"{title:bold}"}).ok());
    CHECK(!check_name_format(NameFormat{"{title"}).ok());
    CHECK(!check_name_format(NameFormat{"title}"}).ok());
    CHECK(!check_name_format(NameFormat{"<{title}"}).ok());
    CHECK(!check_name_format(NameFormat{"{title}>"}).ok());
    CHECK(!check_name_format(NameFormat{"[nope] text"}).ok()); // no field at all
    CHECK(!check_name_format(NameFormat{"{title}", "x"}).ok());
    CHECK(!check_name_format(NameFormat{"{title}", "keep", "title"}).ok());
    for (const NameFormat& f : default_name_formats()) CHECK(check_name_format(f).ok());
    CHECK(safe_name(" a/b*c?\"d<e>f|g\x01h. ") == "abcdefg h");

    // Shortened to fit ShadowMount+: the title is cut, the rest kept.
    const NameFormat tagged{"{title} [{titleid}] [v{version}]"};
    NameValues longer = v;
    longer.title = "A Very Long Game Title That Goes On And On, Remastered";
    auto fit = fitted_name(tagged, longer, "x.ffpfsc", false, 58);
    CHECK(fit.has_value() && fit->size() - 7 <= 58);
    CHECK(fit.value_or("").find(" [ABCD12345] [v01.004.000].ffpfsc") != std::string::npos);
    CHECK(fit.value_or("").rfind("A Very Long Game Title", 0) == 0);
    CHECK(fit.value_or("") == "A Very Long Game Title That Goes [ABCD12345] [v01.004.000].ffpfsc"); // whole words
    CHECK(!fitted_name(tagged, v, "x.ffpfsc", false, 58)); // fits already
    // Hidden names keep their dot, which does not count.
    CHECK(fitted_name(NameFormat{"{title}"}, longer, ".x.exfat", false, 10).value_or("") == ".A Very.exfat");
    CHECK(fitted_name(NameFormat{"{title}"}, longer, "x.exfat", false, 3).value_or("") == "A.exfat");
    NameValues one_word = v;
    one_word.title = "Supercalifragilistic Game";
    CHECK(fitted_name(NameFormat{"{title}"}, one_word, "x.exfat", false, 5).value_or("") == "Super.exfat"); // no word fits
    // UTF-8: never half a character.
    NameValues kana = v;
    kana.title = "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A"; // 5 characters, 15 bytes
    CHECK(fitted_name(NameFormat{"{title}"}, kana, "x.exfat", false, 8).value_or("") ==
          "\xE3\x81\x82\xE3\x81\x84.exfat");
    // No title in the format: the end of the name goes.
    CHECK(fitted_name(NameFormat{"{contentid} {titleid}"}, v, "x.exfat", false, 12).value_or("") == "UP0000-ABCD1.exfat");
    CHECK(shorten_name("\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86", 4) == "\xE3\x81\x82");
    CHECK(mount_name_warning("/d/" + std::string(59, 'a') + ".ffpfsc").find("takes 59 bytes") != std::string::npos);
    CHECK(mount_name_warning("/d/" + std::string(58, 'a') + ".ffpfsc").empty());

    // Kept in the state folder; reset brings the defaults back.
    std::string tmp = test::make_temp_dir();
    {
        NameFormats store(tmp);
        CHECK(store.list() == default_name_formats());
        CHECK(!store.set({NameFormat{"{nope}"}}).ok());
        CHECK(store.list() == default_name_formats());
        CHECK(store.set({NameFormat{"{titleid}", "_", "lower"}}).ok());
    }
    {
        NameFormats store(tmp);
        CHECK((store.list() == std::vector<NameFormat>{NameFormat{"{titleid}", "_", "lower"}}));
        CHECK(store.set({}).ok());
    }
    {
        NameFormats store(tmp);
        CHECK(store.list().empty());
        CHECK(store.reset().ok());
        CHECK(store.list() == default_name_formats());
    }
    CHECK(NameFormats(tmp).list() == default_name_formats());
}

TEST_CASE(shadowmount_hidden_names_and_config) {
    using namespace alembic::engine;
    CHECK(smp::hidden_path("/data/games/A.ffpfsc") == "/data/games/.A.ffpfsc");
    CHECK(smp::hidden_path("/data/games/.A.ffpfsc") == "/data/games/A.ffpfsc");
    CHECK(smp::is_hidden("/data/games/.A.ffpfsc"));
    CHECK(!smp::is_hidden("/data/games/A.ffpfsc"));

    std::string tmp = test::make_temp_dir();
    CHECK(!smp::read_endpoint(tmp + "/missing.ini").enabled);
    const char* ini = "# comment\napi_bind_address = 0.0.0.0\napi_port=12345\n";
    test::write_file(tmp + "/config.ini", std::vector<std::uint8_t>(ini, ini + std::strlen(ini)));
    smp::Endpoint e = smp::read_endpoint(tmp + "/config.ini");
    CHECK(e.enabled);
    CHECK(e.address == "127.0.0.1");
    CHECK_EQ(e.port, std::uint16_t(12345));
    const char* off = "api_enabled=0\n";
    test::write_file(tmp + "/off.ini", std::vector<std::uint8_t>(off, off + std::strlen(off)));
    CHECK(!smp::read_endpoint(tmp + "/off.ini").enabled);
    CHECK(!smp::post(smp::read_endpoint(tmp + "/off.ini"), "/api/v1/scan", JsonValue::object()).ok());
    auto parsed = smp::parse_endpoint("192.168.1.5:10101");
    CHECK(parsed.has_value() && parsed->address == "192.168.1.5" && parsed->port == 10101);
    CHECK(!smp::parse_endpoint("nonsense").has_value());
}

TEST_CASE(engine_discovery_beacons) {
    peers::Identity self;
    self.id = "0123456789abcdef0123456789abcdef";
    self.name = "Desk PC";
    self.os = "Windows 11 (build 26100, x64)";
    self.platform = "host";
    self.version = "0.1.1";
    self.port = 5940;
    auto b = peers::decode_beacon(peers::encode_beacon(self, true));
    CHECK(b.ok());
    if (!b.ok()) return;
    CHECK(b->who.id == self.id && b->who.name == self.name && b->who.os == self.os && b->who.port == 5940);
    CHECK(b->query);
    CHECK(!peers::decode_beacon(peers::encode_beacon(self, false))->query);
    // Anything else is ignored.
    CHECK(!peers::decode_beacon("hello").ok());
    CHECK(!peers::decode_beacon(R"({"alembic":"engine","v":2,"id":"0123456789abcdef0123456789abcdef","port":5940})").ok());
    CHECK(!peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"not-an-id","port":5940})").ok());
    CHECK(!peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"0123456789abcdef0123456789abcdef","port":70000})").ok());
    // Text from the network is cleaned: no control characters, at most 80 bytes, whole UTF-8 sequences.
    std::string long_name(78, 'a');
    long_name += "\xC3\xA9\xC3\xA9"; // 82 bytes, the cut falls inside the second é
    auto c = peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"0123456789abcdef0123456789abcdef","port":1,"name":"a\u0007b","os":")" + long_name + "\"}");
    CHECK(c.ok());
    if (!c.ok()) return;
    CHECK(c->who.name == "ab");
    CHECK(c->who.os == std::string(78, 'a') + "\xC3\xA9");
    auto d = peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"0123456789abcdef0123456789abcdef","port":1,"os":")" +
                                  std::string(79, 'a') + "\xC3\xA9\"}"); // the cut splits the é
    CHECK(d.ok() && d->who.os == std::string(79, 'a'));
    // The engine's id is made once and kept.
    std::string dir = test::make_temp_dir();
    std::string id = peers::engine_id(dir);
    CHECK(id.size() == 32);
    CHECK(peers::engine_id(dir) == id);
}

// RFC 7748 (sections 5.2 and 6.1) and RFC 4231 (test case 2).
TEST_CASE(engine_pairing_crypto) {
    auto key = [](const char* hex) {
        keys::Key k{};
        keys::from_hex(hex, MutableBytes(k.data(), k.size()));
        return k;
    };
    CHECK(keys::to_hex(keys::x25519(key("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4"),
                                    key("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c"))) ==
          "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
    keys::Key alice = key("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    keys::Key bob = key("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    keys::Key alice_pub = keys::x25519_base(alice), bob_pub = keys::x25519_base(bob);
    CHECK(keys::to_hex(alice_pub) == "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
    CHECK(keys::to_hex(bob_pub) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    CHECK(keys::to_hex(keys::x25519(alice, bob_pub)) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    CHECK(keys::to_hex(keys::x25519(bob, alice_pub)) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    std::string jefe = "Jefe", data = "what do ya want for nothing?";
    CHECK(keys::to_hex(keys::hmac_sha256(Bytes(reinterpret_cast<const std::uint8_t*>(jefe.data()), jefe.size()),
                                         Bytes(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()))) ==
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    keys::Key k{};
    CHECK(!keys::from_hex("zz", MutableBytes(k.data(), 1)));
    CHECK(keys::equal(Bytes(alice.data(), 32), Bytes(alice.data(), 32)) && !keys::equal(Bytes(alice.data(), 32), Bytes(bob.data(), 32)));
}

namespace {
peers::Identity identity(const std::string& id, const std::string& name) {
    peers::Identity who;
    who.id = id;
    who.name = name;
    who.port = 5940;
    return who;
}
keys::Key random_key() {
    keys::Key k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(i * 37 + 11);
    return k;
}
} // namespace

// Engine A's side of pairing, with the test playing engine B.
TEST_CASE(engine_pairing_protocol) {
    const std::string a_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", b_id = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    std::string dir = test::make_temp_dir();
    std::vector<std::string> notes;
    pairing::Pairing::Hooks hooks;
    hooks.notify = [&](const std::string& m) { notes.push_back(m); };
    pairing::Pairing a(dir, identity(a_id, "Console"), hooks);

    keys::Key b_secret = random_key(), b_pub = keys::x25519_base(b_secret);
    std::array<std::uint8_t, 16> b_nonce{};
    b_nonce[0] = 7;
    std::string commit_input(b_pub.begin(), b_pub.end());
    commit_input.append(b_nonce.begin(), b_nonce.end());
    JsonValue begin = JsonValue::object();
    begin.set("from", peers::identity_json(identity(b_id, "Desk PC")));
    begin.set("commit", keys::to_hex(keys::sha256(commit_input)));
    auto started = a.on_begin(begin, "192.168.1.20");
    CHECK(started.ok());
    if (!started.ok()) return;
    CHECK(a.incoming() && a.incoming()->code.empty()); // nothing to show before the reveal
    // Another engine cannot step in while this one pairs.
    JsonValue other = begin;
    other.set("from", peers::identity_json(identity("cccccccccccccccccccccccccccccccc", "Other")));
    CHECK(!a.on_begin(other, "192.168.1.30").ok());

    keys::Key a_pub{};
    std::array<std::uint8_t, 16> a_nonce{};
    CHECK(keys::from_hex((*started)["pub"].str(), MutableBytes(a_pub.data(), 32)));
    CHECK(keys::from_hex((*started)["nonce"].str(), MutableBytes(a_nonce.data(), 16)));
    // A key that does not match the commitment ends the attempt.
    JsonValue cheat = JsonValue::object();
    cheat.set("session", (*started)["session"].str());
    cheat.set("pub", keys::to_hex(keys::x25519_base(a_pub)));
    cheat.set("nonce", keys::to_hex(Bytes(b_nonce.data(), 16)));
    CHECK(!a.on_reveal(cheat).ok());
    CHECK(!a.incoming());

    // Again, honestly.
    started = a.on_begin(begin, "192.168.1.20");
    CHECK(started.ok());
    if (!started.ok()) return;
    keys::from_hex((*started)["pub"].str(), MutableBytes(a_pub.data(), 32));
    keys::from_hex((*started)["nonce"].str(), MutableBytes(a_nonce.data(), 16));
    JsonValue reveal = JsonValue::object();
    reveal.set("session", (*started)["session"].str());
    reveal.set("pub", keys::to_hex(b_pub));
    reveal.set("nonce", keys::to_hex(Bytes(b_nonce.data(), 16)));
    CHECK(a.on_reveal(reveal).ok());
    keys::Key shared = keys::x25519(b_secret, a_pub);
    std::string t = pairing::transcript(a_id, b_id, a_pub, b_pub, Bytes(a_nonce.data(), 16), Bytes(b_nonce.data(), 16));
    std::string code = pairing::code_for(shared, t);
    CHECK(code.size() == 6);
    CHECK(a.incoming() && a.incoming()->code == code.substr(0, 3) + " " + code.substr(3)); // both sides get the same code
    CHECK(notes.size() == 1 && notes[0].find(code.substr(0, 3) + " " + code.substr(3)) != std::string::npos);

    keys::Key key = pairing::key_for(shared, t);
    JsonValue finish = JsonValue::object();
    finish.set("session", (*started)["session"].str());
    finish.set("proof", keys::to_hex(keys::hmac_sha256(key, "B|" + t)));
    auto done = a.on_finish(finish);
    CHECK(done.ok());
    if (!done.ok()) return;
    CHECK((*done)["proof"].str() == keys::to_hex(keys::hmac_sha256(key, "A|" + t)));
    CHECK(a.is_paired(b_id) && !a.incoming());

    // B's signed requests: A accepts each once; any change is refused.
    // (The test signs as B with a second Pairing that knows the same key.)
    std::string bdir = test::make_temp_dir();
    test::write_file(bdir + "/paired.json", [&] {
        std::string j = R"({"engines":[{"id":")" + a_id + R"(","name":"Console","key":")" + keys::to_hex(key) + R"(","since":1}]})";
        return std::vector<std::uint8_t>(j.begin(), j.end());
    }());
    pairing::Pairing b(bdir, identity(b_id, "Desk PC"), {});
    auto headers = b.sign(a_id, "POST", "/api/pair/forget", {{"x", "1"}}, "{}");
    CHECK(headers.ok());
    if (!headers.ok()) return;
    HttpRequest r;
    r.method = "POST";
    r.path = "/api/pair/forget";
    r.query = {{"x", "1"}};
    r.body = "{}";
    for (const auto& [name, value] : *headers) {
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        r.headers[lower] = value;
    }
    HttpRequest tampered = r, moved = r;
    tampered.body = "{\"all\":true}";
    moved.path = "/api/pair/check";
    CHECK(!a.verify(tampered).ok());
    CHECK(!a.verify(moved).ok());
    auto who = a.verify(r);
    CHECK(who.ok() && *who == b_id);
    CHECK(!a.verify(r).ok()); // the same request again
    CHECK(!a.verify(HttpRequest{}).ok());

    // Kept across a restart.
    pairing::Pairing again(dir, identity(a_id, "Console"), {});
    CHECK(again.is_paired(b_id));
}

// How engines talk to each other has a number (peers::kPeerProtocol);
// engines with different numbers refuse each other, saying which to update.
TEST_CASE(engine_peer_protocol) {
    peers::Identity self;
    self.id = "0123456789abcdef0123456789abcdef";
    self.name = "Desk PC";
    self.port = 5940;
    self.protocol = peers::kPeerProtocol;
    // Sent in beacons and read back.
    auto b = peers::decode_beacon(peers::encode_beacon(self, false));
    CHECK(b.ok() && b->who.protocol == peers::kPeerProtocol);
    // v0.2.0 sent no number: it speaks protocol 1.
    auto old = peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"0123456789abcdef0123456789abcdef","port":5940})");
    CHECK(old.ok() && old->who.protocol == 1);
    // Nonsense counts as 1 too.
    auto odd = peers::decode_beacon(R"({"alembic":"engine","v":1,"id":"0123456789abcdef0123456789abcdef","port":5940,"protocol":-3})");
    CHECK(odd.ok() && odd->who.protocol == 1);

    CHECK(peers::protocol_problem(self).empty());
    peers::Identity older = self, newer = self;
    older.protocol = peers::kPeerProtocol - 1;
    newer.protocol = peers::kPeerProtocol + 1;
    CHECK(peers::protocol_problem(older).find("Desk PC has an older Alembic") == 0);
    CHECK(peers::protocol_problem(older).find("update it") != std::string::npos);
    CHECK(peers::protocol_problem(newer).find("Desk PC has a newer Alembic") == 0);
    CHECK(peers::protocol_problem(newer).find("update this engine") != std::string::npos);

    // A request's header: none is protocol 1, as v0.2.0 sends none.
    CHECK(peers::protocol_problem(std::to_string(peers::kPeerProtocol)).empty());
    CHECK(peers::protocol_problem(std::string()).empty() == (peers::kPeerProtocol == 1));
    CHECK(!peers::protocol_problem(std::to_string(peers::kPeerProtocol + 1)).empty());
}

TEST_CASE(update_versions_and_release) {
    using namespace alembic::engine::update;
    CHECK(compare_versions("0.2.10", "0.2.9") > 0);
    CHECK(compare_versions("v0.2.2", "0.2.2") == 0);
    CHECK(compare_versions("0.2", "0.2.1") < 0);
    CHECK(compare_versions("1.0.0", "0.9.9") > 0);
    auto r = parse_release(R"({"tag_name":"v0.2.3","body":"Notes","html_url":"https://x/r","assets":[
        {"name":"alembic-v0.2.3.zip","browser_download_url":"https://x/z","size":9},
        {"name":"alembic-v0.2.3.elf","browser_download_url":"https://x/e","size":4321},
        {"name":"SHA256SUMS","browser_download_url":"https://x/s","size":100}]})");
    REQUIRE_OK(r);
    CHECK(r->version == "0.2.3");
    CHECK(r->elf_name == "alembic-v0.2.3.elf");
    CHECK(r->elf_url == "https://x/e");
    CHECK_EQ(r->elf_size, 4321u);
    CHECK(r->sums_url == "https://x/s");
    CHECK(!parse_release(R"({"tag_name":"v0.2.3","assets":[]})").ok());
    std::string sums = std::string(64, 'a') + "  alembic-v0.2.3.zip\n" + std::string(64, 'B') + " *alembic-v0.2.3.elf\r\n";
    CHECK(checksum_for(sums, "alembic-v0.2.3.elf") == std::string(64, 'b'));
    CHECK(checksum_for(sums, "other").empty());
}

TEST_CASE(update_replaces_the_console_app_image) {
    using namespace alembic::engine::update;
    CHECK(app_version_text("00.003.000") == "0.3.0");
    CHECK(app_version_text("01.012.105") == "1.12.105");
    CHECK(app_version_text("preview") == "preview");
    auto r = parse_release(R"({"tag_name":"v0.3.1","assets":[
        {"name":"alembic-app-v0.3.1.ffpkg","browser_download_url":"https://x/a","size":7},
        {"name":"alembic-v0.3.1.elf","browser_download_url":"https://x/e","size":1},
        {"name":"SHA256SUMS","browser_download_url":"https://x/s","size":1}]})");
    REQUIRE_OK(r);
    CHECK(r->app_name == "alembic-app-v0.3.1.ffpkg");
    CHECK(r->app_url == "https://x/a");

    // The app runs from an older image in a folder ShadowMount+ scans; the
    // release (this engine's version) has another.
    std::string root = test::make_temp_dir(), homebrew = root + "/homebrew", state = root + "/state";
    REQUIRE_OK(make_directory(homebrew));
    REQUIRE_OK(alembic::engine::write_text(homebrew + "/alembic-app-v0.3.0.ffpkg", "old image"));
    REQUIRE_OK(alembic::engine::write_text(homebrew + "/some-game.ffpkg", "a game"));
    const std::string image = "new image";
    Sha256 h;
    h.update(Bytes(reinterpret_cast<const std::uint8_t*>(image.data()), image.size()));
    const std::string sums = Sha256::hex(h.finish()) + "  alembic-app-v0.3.1.ffpkg\n";
    CHECK(app_image_name(homebrew, "0.3.0") == "alembic-app-0.3.0.ffpkg");

    std::atomic<double> quiet{0.0};
    std::atomic<int> rescans{0};
    Updater::Options o;
    o.state_dir = state;
    o.current_version = "0.3.1";
    o.release_url = "release";
    o.loader = "127.0.0.1:9"; // a console; nothing is sent in this test
    o.get = [&](const std::string& url, std::size_t) -> Result<std::vector<std::uint8_t>> {
        std::string body = url == "release" ? R"({"tag_name":"v0.3.1","assets":[
            {"name":"alembic-app-v0.3.1.ffpkg","browser_download_url":"app","size":9},
            {"name":"alembic-v0.3.1.elf","browser_download_url":"elf","size":1},
            {"name":"SHA256SUMS","browser_download_url":"sums","size":1}]})"
                       : url == "sums" ? sums : url == "app" ? image : "";
        return std::vector<std::uint8_t>(body.begin(), body.end());
    };
    o.smp_rescan = [&] { ++rescans; };
    o.scan_dirs = [&] { return std::vector<std::string>{homebrew}; };
    o.game_info = [](const std::string& path, std::string* id, std::string* version) {
        *id = path.find("alembic-app") != std::string::npos ? kAppTitleId : "PPSA00001";
        *version = "00.003.000";
        return true;
    };
    o.app_quiet = [&] { return quiet.load(); };
    Updater u(std::move(o));
    auto idle = [&] {
        for (int i = 0; i < 200 && u.status()["state"].str() != "idle"; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };
    u.check();
    idle();
    JsonValue st = u.status();
    CHECK(st["app"]["path"].str() == homebrew + "/alembic-app-v0.3.0.ffpkg");
    CHECK(st["app"]["version"].str() == "0.3.0");
    CHECK(st["app"]["in_release"].boolean());
    CHECK(!st["app"]["current"].boolean());

    // Staged while the app is open; swapped once it is quiet.
    REQUIRE_OK(u.install_app());
    idle();
    CHECK(u.status()["app_pending"].boolean());
    u.tick();
    CHECK(path_exists(homebrew + "/alembic-app-v0.3.0.ffpkg"));
    quiet = 100.0;
    u.tick();
    CHECK(!u.status()["app_pending"].boolean());
    CHECK(!path_exists(homebrew + "/alembic-app-v0.3.0.ffpkg"));
    auto now = alembic::engine::read_text(homebrew + "/alembic-app-0.3.1.ffpkg");
    REQUIRE_OK(now);
    CHECK(*now == image);
    CHECK(path_exists(homebrew + "/some-game.ffpkg"));
    CHECK_EQ(rescans.load(), 1);
    CHECK(u.status()["app"]["current"].boolean());
}

// Installed from its package: the release's package is downloaded, installed
// once the app is closed (its mount gone), and ShadowMount+'s copies hidden.
TEST_CASE(update_installs_the_console_app_package) {
    using namespace alembic::engine::update;
    std::string root = test::make_temp_dir(), homebrew = root + "/homebrew", state = root + "/state";
    REQUIRE_OK(make_directory(homebrew));
    REQUIRE_OK(make_directory(homebrew + "/PPSA99594"));
    REQUIRE_OK(alembic::engine::write_text(homebrew + "/some-game.ffpkg", "a game"));
    std::string package = "new package";
    auto sha = [](const std::string& d) {
        Sha256 h;
        h.update(Bytes(reinterpret_cast<const std::uint8_t*>(d.data()), d.size()));
        return Sha256::hex(h.finish());
    };
    const std::string sums = sha("new package") + "  alembic-app-v0.8.2.pkg\n" + sha("image") + "  alembic-app-v0.8.2.ffpkg\n";
    std::atomic<bool> running{true};
    std::atomic<int> rescans{0};
    std::mutex m;
    std::string installed_version = "00.008.001";
    std::vector<std::string> installs;
    Updater::Options o;
    o.state_dir = state;
    o.current_version = "0.8.2";
    o.release_url = "release";
    o.loader = "127.0.0.1:9";
    o.get = [&](const std::string& url, std::size_t) -> Result<std::vector<std::uint8_t>> {
        std::string body = url == "release" ? R"({"tag_name":"v0.8.2","assets":[
            {"name":"alembic-app-v0.8.2.ffpkg","browser_download_url":"image","size":5},
            {"name":"alembic-app-v0.8.2.pkg","browser_download_url":"pkg","size":11},
            {"name":"alembic-v0.8.2.elf","browser_download_url":"elf","size":1},
            {"name":"SHA256SUMS","browser_download_url":"sums","size":1}]})"
                       : url == "sums" ? sums : url == "pkg" ? package : url == "image" ? "image" : "";
        return std::vector<std::uint8_t>(body.begin(), body.end());
    };
    o.smp_rescan = [&] { ++rescans; };
    o.scan_dirs = [&] { return std::vector<std::string>{homebrew}; };
    o.game_info = [](const std::string& path, std::string* id, std::string* version) {
        *id = path.find("PPSA99594") != std::string::npos ? kAppTitleId : "PPSA00001";
        *version = "00.008.000";
        return true;
    };
    o.app_quiet = [] { return 100.0; }; // quiet, yet still mounted (suspended)
    o.installed_app = [&](std::string* v) {
        std::lock_guard<std::mutex> lock(m);
        *v = installed_version;
        return true;
    };
    o.app_running = [&] { return running.load(); };
    o.install_package = [&](const std::string& p) -> Status {
        std::lock_guard<std::mutex> lock(m);
        installs.push_back(p);
        return {};
    };
    Updater u(std::move(o));
    auto idle = [&] {
        for (int i = 0; i < 200 && u.status()["state"].str() != "idle"; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };
    u.check();
    idle();
    JsonValue st = u.status();
    CHECK(st["app"]["kind"].str() == "package");
    CHECK(st["app"]["image"].boolean()); // older apps offer the update
    CHECK(st["app"]["version"].str() == "0.8.1");
    CHECK(st["app"]["in_release"].boolean());
    CHECK(!st["app"]["current"].boolean());

    REQUIRE_OK(u.install_app());
    idle();
    CHECK(u.status()["app_pending"].boolean());
    const std::string pkg = state + "/update/alembic-app-0.8.2.pkg";
    CHECK(path_exists(pkg));
    CHECK(!path_exists(state + "/update/app-pending.json")); // never the image swap's marker
    u.tick(); // mounted: nothing yet
    {
        std::lock_guard<std::mutex> lock(m);
        CHECK(installs.empty());
    }
    CHECK(path_exists(homebrew + "/PPSA99594"));
    running = false;
    u.tick();
    {
        std::lock_guard<std::mutex> lock(m);
        CHECK(installs.size() == 1 && installs[0] == pkg);
    }
    CHECK(!path_exists(homebrew + "/PPSA99594"));
    CHECK(path_exists(homebrew + "/.PPSA99594"));
    CHECK(path_exists(homebrew + "/some-game.ffpkg"));
    CHECK_EQ(rescans.load(), 1);
    u.tick(); // queued, not yet installed: the download stays, no second install
    CHECK(path_exists(pkg));
    {
        std::lock_guard<std::mutex> lock(m);
        CHECK(installs.size() == 1);
        installed_version = "00.008.002";
    }
    u.tick();
    CHECK(!path_exists(pkg));
    CHECK(!u.status()["app_pending"].boolean());
    CHECK(u.status()["app"]["current"].boolean());

    // A download that does not match SHA256SUMS leaves nothing behind.
    {
        std::lock_guard<std::mutex> lock(m);
        installed_version = "00.008.001";
    }
    package = "tampered";
    u.check();
    idle();
    REQUIRE_OK(u.install_app());
    idle();
    CHECK(!u.status()["error"].str().empty());
    CHECK(!u.status()["app_pending"].boolean());
    CHECK(!path_exists(pkg));
}

TEST_CASE(update_recognises_and_renames_payloads) {
    using namespace alembic::engine::update;
    auto bytes = [](const std::string& s) { return Bytes(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); };
    // The bare prefix (the updater's own code) comes first in a real engine.
    std::string elf = std::string("\x7f" "ELF") + "ALEMBIC_PAYLOAD_VERSION:" + std::string(100, '\0') + "ALEMBIC_PAYLOAD_VERSION:0.2.3" + std::string(4, '\0');
    PayloadId id = identify(bytes(elf));
    CHECK(id.alembic);
    CHECK(id.version == "0.2.3");
    CHECK(!identify(bytes(std::string("\x7f" "ELF") + "something else")).alembic);
    CHECK(!identify(bytes("ALEMBIC_PAYLOAD_VERSION:0.2.3")).alembic); // not an ELF
    std::string old = std::string("\x7f" "ELF") + "Alembic engine  ... Alembic is ready";
    CHECK(identify(bytes(old)).alembic);
    CHECK(identify(bytes(old)).version.empty());

    CHECK(renamed("alembic-v0.2.2.elf", "0.2.2", "0.2.3") == "alembic-v0.2.3.elf");
    CHECK(renamed("alembic.elf", "0.2.2", "0.2.3") == "alembic.elf");
    CHECK(renamed("alembic-v0.2.2.elf", "", "0.2.3") == "alembic-v0.2.2.elf");
    int n = 0;
    CHECK(replace_all("a-x-a", "a", "bb", &n) == "bb-x-bb");
    CHECK_EQ(n, 2);

    // A Payload Manager slot (renamed, meta.json fixed), an autoloader folder
    // (name kept), and an unrelated payload (left alone).
    std::string root = test::make_temp_dir();
    std::string slot = root + "/pldmgr/payloads/local/alembic", auto_dir = root + "/ps5_autoloader";
    REQUIRE_OK(make_parent_directories(slot + "/x"));
    REQUIRE_OK(make_parent_directories(auto_dir + "/x"));
    std::string v2 = std::string("\x7f" "ELF") + "ALEMBIC_PAYLOAD_VERSION:0.2.2";
    test::write_file(slot + "/alembic-v0.2.2.elf", std::vector<std::uint8_t>(v2.begin(), v2.end()));
    std::string meta = "{\n  \"schema\": 2,\n  \"payload_path\": \"" + slot + "/alembic-v0.2.2.elf\",\n  \"filename\": \"alembic-v0.2.2.elf\",\n  \"later\": [1]\n}\n";
    test::write_file(slot + "/meta.json", std::vector<std::uint8_t>(meta.begin(), meta.end()));
    test::write_file(auto_dir + "/alembic-v0.2.2.elf", std::vector<std::uint8_t>(v2.begin(), v2.end()));
    std::string other = std::string("\x7f" "ELF") + "kstuff";
    test::write_file(auto_dir + "/kstuff.elf", std::vector<std::uint8_t>(other.begin(), other.end()));
    test::write_file(auto_dir + "/autoload.txt", {'a'});

    std::vector<Found> found = find_payloads({root + "/pldmgr", auto_dir}, 3, "0.2.3");
    CHECK_EQ(found.size(), 2u);
    if (found.size() != 2) return;
    const Found* in_slot = found[0].loader == "Payload Manager" ? &found[0] : &found[1];
    const Found* in_auto = in_slot == &found[0] ? &found[1] : &found[0];
    CHECK(in_slot->version == "0.2.2");
    CHECK(in_slot->rename_to == "alembic-v0.2.3.elf");
    CHECK(in_auto->loader == "autoloader");
    CHECK(in_auto->rename_to.empty());

    std::string v3 = elf;
    REQUIRE_OK(replace_payload(*in_slot, v3));
    REQUIRE_OK(replace_payload(*in_auto, v3));
    CHECK(!path_exists(slot + "/alembic-v0.2.2.elf"));
    auto moved = read_text(slot + "/alembic-v0.2.3.elf");
    REQUIRE_OK(moved);
    CHECK(*moved == v3);
    auto fixed = read_text(slot + "/meta.json");
    REQUIRE_OK(fixed);
    CHECK(*fixed == replace_all(meta, "alembic-v0.2.2.elf", "alembic-v0.2.3.elf"));
    auto kept = read_text(auto_dir + "/alembic-v0.2.2.elf");
    REQUIRE_OK(kept);
    CHECK(*kept == v3);
    auto untouched = read_text(auto_dir + "/kstuff.elf");
    REQUIRE_OK(untouched);
    CHECK(*untouched == other);
    // Both are 0.2.3 now: nothing left to update.
    CHECK(find_payloads({root + "/pldmgr", auto_dir}, 3, "0.2.3").empty());
}

// Packages served to the console's installer (pkg_sources.hpp): ranges,
// HEAD, refusals, and the record of what was asked for.
#include "pkg_sources.hpp"

TEST_CASE(pkg_sources_serve_ranges) {
    std::string dir = test::make_temp_dir();
    std::vector<std::uint8_t> data(3 * 1024 * 1024 + 7);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 131 + (i >> 9));
    test::write_file(dir + "/game.pkg", data);
    auto token = pkg_sources::add(dir + "/game.pkg");
    REQUIRE_OK(token);
    auto get = [&](const std::string& method, const std::string& range, const std::string& peer = "127.0.0.1",
                   const std::string& name = "") {
        HttpRequest r;
        r.method = method;
        r.path = "/pkg-source/" + (name.empty() ? *token : name) + ".pkg";
        r.peer = peer;
        if (!range.empty()) r.headers["range"] = range;
        return pkg_sources::serve(r);
    };
    auto bytes = [&](const HttpResponse& r) {
        std::vector<std::uint8_t> out(static_cast<std::size_t>(r.stream_length));
        if (r.stream && !out.empty()) (void)r.stream->read_at(r.stream_offset, MutableBytes(out.data(), out.size()));
        return out;
    };
    auto whole = get("GET", "");
    CHECK(whole.status == 200 && whole.stream_length == data.size() && bytes(whole) == data);
    auto head = get("HEAD", "");
    CHECK(head.status == 200 && head.stream_length == data.size());
    auto mid = get("GET", "bytes=1000-1999");
    CHECK(mid.status == 206 && mid.headers["Content-Range"] == "bytes 1000-1999/" + std::to_string(data.size()));
    CHECK(bytes(mid) == std::vector<std::uint8_t>(data.begin() + 1000, data.begin() + 2000));
    auto open_end = get("GET", "bytes=3145000-");
    CHECK(open_end.status == 206 && open_end.stream_length == data.size() - 3145000);
    auto tail = get("GET", "bytes=-100");
    CHECK(tail.status == 206 && tail.stream_offset == data.size() - 100 && tail.stream_length == 100);
    auto past = get("GET", "bytes=999999999-");
    CHECK(past.status == 416);
    CHECK(get("GET", "", "192.168.1.5").status == 403); // only this console
    CHECK(get("GET", "", "127.0.0.1", "0123").status == 404);
    // The record of what the installer asked for.
    JsonValue report = pkg_sources::report();
    bool found = false;
    for (const JsonValue& s : report.items())
        if (s["token"].str() == *token) {
            found = true;
            CHECK(s["requests"].integer() == 6); // the refused two never reach a source
            CHECK(s["log"].items().size() == 6);
            CHECK(s["highest_end"].integer() == static_cast<std::int64_t>(data.size()));
        }
    CHECK(found);
}

// The game's icon for the installer's download item: beside a package's
// token, or under one of its own; only to this console.
TEST_CASE(pkg_sources_serve_icons) {
    const std::vector<std::uint8_t> png = {0x89, 'P', 'N', 'G', 13, 10, 26, 10, 1, 2, 3};
    std::string own = pkg_sources::add_icon(png);
    CHECK_EQ(own.size(), std::size_t(32));
    std::string beside = pkg_sources::add_icon(png, "feedfacefeedfacefeedfacefeedface");
    CHECK(beside == "feedfacefeedfacefeedfacefeedface");
    auto get = [](const std::string& name, const std::string& peer = "127.0.0.1") {
        HttpRequest r;
        r.method = "GET";
        r.path = "/pkg-source/" + name + ".png";
        r.peer = peer;
        return pkg_sources::serve(r);
    };
    auto a = get(own);
    CHECK(a.status == 200 && a.content_type == "image/png" && a.body == std::string(png.begin(), png.end()));
    CHECK(get(beside).status == 200);
    CHECK(get(own, "192.168.1.5").status == 403);
    CHECK(get("0123").status == 404);
    // Only the last 16 are kept.
    for (int i = 0; i < 16; ++i) pkg_sources::add_icon(png);
    CHECK(get(own).status == 404);
}

// The PFS window as the installer uses it: two ranges in flight, in order,
// read while a slower build fills a window much smaller than the whole.
TEST_CASE(engine_pfs_window_streams_in_order) {
    constexpr std::uint64_t kLength = 9u << 20;
    auto byte_at = [](std::uint64_t i) { return static_cast<std::uint8_t>((i * 2654435761u) >> 13); };
    auto window = std::make_shared<PfsWindow>(kLength, 1u << 20, 1u << 20);
    std::thread producer([&] {
        std::vector<std::uint8_t> piece(100000);
        Status s;
        for (std::uint64_t at = 0; at < kLength && s.ok(); at += piece.size()) {
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), kLength - at));
            for (std::size_t k = 0; k < n; ++k) piece[k] = byte_at(at + k);
            s = window->write(Bytes(piece.data(), n));
        }
        window->finish(s);
    });
    // Ranges of 768 KiB, two at a time, each read in 64 KiB pieces.
    constexpr std::uint64_t kRange = 768u << 10;
    std::atomic<int> bad{0};
    for (std::uint64_t start = 0; start < kLength; start += 2 * kRange) {
        std::vector<std::thread> readers;
        for (std::uint64_t r = start; r < std::min(kLength, start + 2 * kRange); r += kRange)
            readers.emplace_back([&, r] {
                std::vector<std::uint8_t> buf(64u << 10);
                for (std::uint64_t at = r; at < std::min(kLength, r + kRange); at += buf.size()) {
                    const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), kLength - at));
                    if (!window->read(at, MutableBytes(buf.data(), n)).ok()) { ++bad; return; }
                    for (std::size_t k = 0; k < n; ++k)
                        if (buf[k] != byte_at(at + k)) { ++bad; return; }
                }
            });
        for (auto& t : readers) t.join();
    }
    producer.join();
    CHECK_EQ(bad.load(), 0);
    CHECK_EQ(window->made(), kLength);
    // Long gone: the start was let go to make room.
    std::uint8_t one[1];
    CHECK(!window->read(0, MutableBytes(one, 1)).ok());

    // Cancelled: a waiting build and a waiting read both return.
    auto stuck = std::make_shared<PfsWindow>(4u << 20, 1u << 20, 1u << 20);
    std::thread writer([&] {
        std::vector<std::uint8_t> big(3u << 20, 1);
        CHECK(!stuck->write(big).ok()); // more than the window: waits for readers that never come
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stuck->cancel("stopped");
    writer.join();
    CHECK(!stuck->read((4u << 20) - 1, MutableBytes(one, 1)).ok());
}

// The installer reads several ranges at once; one fell behind (its response
// broke off) and came back for the rest after the others had moved on by
// more than `behind`. A live cursor keeps what it goes on from; one that
// never comes back stops holding the window after `pin`.
TEST_CASE(engine_pfs_window_keeps_a_range_that_fell_behind) {
    constexpr std::uint64_t kLength = 12u << 20, kRange = 768u << 10;
    auto byte_at = [](std::uint64_t i) { return static_cast<std::uint8_t>((i * 2654435761u) >> 13); };
    auto window = std::make_shared<PfsWindow>(kLength, 2u << 20, 2u << 20, std::chrono::seconds(2));
    std::thread producer([&] {
        std::vector<std::uint8_t> piece(100000);
        Status s;
        for (std::uint64_t at = 0; at < kLength && s.ok(); at += piece.size()) {
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), kLength - at));
            for (std::size_t k = 0; k < n; ++k) piece[k] = byte_at(at + k);
            s = window->write(Bytes(piece.data(), n));
        }
        window->finish(s);
    });
    std::atomic<int> bad{0};
    auto read_range = [&](std::uint64_t from, std::uint64_t to) {
        std::vector<std::uint8_t> buf(64u << 10);
        for (std::uint64_t at = from; at < to; at += buf.size()) {
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), to - at));
            if (!window->read(at, MutableBytes(buf.data(), n)).ok()) return ++bad, false;
            for (std::size_t k = 0; k < n; ++k)
                if (buf[k] != byte_at(at + k)) return ++bad, false;
        }
        return true;
    };
    // Range A breaks off after 128 KiB; B, C and D are read whole: the
    // furthest read is then 3 MiB, more than `behind` past A's break.
    CHECK(read_range(0, 128u << 10));
    for (std::uint64_t r = kRange; r < 4 * kRange; r += kRange) CHECK(read_range(r, r + kRange));
    // A's retry gets the rest of it, from before where it was read up to: what
    // was read past what the installer received was lost with the connection.
    CHECK(read_range(64u << 10, kRange));
    // On to the end, one range at a time; E breaks off and never comes back.
    CHECK(read_range(4 * kRange, 4 * kRange + (64u << 10)));
    for (std::uint64_t r = 5 * kRange; r < kLength; r += kRange) CHECK(read_range(r, std::min(kLength, r + kRange)));
    producer.join();
    CHECK_EQ(bad.load(), 0);
    CHECK_EQ(window->made(), kLength);
    // E's data went once its pin ran out (the build went on to the end).
    std::uint8_t one[1];
    CHECK(!window->read(4 * kRange + (64u << 10), MutableBytes(one, 1)).ok());
}
