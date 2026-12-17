#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Lists the texts the engine page translates, and checks the i18n.<code>.json files against them:
#   tools/i18n_keys.py          -> every key, one per line
#   tools/i18n_keys.py --check  -> missing or unused keys and {placeholder} mismatches per language
import json, re, sys
from pathlib import Path

web = Path(__file__).resolve().parent.parent / "src/engine/web"
# The page's sources: the HTML shell and everything under src/.
page = "\n".join(f.read_text() for f in [web / "index.html"] + sorted(p for p in (web / "src").rglob("*") if p.suffix in (".ts", ".tsx", ".js")))

keys = set(re.findall(r'\bt\("((?:[^"\\]|\\.)*)"', page))
keys |= set(re.findall(r'data-i18n(?:-title)?="([^"]*)"', page))
keys |= {k for pair in re.findall(r'plural\([^,]+, "([^"]+)", "([^"]+)"\)', page) for k in pair}
# templates chosen inside t(a ? "..." : "...")
# (not the text between two JSX attributes: no text has <, > or =)
keys |= {k for k in re.findall(r'"([^"\n\\]*\{\w+\}[^"\n\\]*)"', page) if k == k.strip() and not re.search(r'[<>=]', k)}
# Texts that reach t() through a variable: list tables in the page and what the engine sends.
keys |= set(re.findall(r'hint: "([^"]+)"', page))                            # FORMATS
keys |= set(re.findall(r'\{ value: [0-9.]+, label: "([^"]+)" \}', page))     # SCALES
dep_state = page[page.index("const DEP_STATE"):]
keys |= {m for pair in re.findall(r'\["(\w+)", "([^"]+)"\]', dep_state[:dep_state.index(";")]) for m in pair[1:]}
image_state = page[page.index("const IMAGE_STATE"):]                         # the Images tab's pills
keys |= {m for pair in re.findall(r'\["(\w+)", "([^"]+)"\]', image_state[:image_state.index(";")]) for m in pair[1:]}
ENGINE = [
    # job states and stages
    "queued", "running", "done", "failed", "cancelled", "interrupted", "paused",
    "Starting", "Done", "Paused", "Pausing", "Continues from its checkpoint", "Continues when the engine starts",
    "Paused; starts over when resumed", "Building exFAT", "Building the inner image", "Checking the package", "Checking the package (on the other engine)",
    "Writing the package", "Hashing the package", "Choosing LZ4 profile", "Comparing", "Compressing PFSC", "Compressing", "Packing dump", "Copying image", "Copying",
    "Decoding PFSC", "Deleting the source", "Decrypting executables", "Downloading components", "Waiting for the game to start", "Waiting for a game to start",
    "Game closed: continues at its next launch", "Game closed: starts over at its next launch", "Extracting", "Handing it to the system installer", "Opening the game", "Waiting for the other engine", "Sending the package (the other engine installs it)", "Checking the game's files", "Planning the install", "Hashing for the installer", "Installing (the console reads the package)", "LZ4 pass 1",
    "LZ4 planning", "zstd pass 1", "Measuring", "Checking eboot.bin", "Writing the emulator", "Verifying LZ4 packs", "Verifying", "Writing PFS image", "Writing UFS2 image", "Reading the game's strings",
    # job steps (job_steps.cpp)
    "Wait for the game", "Check the package", "Decrypt executables", "Re-encode pictures", "Pack assets", "Compress",
    "Check the packs", "Install", "Hide the source", "Compare", "Compare with the source", "Delete the package",
    "Delete the source", "Copy", "Move", "Add the AMPR emulator", "Write the folder", "Build the package", "Write the image", "Send the package", "Check the names' letter case",
    # how a conversion was done
    "LZ4-packed and {rest}", "LZ4-unpacked and {rest}", "zstd-packed and {rest}", "zstd-unpacked and {rest}", "added the AMPR emulator and {rest}", "left out the AMPR emulator and {rest}",
    "fake-signed the executables and {rest}", "Checking executables",
    "made the home-screen pictures BC1 and {rest}", "Re-encoding pictures", "merged the update and {rest}",
    "added the AMPR emulator to the game folder", "added the AMPR emulator as a ShadowMount+ backport",
    "replaced the AMPR emulator in the game folder", "replaced the AMPR emulator through a ShadowMount+ backport",
    "nothing to do: the emulator is already in place",
    "built a debug package from the file tree", "built a PS4 package from the file tree", "built a package from the game as the console's installer read it (no package file)", "built a package from the game while another engine installed it", "built a package from the game on another engine as the console's installer read it (no package file)", "built a new exFAT image from the file tree",
    "built a new exFAT image from the file tree and compressed it", "built a new exFAT image from the folder and compressed it",
    "built a new PFS image from the file tree", "built a new UFS2 image from the file tree", "extracted the file tree",
    "unwrapped the exFAT image unchanged", "unwrapped the PFS image unchanged", "unwrapped the UFS2 image unchanged",
    "another queued job uses it",
    # components (deps.cpp)
    "AMPR emulator (ampr_emu)", "AMPR emulator (ampr-emu-ng)", "FPKG key files", "Licence and PS4 package keys",
    "The debug licence key, for packages of games that have no licence (without one, the title shows a lock), and the keys a PS4 fake package is built with (Sony's public package keys, the fake image key's modulus). Needed for PKG output.",
    "A rewrite of ampr_emu that reads faster and uses less memory; reads the same LZ4 packs and its own zstd packs. Conversions add the AMPR emulator marked “in use”. ShadowMount+ swaps a game's libSceAmpr.sprx for the one in its emulators folder while “update emulators” is on: turn that off if a game should keep this one.",
    "Stands in for the console's APR file reader (fakelib/libSceAmpr.sprx), so games that use it start from an image or folder; also reads LZ4 packs. Added to such games when converting, or to an existing game.",
    "The public RSA-3072 moduli a debug FPKG is built with (passcode key wraps, image key wrap, metadata header). Needed for PKG output.",
    # shortcut status (main.cpp), the simple ones
    "not tried", "registering…", "registered", "registered earlier", "removed", "turned off in Settings", "not available",
    # place names (platform_ps5.cpp)
    "Internal storage", "Internal", "USB {n}", "Extended {n}", "Extended storage {n}",
]
keys |= set(ENGINE)
# The engine's notifications (l10n::t in main.cpp) and the messages it sends (the patterns in i18n.messages.json).
engine_src = (web.parent / "main.cpp").read_text()
keys |= set(re.findall(r'l10n::t\(\s*"((?:[^"\\]|\\.)*)"', engine_src))
keys |= set(re.findall(r'\? "((?:[^"\\]|\\.)*\{name\})"', engine_src))  # l10n::t(a ? "Copied {name}" : ...)
# Pairing's notifications go through its own t() (pairing.cpp).
keys |= set(re.findall(r'\bt\(\s*"((?:[^"\\]|\\.)*)"', (web.parent / "pairing.cpp").read_text()))
# The console app (app/src/app and its main.cpp): t("...") and plural(n, "...", "...") in C++,
# with split literals joined and \xHH escapes decoded.
def _cpp_text(lit):
    return re.sub(rb"\\x([0-9A-Fa-f]{2})", lambda m: bytes([int(m.group(1), 16)]), lit.encode()).decode("utf-8")
app_dir = web.parent.parent.parent / "app/src"
app_src = "\n".join(f.read_text() for f in sorted((app_dir / "app").glob("*.cpp")) + [app_dir / "main.cpp"])
app_src = re.sub(r'"\s+"', "", app_src)
app_keys = set(re.findall(r'\bt\(\s*"((?:[^"\\]|\\.)*)"', app_src))
app_keys |= {k for pair in re.findall(r'plural\([^,]+, "([^"]+)", "([^"]+)"\)', app_src) for k in pair}
app_keys |= set(re.findall(r'\{"\w+", "[^"]+", "([^"]* [^"]*)"\}', app_src))  # the Convert formats
keys |= {_cpp_text(k).replace('\\"', '"') for k in app_keys}
# One file per language (i18n.<code>.json) and the engine's message patterns
# (i18n.messages.json). A key written twice in a file is a problem too.
repeated = []
def _pairs(path):
    def hook(pairs):
        seen = set()
        for k, _ in pairs:
            if k in seen: repeated.append(f"{path.name}: {k!r} is there twice")
            seen.add(k)
        return dict(pairs)
    return json.loads(path.read_text(), object_pairs_hook=hook)
patterns = _pairs(web / "i18n.messages.json")
tables = {p.name[len("i18n."):-len(".json")]: _pairs(p) for p in sorted(web.glob("i18n.*.json")) if p.name != "i18n.messages.json"}
keys |= set(patterns)
keys = sorted(k.encode().decode("unicode_escape") if "\\" in k else k for k in keys)

if "--check" not in sys.argv:
    print("\n".join(keys)); sys.exit(0)

ph = lambda s: sorted(re.findall(r"\{(\w+)\}", s))
bad = len(repeated)
for r in repeated: print(r)
for lang, table in tables.items():
    missing = [k for k in keys if k not in table]
    unused = [k for k in table if k not in keys]
    # A plural's extra forms (Russian: "few|many", "one|few|many") each keep the placeholders.
    wrong = [k for k in keys if k in table and any(ph(k) != ph(part) for part in table[k].split("|"))]
    for k in missing: print(f"{lang}: missing {k!r}")
    for k in unused: print(f"{lang}: unused {k!r}")
    for k in wrong: print(f"{lang}: placeholders differ in {k!r}: {table[k]!r}")
    bad += len(missing) + len(unused) + len(wrong)
print(f"{len(keys)} keys, {len(tables)} languages, {bad} problems")
sys.exit(1 if bad else 0)
