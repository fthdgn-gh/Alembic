# Third-party notices

Alembic is licensed under the GNU General Public License v3.0 or later
(`LICENSE`). Parts of it are ported from, or follow, the projects below.
Ported files say where they come from in their header comment.

## Code ported from other projects

| Project | License | What Alembic uses |
| --- | --- | --- |
| [pearlxcore/PS5PKGTool](https://github.com/pearlxcore/PS5PKGTool) | GPL-3.0 | exFAT image writer and reader, PFSC codec, FFPFSC image, AMPR index (`src/core/exfat_*.cpp`, `pfsc.cpp`, `ffpfsc.cpp`, `ampr.cpp`); the exFAT up-case table in `src/core/data/exfat_upcase_table.inc` |
| [pearlxcore/ProsperoPkgTool](https://github.com/pearlxcore/ProsperoPkgTool) | MIT (notice below) | FPKG reading: package header/CNT parsing, key derivation, outer PFS reading; FPKG writing, including the Kraken encoder (`src/core/kraken_encode.cpp`) and fake-signing of a package's raw ELF modules (`fself::make_prospero_fself` in `src/core/fself.cpp`, from `Content/ProsperoSelfBuilder.cs` and `FakeSignInnerModules`) |
| [SvenGDK/UFS2Tool](https://github.com/SvenGDK/UFS2Tool), as shipped in PS5PKGTool | BSD-2-Clause (notice below) | UFS2 reader (`src/core/ufs2.cpp`): superblock field offsets and validation rules; UFS2 writer (`src/core/ufs2_image.cpp`), ported from `Ufs2ImageCreator.cs` and `Ufs2Operations.CreateFromDirectoryAsync` |
| [drakmor/ampr_emu](https://github.com/drakmor/ampr_emu) | GPL-3.0 | AMPRIDX3 hashing, sorting and exclusion rules (`ampr::Scheme::ampr_emu`), following `tools/build_ampr_index.py` and `src/ampr_emu_index.cpp`; LZ4 asset packs (AMPRPAK4/AMPRDAT3/AMPRCRC1/AMPRCFG1 format, packer, verifier) in `src/core/lz4pack_*.cpp`, ported from `tools/ampr_pack.py` and `tools/ampr_pack_format.py` |
| [theghostonline/PS5-LZ4-Compression](https://github.com/theghostonline/PS5-LZ4-Compression) | GPL-3.0-or-later | the automatic LZ4 pack profile, its safety list, the keep-on-disk list and the runtime cache budget (`lz4pack::automatic_profile`, `src/core/lz4pack_build.cpp`), from `src/ampr_pack_profile.c` and `src/ampr_pack.c` only (not its `src/pfs_*` code); how bundled profiles are matched to a game and how a TOML profile is applied (`src/core/lz4pack_profile.cpp`, from `src/lzc_api.c` and `src/ampr_pack_profile.c`); the TOML subset `src/core/toml.cpp` reads (from `src/ampr_pack_toml.c`) |
| [PSBrew/MkPFS](https://github.com/PSBrew/MkPFS) | GPL-3.0 | the PFS (.ffpfs) writer `src/core/pfs_image.cpp`, ported from `mkpfs/pfs.py` (`build_pfs` unsigned/uncompressed path, `scan_source_tree`, `make_fpt_and_collision_blob`, `_pack_pfs_header_block`, `build_inode_block_sig_s64`, `Inode.to_bytes`, `Dirent.to_bytes`); the reader follows the same layout |
| [maxton/LibOrbisPkg](https://github.com/maxton/LibOrbisPkg) at `6434772` | LGPL-3.0 (note below) | PS4 package writing (`src/core/fpkg_ps4_*.cpp`), ported from `PKG/PkgBuilder.cs`, `PKG/PkgWriter.cs`, `PKG/Pkg.cs`, `PKG/Entry.cs`, `PFS/PFSBuilder.cs`, `PFS/PfsStructs.cs`, `PFS/FlatPathTable.cs`, `PFS/PFSCWriter.cs`, `Rif/*.cs`, `PlayGo/ChunkDat.cs`, `PlayGo/Manifest.cs`, `Util/Crypto.cs` (keystone, key wraps), `GP4/Gp4Creator.cs` (what a rebuilt project keeps); the `param.sfo` writer (`src/core/sfo.cpp`, from `SFO/ParamSfo.cs`). PS4 package reading follows the same formats |
| [drakmor/ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) at `1.7beta8` | GPL-3.0 | reading an executable's process parameters (`ffpfsc::executable_process_param_version`, from `src/sm_pkg.c` `read_executable_sdk`; Alembic also accepts the fake-signed SELF magic) and the title-ID rule for PS4/PS5 (from `src/sm_api_service.c` `game_platform_name`) |
| [quer3q/ps5-dump-forge](https://github.com/quer3q/ps5-dump-forge) at v0.5.4 (`70b4884`) | GPL-3.0 | zstd asset packs (`src/core/zstdpack_*.cpp`): the AMPRZPK1/AMPRZDT1 encoder and validating decoder from `crates/ps5-dump-forge-zstd/src/{lib,index,volume}.rs`; the pack writer (chunk frames, file order, volume roll-over) from `writer.rs`; which files are packed from `crates/ps5-dump-forge-lz4/src/rules.rs` (`always_loose`, `select_everything`) and `crates/ps5-dump-forge-core/src/zstd_pack.rs`; fake-signing (`src/core/fself.cpp`: which executables, the SELF planned from the headers and made as it is read, `ampr_emu.index` sizes) from `crates/ps5-dump-forge-core/src/fself.rs` |
| [quer3q/ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng) | GPL-3.0 | the zstd pack layout as `docs/zstd-format.md` describes it, and the checks its runtime makes on a chunk's frame (`crates/ampr-codec/src/zstd.rs`, `decode_zstd`), in `zstdpack::Decoder`; the fake-signed SELF layout of `tools/make_fself.py --ptype fake` in `src/core/fself.cpp` |
| [ps5-payload-dev/ftpsrv](https://github.com/ps5-payload-dev/ftpsrv) | GPL-3.0 | turning an encrypted SELF back into its ELF: the SELF layout parsing and ELF assembly (`src/core/self_extract.cpp`, from `self.c`), and the PS5 self-pager segment decryptor with its per-firmware pager-table offsets (`src/engine/selfdump_ps5.cpp`, from `self-prospero.c`, itself derived from idlesauce/ps5-self-pager) |
| [EchoStretch/ps5-app-dumper](https://github.com/EchoStretch/ps5-app-dumper) | GPL-3.0-or-later (per-file notices) | the SELF layout a dumped game's executables get (`fself::Style::elf2fself` in `src/core/fself.cpp`, from `source/elf2fself.c`); checked against it by `tools/fself-oracle` |
| [SadykovIV/PS4pkg_to_ffpfsc](https://github.com/SadykovIV/PS4pkg_to_ffpfsc) at `e9713b5` | GPL-3.0 | the `sce_sys/param.json` a PS4 game's images get (`sfo::ps4_param_json` in `src/core/sfo.cpp`), ported from `tools/ps4ffpsc/ps4ffpsc/sfo.py` (`build_param_json`, `choose_title`, the TITLE_NN locale order) |
| [SvenGDK/LibProsperoPKG](https://github.com/SvenGDK/LibProsperoPKG) at `748eabf` | GPL-3.0 | a PS5 game's `sce_sys/keystone` made from the passcode (`fpkg::ps4::create_keystone_ps5` in `src/core/fpkg_ps4_keys.cpp`), from `Util/Crypto.cs` `CreateKeystone`; its two keys are read from that commit's `Util/Keys.cs`, downloaded and checked by SHA-256, never part of Alembic |
| [TweetNaCl](https://tweetnacl.cr.yp.to) (Bernstein, Janssen, Lange, Schwabe et al.) | public domain | X25519 for pairing engines (`src/engine/keys.cpp`): the field arithmetic and ladder of `crypto_scalarmult` |
| .NET runtime (`string.ToLowerInvariant`) | MIT | the lower-case mapping in `src/core/data/lowercase_table.inc`, generated from .NET 10 |

## Bundled source code

| Project | License | Where |
| --- | --- | --- |
| [zlib](https://zlib.net) 1.3.1 (release tarball, SHA-256 `9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23`) | zlib (`third_party/zlib/LICENSE`) | `third_party/zlib/`: the library sources needed for deflate/inflate, unchanged; built for the PS5 (the payload SDK has no zlib), or on a PC with `-DALEMBIC_BUNDLED_ZLIB=ON` |
| [lz4/lz4](https://github.com/lz4/lz4) v1.10.0 (tag commit `ebb370ca`) | BSD-2-Clause (notice below) | `third_party/lz4/`: `lz4.c`, `lz4.h`, `lz4hc.c`, `lz4hc.h`, `xxhash.c`, `xxhash.h`, unchanged |
| [facebook/zstd](https://github.com/facebook/zstd) v1.5.7 (release tarball, SHA-256 `eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3`) | BSD-3-Clause OR GPL-2.0-only; used under BSD-3-Clause (notice below) | `third_party/zstd/`: `lib/`'s `zstd.h`, `zstd_errors.h`, `common/`, `compress/`, `decompress/`, unchanged (without the x86-64 assembly decoder); zstd asset packs (see `third_party/zstd/UPSTREAM.md`) |
| [Mbed-TLS/mbedtls](https://github.com/Mbed-TLS/mbedtls) 3.6.7 LTS (release tarball, SHA-256 `a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6`) | Apache-2.0 OR GPL-2.0-or-later; used under Apache-2.0 (`third_party/mbedtls/LICENSE`) | `third_party/mbedtls/`: `include/` and `library/`, unchanged, configured by Alembic's `alembic_config.h`; TLS for FTPS and HTTPS WebDAV (`src/engine/tls.cpp`) on every platform |
| [SQLite](https://www.sqlite.org) 3.54.1 (amalgamation zip, SHA3-256 `92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30`) | Public domain (https://www.sqlite.org/copyright.html) | `third_party/sqlite/`: `sqlite3.c`, `sqlite3.h`, unchanged; only in the experiments build (`-DALEMBIC_EXPERIMENTS=ON`), never in release payloads |

## Bundled into the engine's web page

The page (`src/engine/web`) is bundled by esbuild into one HTML file that is
embedded in the engine, so these libraries ship inside `alembic.elf` and
`alembic-engine`. Versions are pinned in `src/engine/web/package-lock.json`.

| Project | License | What Alembic uses |
| --- | --- | --- |
| [Preact](https://github.com/preactjs/preact) 10.29.8 | MIT (notice below) | the page's components and rendering |
| [@preact/signals](https://github.com/preactjs/signals) 2.11.3 and @preact/signals-core 1.14.4 | MIT (notice below) | the page's shared state |

## PS5 build

| Project | License | What Alembic uses |
| --- | --- | --- |
| [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) v0.44 | GPL-3.0-or-later | the toolchain, libc and libc++ the engine payload (`alembic.elf`) is built and linked with; the notification call follows its `samples/notify` |
| [drakmor/ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) | GPL-3.0 | HTTPS downloads with `libSceHttp`/`libSceSsl` (from `src/sm_ampr_updater.c`) and its public CA certificates for GitHub (`src/engine/github_ca.inc`, from `src/sm_ampr_ca.inc`); notifications with the app's own icon, a PNG in `/user/data` named by a `Url` icon (from `src/sm_log.c`); ptrace with the debugger auth ID and all capabilities around each call, for `/api/process?stacks=` (from `src/sm_shellcore_remote.c` `privileged_ptrace`) |
| [ps5-payload-dev/shsrv](https://github.com/ps5-payload-dev/shsrv), [owendswang/ps5-web-file-manager](https://github.com/owendswang/ps5-web-file-manager) | GPL-3.0-or-later | installing a `.pkg` with `sceAppInstUtilInstallByPackage` (shsrv `bundles/pkg_install`); a file on the internal drive passed as `/user/data/...`, with its content ID and title (ps5-web-file-manager `src/pkg_installer.c`) |
| [ps5-payload-dev/websrv](https://github.com/ps5-payload-dev/websrv), [owendswang/ps5-web-file-manager](https://github.com/owendswang/ps5-web-file-manager) | GPL-3.0-or-later | the Media-tab shortcut: a stub title in `/user/app` with a `deeplinkUri` param.json, registered with `sceAppInstUtilAppInstallTitleDir` (websrv `src/ps5/sys.c`, ps5-web-file-manager `src/app_installer.c`); category 65536 as in ps5-web-file-manager and [itsPLK/ps5-payload-manager](https://github.com/itsPLK/ps5-payload-manager) |
| [blackbearreloaded/ps5-homebrew-ui](https://github.com/blackbearreloaded/ps5-homebrew-ui) | GPL-3.0-or-later | the web page's Files layout, focus ring and button-hint bar follow its Files and Settings screens; the console app is built on it (below) |
| theghostonline/PS5-LZ4-Compression | GPL-3.0-or-later | keeping the console awake during a job (`sceSystemServicePowerTick`), from `src/lzc_power_guard.c`; the engine/app split and the job/web API idea |

## Console app (`app/`)

The native PS5 app draws the engine's page with ps5-homebrew-ui. Its upstream
repository (and the ps5-opengl and boilerplate repositories) left GitHub in
October 2026; the kit is vendored from the last upstream commit, and the
ps5-opengl SDK comes from copies of its release, accepted only with the
SHA-256 the kit pins.

| Project | License | What Alembic uses |
| --- | --- | --- |
| [blackbearreloaded/ps5-homebrew-ui](https://github.com/blackbearreloaded/ps5-homebrew-ui) at `bbe1905` | GPL-3.0-or-later (`third_party/ps5-homebrew-ui/LICENSE`) | `third_party/ps5-homebrew-ui/`: the renderer, fonts, controller glyphs, input model, sound mixer and the "glass" sound set, the on-screen keyboard and the other components, the PS5 platform layer, and the native toolchain from ps5-native-app-boilerplate (the executable converter, FSELF signing, the clean-room `libc.prx` generator); local changes in its `UPSTREAM.md`. `app/src/main.cpp`, `app/build.sh` and `app/src/host/preview_main.cpp` are adapted from its `src/main.cpp`, `tools/build.sh` and `host/snapshot_main.cpp` |
| Inter, DejaVu Sans Mono (as shipped by ps5-homebrew-ui) | SIL OFL 1.1; Bitstream Vera / DejaVu license (`third_party/ps5-homebrew-ui/third_party/fonts/`) | the app's text, baked into distance-field fonts at build time; the licences ship in the app folder |
| [IBM Plex Sans JP](https://github.com/IBM/plex) Regular and SemiBold, from [google/fonts](https://github.com/google/fonts/tree/main/ofl/ibmplexsansjp) at `2fe1e8c` (SHA-256s pinned in `app/tools/fonts.sh`) | SIL OFL 1.1 | downloaded at build time (never committed) and baked into the app's Japanese distance-field fonts (kana, JIS level 1 kanji and what the Japanese texts use); `IBMPlexSansJP-LICENSE.txt` ships in the app folder |
| [IBM Plex Sans SC](https://github.com/IBM/plex/tree/main/packages/plex-sans-sc) Regular and SemiBold (unhinted TrueType), from [IBM/plex](https://github.com/IBM/plex) at `48e8676` (SHA-256s pinned in `app/tools/fonts.sh`) | SIL OFL 1.1 | downloaded at build time (never committed) and baked into the app's Simplified Chinese distance-field fonts (GB 2312 level 1 hanzi and what the Chinese texts use); `IBMPlexSansSC-LICENSE.txt` ships in the app folder |
| [nothings/stb](https://github.com/nothings/stb) `stb_image.h` v2.30 at `2c980bb` | public domain or MIT | `third_party/stb/`: PNG decoding of game icons in the app, unchanged |
| ps5-opengl SDK 1.0.2 (blackbearreloaded; archive SHA-256 `30d8e51d…`) | GPL-3.0-or-later; Mesa and the other parts under their own licences | downloaded at build time (never committed) and linked into the app's `eboot.bin`; its `LICENSE`, `LICENSES/` and `THIRD_PARTY_NOTICES.md` ship in the app folder |
| [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) v0.42 | GPL-3.0-or-later; libc++ Apache-2.0 WITH LLVM-exception | the toolchain and libc++ the app is built with (the version ps5-homebrew-ui validated on hardware) |
| LLVM compiler-rt builtins 18.1.3 (Ubuntu 24.04 `libclang-rt-18-dev`, SHA-256 pinned in `app/tools/host_env.sh`) | Apache-2.0 WITH LLVM-exception | linked into the app; downloaded only on a Mac, whose clang has no x86-64 Linux builtins |

## Bundled data

| Project | License | Where |
| --- | --- | --- |
| LZ4 pack profiles by danthespal, posted with [MkPFS.CSharp](https://github.com/danthespal/MkPFS.CSharp), as bundled unchanged by PS5-LZ4-Compression (`profiles/`) | GPL-3.0 | `profiles/lz4/*.toml`, unchanged, built into the binary |

## Downloaded on request (not part of Alembic)

The engine's Components page downloads these from their sources, checks each
file's SHA-256 and stores it on the console; they are never in this repository
or in Alembic's binaries.

| File | Source | Note |
| --- | --- | --- |
| `libSceAmpr.sprx` (ampr_emu 0.4.2.1 PackedStdio) | drakmor/ampr_emu release asset | GPL-3.0 |
| `passcode.bin`, `mount_image.bin`, `metadata_modulus.bin` | pearlxcore/ProsperoPkgTool `ProsperoPkgTool/Keys/` at `f2c91cd7a5d8` | public RSA moduli that project ships; it describes them as constants from Sony's publishing tools |
| `Keys.cs` | maxton/LibOrbisPkg `LibOrbisPkg/Util/Keys.cs` at `643477263b26` | the PS4 package keys that project ships (LGPL-3.0): Sony's public package moduli and the fake image key's modulus, read for every PS4 package; the debug RIF key, used only to generate a licence for a game that has none; the keystone keys, used only when a game has no keystone |

## Used for testing only (not part of Alembic builds)

| Project | License | Use |
| --- | --- | --- |
| [SvenGDK/LibProsperoPKG](https://github.com/SvenGDK/LibProsperoPKG) | GPL-3.0 | `tools/pkg-oracle` builds and extracts test packages with it; the release build downloads its `Util/Keys.cs` (pinned) for the app package's keystone |
| pearlxcore/PS5PKGTool, pearlxcore/ProsperoPkgTool, drakmor/ampr_emu | as above | `tools/oracle/compare.sh` compares Alembic's output with theirs |
| [zlib](https://zlib.net) | zlib | linked for PFSC compression and CRC-32 |
| drakmor/ampr_emu `tools/ampr_pack.py` | GPL-3.0 | `tools/lz4-oracle/compare.sh` packs and verifies with it |
| quer3q/ampr-emu-ng `tools/make_fself.py` | GPL-3.0 | `tools/fself-oracle/compare.sh` fake-signs with it and compares |
| quer3q/ps5-dump-forge `ps5-dump-forge` CLI | GPL-3.0 | `tools/zstd-oracle/compare.sh` builds it (with the archive ID fixed by a small patch to a scratch copy) and compares its zstd packs with Alembic's |
| [zstd](https://github.com/facebook/zstd) 1.5.7 (Homebrew's libzstd) | BSD-3-Clause | `tools/zstd-oracle/check_pack.py` decodes and re-encodes zstd pack chunks with it, through ctypes |
| maxton/LibOrbisPkg `PkgTool` | LGPL-3.0 | `tools/ps4-oracle/compare.sh` builds, extracts and validates PS4 packages with it |
| [Samba](https://www.samba.org) (Homebrew) | GPL-3.0 | `tools/netfs/samba_check.sh` tests the SMB client against it |
| [pyftpdlib](https://github.com/giampaolo/pyftpdlib), [pyOpenSSL](https://github.com/pyca/pyopenssl), [WsgiDAV](https://github.com/mar10/wsgidav), [cheroot](https://github.com/cherrypy/cheroot) | MIT / Apache-2.0 / MIT / BSD-3-Clause | `tools/netfs/tls_check.sh` runs FTPS and HTTPS WebDAV test servers with them |

## LibOrbisPkg license

LibOrbisPkg is licensed under the GNU LGPL version 3. The LGPL-3.0 is the
GPL-3.0 with additional permissions, which GPL-3.0 section 7 lets a
recipient remove; the code ported from it is used in Alembic under the
GPL-3.0.

## Preact license

Preact is Copyright (c) 2015-present Jason Miller; @preact/signals and
@preact/signals-core are Copyright (c) 2022-present Preact Team. Both under:

```
The MIT License (MIT)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## LZ4 license

`third_party/lz4/LICENSE` (xxHash in the same folder is under the same BSD-2-Clause terms, Copyright (C) 2012-2016, Yann Collet):

```
LZ4 Library
Copyright (c) 2011-2020, Yann Collet
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
  list of conditions and the following disclaimer in the documentation and/or
  other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Zstandard license

`third_party/zstd/LICENSE` (zstd is dual-licensed; Alembic takes it under this BSD license):

```
BSD License

For Zstandard software

Copyright (c) Meta Platforms, Inc. and affiliates. All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

 * Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

 * Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

 * Neither the name Facebook, nor Meta, nor the names of its contributors may
   be used to endorse or promote products derived from this software without
   specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## UFS2Tool license

```
BSD 2-Clause License

Copyright (c) 2026, SvenGDK
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## ProsperoPkgTool license

```
MIT License

Copyright (c) 2026 pearlxcore

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
