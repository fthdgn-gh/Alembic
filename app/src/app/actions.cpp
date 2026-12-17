// SPDX-License-Identifier: GPL-3.0-or-later
// What can be done to files and jobs (pages/files/actions.tsx,
// pages/queue/jobActions.ts) and the dialogs behind it: the folder picker
// (dialogs/FolderPicker.tsx) and Convert (dialogs/ConvertDialog.tsx).
#include "app/dialogs.hpp"
#include "app/pages.hpp"

#include <algorithm>
#include <map>
#include <memory>

namespace alembic::app {

using namespace style;
using draw::Face;
using hui::gfx::Align;

void job_text(App& app, const JsonValue& j, std::string* title, std::string* to);
std::string job_cp_text(const JsonValue& j);

namespace {

bool is_hidden_name(const std::string& name) { return name.size() > 1 && name[0] == '.'; }

std::string short_place(std::string label) {
    const std::size_t hb = label.find(" \xC2\xB7 homebrew");
    if (hb != std::string::npos) label = label.substr(0, hb) + " \xC2\xB7 homebrew";
    return place_label(label);
}

// The game has an emulator: switch it to another (LZ4 packs work with
// either; zstd packs only with ampr-emu-ng). switchAmpr in actions.tsx.
void switch_ampr(App& app, const Entry& e, const JsonValue& plan) {
    std::vector<JsonValue> others;
    for (const auto& x : plan["emulators"].items())
        if (!x["in_game"].boolean() && x["reads_packs"].boolean()) others.push_back(x);
    if (others.empty()) {
        app.toast(plan["zstd_packs"].boolean()
                      ? t("This game has zstd packs and already has ampr-emu-ng, the only emulator that reads them")
                      : t("This game already has the AMPR emulator"),
                  App::Toast::ok);
        return;
    }
    auto confirm = [&app, e, plan](const JsonValue& pick) {
        const std::string old = plan["emulator_name"].str().empty() ? t("another libSceAmpr.sprx") : plan["emulator_name"].str();
        std::string body = "@" + app.shown_path(e.path) + "\n\n";
        body += t("This game has {old}. Replace it with {new}?", {{"old", old}, {"new", pick["name"].str()}});
        body += "\n\n~";
        if (plan["lz4_packs"].boolean()) body += t("Both emulators read this game's LZ4 packs.") + " ";
        body += e.kind == "folder"
                    ? t("It is overwritten in the game folder's fakelib.")
                    : t("The image is not changed: ShadowMount+ gets a backport folder for this title with the new emulator, which it lays over the game when it starts.");
        ask(app, t("Switch the AMPR emulator?"), text_body(body), t("Replace"), false, [&app, e, pick] {
            JsonValue job = JsonValue::object();
            job.set("kind", "ampr_emu");
            job.set("input", e.path);
            job.set("ampr_emu", "replace");
            job.set("emulator", pick["id"].str());
            auto queue = [&app, e, job](bool ok) {
                if (!ok) return;
                app.post("/api/jobs", job, app.or_toast([&app, e](const Reply&) {
                    app.toast(t("Queued: {name}", {{"name", e.name}}), App::Toast::ok);
                    app.refresh_jobs();
                }));
            };
            if (pick["downloaded"].boolean()) return queue(true);
            // Not downloaded yet: the plan for it names the component to get.
            app.api("POST", "/api/plan", job, app.or_toast([&app, queue](const Reply& r) {
                        app.get_needs(r.json, "This needs {name}, which isn't downloaded yet.", queue);
                    }),
                    1, 120000);
        });
    };
    if (others.size() == 1) return confirm(others.front());
    std::vector<Choice> items;
    for (const auto& x : others)
        items.push_back({x["name"].str(),
                         x["in_use"].boolean() ? t("in use") : x["downloaded"].boolean() ? std::string() : t("not downloaded yet"),
                         false, false, false, [confirm, x] { confirm(x); }});
    choose(app, t("Switch to which AMPR emulator?"), std::move(items));
}

}  // namespace

// ---------------------------------------------------------------- Options

namespace {

// How a game can be installed from here (the page's installChoices): an image
// or folder as a package that is never written (install_games; not a PS4
// game, whose packages are only written as files), a package handed to the
// console's installer.
std::vector<Choice> install_choices(App& app, const Entry& e) {
    std::vector<Choice> out;
    if (!is_convertible(e) || !app.is_ps5()) return out;
    auto add = [&](std::string label, std::string sub, std::function<void()> act) {
        Choice c;
        c.label = std::move(label);
        c.sub = std::move(sub);
        c.act = std::move(act);
        out.push_back(std::move(c));
    };
    if (e.kind == "fpkg") {
        add(t("Install"), t("Hand it to the console's installer"), [&app, e] { app.install_pkg(e); });
        return out;
    }
    const Meta* about = app.meta(e.path, e.mtime, e.size);
    if (about && about->platform == "ps4") return out;
    add(t("Install\xE2\x80\xA6"), t("Installs it as a package, without writing one"), [&app, e] { app.install_games({e}); });
    return out;
}

} // namespace

namespace {

// Selecting a game (the page's GameSheet, actions.tsx): not the options list
// but the game, then its actions as big tiles side by side.
class GameOverlay : public Overlay {
public:
    Entry entry;
    std::vector<Choice> items;
    std::vector<draw::Icon> icons;
    Sheet sheet;

    void build(Ui& ui, App& app) override {
        sheet.begin(ui, "", "", Sheet::Size::normal, false);
        float y = sheet.content_top() + 0.2f * R;
        const float x = sheet.x(), w = sheet.w();
        // The game: its icon, title, platform and file name (.gs-head).
        const Meta* m = app.meta(entry.path, entry.mtime, entry.size);
        const Rect ic{x, y, 4.4f * R, 4.4f * R};
        const std::string kind = entry.kind == "folder" && !entry.game ? "folder" : entry.game ? "game" : entry.kind;
        static const std::map<std::string, std::string> labels = {
            {"fpkg", "PKG"}, {"exfat", "EXFAT"}, {"ffpfsc", "FFPFSC"}, {"ffpkg", "FFPKG"}, {"ffpfs", "FFPFS"}};
        const auto lab = labels.find(entry.kind);
        draw::ico(ui, ic, kind, entry.game ? t("GAME") : lab != labels.end() ? lab->second : "",
                  m && m->icon ? app.icon(entry.path, entry.mtime) : 0);
        const float hx = ic.x + ic.w + 1.0f * R, hw = w - ic.w - 1.0f * R;
        const bool titled = m && !m->title.empty();
        draw::text_fit(ui, Face::semibold, titled ? m->title : entry.name, hx, draw::baseline(ic.cy() - 0.75f * R, 1.3f * R),
                       1.3f * R, hw, style::text);
        if (m) {
            float ppx = draw::platform_pill(ui, m->platform, hx, ic.cy() + 0.85f * R);
            if (ppx) ppx += 0.45f * R;
            if (m->update) ppx += draw::fmt_pill(ui, "packs", t("UPDATE"), hx + ppx, ic.cy() + 0.85f * R) + 0.45f * R;
            if (titled)
                draw::text_fit(ui, Face::mono, entry.name, hx + ppx, draw::baseline(ic.cy() + 0.85f * R, 0.85f * R), 0.85f * R,
                               hw - ppx, muted);
        }
        y += ic.h + 1.2f * R;
        // The tiles (.gs-act): two or three to a row.
        const std::size_t cols = items.size() > 2 ? 3 : 2;
        const float gap = 0.75f * R, tw = (w - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float pad = 1.1f * R, ls = 1.1f * R, ss = 0.8f * R;
        for (std::size_t row = 0; row * cols < items.size(); ++row) {
            float h = 9.5f * R;
            for (std::size_t c = row * cols; c < std::min(items.size(), row * cols + cols); ++c)
                h = std::max(h, pad + 2.6f * R + 0.8f * R + ls * 1.45f +
                                    draw::paragraph_height(ui, Face::regular, items[c].sub, tw - 2.0f * pad, ss, ss * 1.35f) + pad);
            for (std::size_t c = row * cols; c < std::min(items.size(), row * cols + cols); ++c) {
                const Choice& it = items[c];
                const Rect r{x + static_cast<float>(c - row * cols) * (tw + gap), y, tw, h};
                const Id id = Id("game") / static_cast<std::int64_t>(c);
                const bool f = ui.focused(id);
                ui.list->bordered_rect(r, 0.9f * R, f ? accent.with_alpha(0.12f) : field, f ? 2.0f : 1.0f, f ? accent : line2);
                const Rect badge{r.x + pad, r.y + pad, 2.6f * R, 2.6f * R};
                ui.list->rounded_rect(badge, 0.7f * R, f ? accent : accent.with_alpha(0.14f));
                draw::icon(ui, icons[c], {badge.x + 0.55f * R, badge.y + 0.55f * R, 1.5f * R, 1.5f * R},
                           f ? Color{1, 1, 1, 1} : rgb(0x8fb0ff));
                const float ty = badge.y + badge.h + 0.8f * R;
                draw::text_fit(ui, Face::semibold, it.label, r.x + pad, draw::baseline(ty + ls * 0.725f, ls), ls, tw - 2.0f * pad,
                               style::text);
                if (!it.sub.empty())
                    draw::paragraph(ui, Face::regular, it.sub, r.x + pad, ty + ls * 1.45f, tw - 2.0f * pad, ss, ss * 1.35f, muted);
                if (ui.item(id, r, kNoRing | (c == 0 ? kAutofocus : 0u), 0.9f * R)) {
                    auto act = it.act;
                    app.close(this);
                    if (act) act();
                    return;
                }
            }
            y += h + gap;
        }
        sheet.end_body(ui, y - gap + 0.3f * R);
        sheet.end(ui);
    }
    std::vector<Hint> hints(App&) override {
        return {{Glyph::dpad, t("Move")}, {Glyph::cross, t("Choose")}, {Glyph::circle, t("Cancel")}};
    }
};

} // namespace

void App::open_game(const Entry& e) {
    std::vector<Choice> items = install_choices(*this, e);
    const bool update = is_update_package(e); // Install only
    if (items.empty()) {
        if (update) {
            toast(t("An update package is only installed, by an engine on a PS5"), Toast::bad);
            return;
        }
        return open_convert(e);
    }
    if (!update) {
        Choice c;
        c.label = t("Convert\xE2\x80\xA6");
        c.sub = t("To FFPFSC, FFPKG, exFAT or a folder");
        c.act = [this, e] { open_convert(e); };
        items.push_back(std::move(c));
    }
    auto o = std::make_unique<GameOverlay>();
    o->entry = e;
    o->icons.assign(items.size(), draw::Icon::install);
    if (!update) o->icons.back() = draw::Icon::convert;
    o->items = std::move(items);
    open(std::move(o));
}

void App::install_pkg(const Entry& e) {
    // The installer cannot see packages elsewhere: the engine serves them over HTTP
    // (Files actions.tsx installPkg).
    const bool streamed = e.ftp || !e.peer.empty() || e.shared || e.path.rfind("/peer/", 0) == 0;
    if (!is_ps5()) {
        toast(t("Installing needs the engine running on a PS5"), Toast::bad);
        return;
    }
    ask(*this, t("Install this package?"),
        text_body("@" + shown_path(e.path) + "\n\n~" +
                  (streamed ? t("The console installs it in the background; follow it in Downloads. The engine "
                                "serves it to the installer: keep the engine running and the file in place until "
                                "the install has finished.")
                            : t("The console installs it in the background; follow it in Downloads. Keep the file "
                                "until the install has finished."))),
        t("Install"), false, [this, e] {
            backports_to_remove({e}, [this, e](std::vector<std::string> drop) {
                JsonValue body = JsonValue::object();
                body.set("kind", "install");
                body.set("input", e.path);
                if (!drop.empty()) body.set("remove_backport", true);
                post("/api/jobs", body, or_toast([this](const Reply&) {
                    toast(t("Install queued"), Toast::ok);
                    refresh_jobs();
                }));
            });
        });
}

void App::open_actions(const Entry& e, const JsonValue* lib) {
    if (!lib && cwd.empty()) return;
    const bool conv = is_convertible(e);
    std::vector<Choice> items;
    auto add = [&](std::string label, std::string sub, bool danger, std::function<void()> act) {
        Choice c;
        c.label = std::move(label);
        c.sub = std::move(sub);
        c.danger = danger;
        c.act = std::move(act);
        items.push_back(std::move(c));
    };
    if (!lib && e.kind == "folder" && e.path != cwd) add(t("Open"), "", false, [this, e] { browse(e.path); });
    if (conv && !is_update_package(e))
        add(t("Convert\xE2\x80\xA6"), t("To FFPFSC, FFPKG, exFAT or a folder"), false, [this, e] { open_convert(e); });
    for (Choice& c : install_choices(*this, e)) items.push_back(std::move(c));
    if (lib && ((*lib)["ampr"]["status"].str() == "update" || (*lib)["ampr"]["status"].str() == "not_downloaded")) {
        const JsonValue item = *lib;
        add(t("Update the AMPR emulator"),
            t("{old} \xE2\x86\x92 the newest build of its kind", {{"old", item["ampr"]["emulator"]["name"].str()}}), false,
            [this, item] { images_->update_ampr(*this, {item}); });
    }
    // In Images, only where the engine reads games for it (a PS5's own ones).
    // Never Alembic's own app or its bench (adding it kept the app from starting, 0.6.0).
    const Meta* own = conv ? meta(e.path, e.mtime, e.size) : nullptr;
    const bool alembic = own && (own->title_id == "PPSA99594" || own->title_id == "PPSA99595");
    // In Images, only for a game that uses the APR (on a PS5 engine).
    const std::string lib_status = lib ? (*lib)["ampr"]["status"].str() : "";
    const bool lib_ampr = !lib || ((*lib)["ampr"].is_object() && lib_status != "none" && lib_status != "unreadable");
    if (conv && e.kind != "fpkg" && !alembic && lib_ampr)
        add(t("Add the AMPR emulator\xE2\x80\xA6"), t("For games that stop at start from an image or folder"), false, [this, e] {
            JsonValue req = JsonValue::object();
            req.set("kind", "ampr_emu");
            req.set("input", e.path);
            api("POST", "/api/plan", req, or_toast([this, e](const Reply& r) {
                    const JsonValue plan = r.json;
                    const bool present = plan.has("emulator_present") ? plan["emulator_present"].boolean()
                                                                       : plan["ships_emulator"].boolean();
                    const bool folder = e.kind == "folder";
                    if (present && plan.has("emulators")) return switch_ampr(*this, e, plan);
                    if (present && (plan["emulator_current"].boolean() || plan["runtime_name"].str().empty())) {
                        toast(t("This game already has the AMPR emulator"), Toast::ok);
                        return;
                    }
                    if (present) {
                        // Another libSceAmpr.sprx than the one in use in Components.
                        const std::string runtime = plan["runtime_name"].str();
                        if (plan["zstd_packs"].boolean() && runtime.rfind("ampr-emu-ng", 0) != 0) {
                            toast(t("This game has zstd packs, which only ampr-emu-ng reads; choose it in Components first"),
                                  Toast::bad);
                            return;
                        }
                        const std::string old = plan["emulator_name"].str().empty() ? t("another libSceAmpr.sprx")
                                                                                    : plan["emulator_name"].str();
                        std::string body = "@" + shown_path(e.path) + "\n\n";
                        body += t("This game has {old}. Replace it with {new}, the one in use in Components?",
                                  {{"old", old}, {"new", runtime}});
                        body += "\n\n~";
                        body += folder ? t("It is overwritten in the game folder's fakelib.")
                                       : t("The image is not changed: ShadowMount+ gets a backport folder for this title with the new emulator, which it lays over the game when it starts.");
                        ask(*this, t("Replace the AMPR emulator?"), text_body(body), t("Replace"), false, [this, e] {
                            JsonValue job = JsonValue::object();
                            job.set("kind", "ampr_emu");
                            job.set("input", e.path);
                            job.set("ampr_emu", "replace");
                            post("/api/jobs", job, or_toast([this, e](const Reply&) {
                                toast(t("Queued: {name}", {{"name", e.name}}), Toast::ok);
                                refresh_jobs();
                            }));
                        });
                        return;
                    }
                    // A title that does not use the APR has no use for it (and
                    // Alembic's own app no longer started with it, 0.6.0).
                    if (plan.has("imports_ampr") && !plan["imports_ampr"].boolean()) {
                        toast(t("This game does not use the console's APR, so it does not need the AMPR emulator"), Toast::ok);
                        return;
                    }
                    std::string body = "@" + shown_path(e.path) + "\n\n";
                    body += t("This game reads its files through the console's APR, which doesn't work when it runs from an image or folder. ampr_emu's libSceAmpr.sprx stands in for it.");
                    body += "\n\n~";
                    body += folder ? t("It goes into the game folder's fakelib (and ampr_emu.index, if the game has none).")
                                   : t("The image is not changed: ShadowMount+ gets a backport folder for this title (the game's fakelib files plus the emulator), which it lays over the game when it starts.");
                    ask(*this, t("Add the AMPR emulator?"), text_body(body), t("Add"), false, [this, e, plan] {
                        get_needs(plan, "This needs {name}, which isn't downloaded yet.", [this, e](bool ok) {
                            if (!ok) return;
                            JsonValue job = JsonValue::object();
                            job.set("kind", "ampr_emu");
                            job.set("input", e.path);
                            post("/api/jobs", job, or_toast([this, e](const Reply&) {
                                toast(t("Queued: {name}", {{"name", e.name}}), Toast::ok);
                                refresh_jobs();
                            }));
                        });
                    });
                }),
                1, 120000);
        });
    if (conv && e.kind != "fpkg") {
        if (is_hidden_name(e.name))
            add(t("Show to ShadowMount+ again"), t("Renames it back to {name}", {{"name", e.name.substr(1)}}), false,
                [this, e] { toggle_hidden(e.path); });
        else
            add(t("Hide from ShadowMount+"),
                t("Renames it to .{name}, so ShadowMount+ uses another copy of this game", {{"name", e.name}}), false,
                [this, e] { toggle_hidden(e.path); });
    } else if (lib) {
        // Images: packages are not hidden from ShadowMount+ (it does not run them).
    } else if (is_hidden_name(e.name)) {
        // Any other file or folder (a package, say): hidden by its leading dot alone.
        add(t("Unhide"), t("Renames it back to {name}", {{"name", e.name.substr(1)}}), false,
            [this, e] { toggle_hidden(e.path, false, false); });
    } else {
        add(t("Hide"), t("Renames it to .{name}", {{"name", e.name}}), false, [this, e] { toggle_hidden(e.path, false, false); });
    }
    // Places (this engine's or a paired one's): shared with every paired engine.
    if (!lib && e.kind == "folder") {
        bool is_place = false;
        for (const auto& l : locations.items()) is_place = is_place || (l["custom"].boolean() && l["path"].str() == e.path);
        if (is_place)
            add(t("Remove from Places"), "", false, [this, e] { set_place(e.path, false); });
        else
            add(t("Add to Places"), t("Shows it in Places and Save to, here and on paired engines"), false,
                [this, e] { set_place(e.path, true); });
    }
    // A paired engine's usual destination, for a copy without converting.
    std::string peer_place;
    for (const auto& l : locations.items())
        if (!l["peer"].str().empty() && peer_place.empty()) peer_place = l["path"].str();
    if (peer_place.empty() && !peer_drives.items().empty()) peer_place = peer_drives.items()[0]["root"].str();
    if (!peer_place.empty() && !e.shared)
        add(t("Send to another engine\xE2\x80\xA6"), t("A copy as it is, without converting"), false,
            [this, e, peer_place] { open_dest(&e, "copy", peer_place); });
    if (!lib) {
        add(t("Copy to\xE2\x80\xA6"), "", false, [this, e] { open_dest(&e, "copy", ""); });
        add(t("Move to\xE2\x80\xA6"), "", false, [this, e] { open_dest(&e, "move", ""); });
    }
    add(t("Rename\xE2\x80\xA6"), "", false, [this, e] { rename_entry(e); });
    // Images: the folder it is in, opened in Files with it focused.
    if (lib)
        add(t("Show in Files"), shown_path(dir(e.path)), false, [this, e] {
            show_tab(Tab::files);
            browse(dir(e.path), e.path);
        });
    // A row of the list (not the folder you are in, its ⋯ button).
    if (lib || e.path != cwd)
        add(t("Select\xE2\x80\xA6"), t("Tick several files to act on them together"), false, [this, e] { start_selecting(e); });
    // The folder you are in (its ⋯ button): select its rows, none or all of them ticked.
    else if (!rows().empty()) {
        add(t("Select\xE2\x80\xA6"), t("Tick several files to act on them together"), false, [this] {
            selecting = true;
            selected.clear();
        });
        add(t("Select all"), t("Ticks everything in this folder"), false, [this] {
            selecting = true;
            selected.clear();
            for (const auto& r : all_rows()) selected.push_back(r.path);
        });
    }
    add(t("Delete\xE2\x80\xA6"), "", true, [this, e] {
        std::string body = "!" + std::string(e.kind == "folder" ? t("Delete this folder and everything in it?")
                                                                : t("Delete this file?")) +
                           "\n" + shown_path(e.path);
        if (e.has_size()) body += "\n" + bytes(e.size);
        body += "\n\n~" + t("This can't be undone.");
        ask(*this, t("Delete"), text_body(body), t("Delete"), true, [this, e] {
            JsonValue req = JsonValue::object();
            req.set("path", e.path);
            api("POST", "/api/fs/delete", req, or_toast([this, e](const Reply&) {
                    toast(t("Deleted {name}", {{"name", e.name}}), Toast::ok);
                    if (tab == Tab::images) refresh_images();
                    else browse(cwd);
                    load_info();
                }),
                0, 120000);
        });
    });
    choose(*this, e.name, std::move(items));
}

// A game first offers names made by the formats in Settings > Rename
// formats (GET /api/names/suggest); the one picked can still be edited.
void App::rename_entry(const Entry& e) {
    auto edit = [this, e](const std::string& start) {
        ask_text(*this, t("Rename"), start, t("Rename"), [this, e](const std::string& typed) {
            if (typed.empty()) return;
            // A hidden name stays hidden (Show to ShadowMount+ again shows it).
            const std::string name = is_hidden_name(e.name) && !is_hidden_name(typed) ? "." + typed : typed;
            if (name == e.name) return;
            JsonValue body = JsonValue::object();
            body.set("path", e.path);
            body.set("name", name);
            auto rename = [this, e, name, body] {
                post("/api/fs/rename", body, or_toast([this, e, name](const Reply&) {
                    toast(t("Renamed to {name}", {{"name", name}}), Toast::ok);
                    if (tab == Tab::images) refresh_images();
                    else browse(cwd, child(dir(e.path), name));
                }));
            };
            if (e.kind == "folder") return rename();
            // An image whose new name ShadowMount+ could not mount: asked first
            // (an engine before rename formats answers 404: no question).
            post("/api/names/check", body, [this, rename](const Reply& r) {
                const std::string warning = r.ok() ? r.json["warning"].str() : std::string();
                if (warning.empty()) return rename();
                ask(*this, t("Too long for ShadowMount+"), text_body(t_msg(warning)), t("Rename anyway"), false, rename);
            });
        });
    };
    if (!is_convertible(e)) return edit(e.name);
    get(url("/api/names/suggest", {{"path", e.path}}), [this, edit, e](const Reply& r) {
        // An engine before rename formats answers 404: straight to the name.
        const std::vector<JsonValue> names = r.ok() ? r.json["suggestions"].items() : std::vector<JsonValue>();
        if (names.empty()) return edit(e.name);
        std::vector<Choice> items;
        items.push_back({e.name, t("Current name"), false, false, false, [edit, e] { edit(e.name); }});
        for (const auto& s : names) {
            const std::string name = s["name"].str(), warning = s["warning"].str();
            const std::string sub = !warning.empty()             ? t("Too long for ShadowMount+")
                                    : s["shortened"].boolean() ? t("Shortened to fit ShadowMount+")
                                                               : s["pattern"].str();
            items.push_back({name, sub, false, false, false, [edit, name] { edit(name); }});
        }
        choose(*this, t("Rename"), std::move(items));
    });
}

void App::set_place(const std::string& path, bool add) {
    JsonValue body = JsonValue::object();
    body.set("path", path);
    body.set("remove", !add);
    post("/api/places", body, or_toast([this, add](const Reply& r) {
        locations = r.json;
        toast(add ? t("Added to Places") : t("Removed from Places"), Toast::ok);
    }));
}

// ShadowMount+ skips names that start with "." and keeps one source per game
// while that source exists: hiding the old one makes it switch.
void App::toggle_hidden(const std::string& path, bool quiet, bool smp) {
    const std::string n = base(path);
    const std::string name = is_hidden_name(n) ? n.substr(1) : "." + n;
    JsonValue body = JsonValue::object();
    body.set("path", path);
    body.set("name", name);
    post("/api/fs/rename", body, or_toast([this, path, name, quiet, smp](const Reply&) {
        if (!smp) {
            if (!quiet) toast(t("Renamed to {name}", {{"name", name}}), Toast::ok);
            if (tab == Tab::files && cwd == dir(path)) browse(cwd, child(dir(path), name));
            if (tab == Tab::images) refresh_images();
            return;
        }
        post("/api/smp/scan", JsonValue::object(), [this, path, name, quiet](const Reply& r) {
            const bool scanned = r.ok();
            if (!quiet) {
                if (is_hidden_name(name))
                    toast(scanned ? t("Hidden from ShadowMount+; it is rescanning") : t("Hidden from ShadowMount+"),
                          Toast::ok);
                else
                    toast(scanned ? t("Visible to ShadowMount+ again; it is rescanning") : t("Visible to ShadowMount+ again"),
                          Toast::ok);
            }
            if (tab == Tab::files && cwd == dir(path)) browse(cwd, child(dir(path), name));
            if (tab == Tab::images) refresh_images();
        });
    }));
}

void App::get_needs(const JsonValue& plan, const std::string& intro, std::function<void(bool)> done) {
    std::vector<JsonValue> needs = plan["needs"].items();
    if (needs.empty()) {
        done(true);
        return;
    }
    // One component at a time, each asked for.
    struct Step {
        static void run(App& app, std::vector<JsonValue> rest, std::string intro, std::function<void(bool)> done) {
            if (rest.empty()) {
                done(true);
                return;
            }
            const JsonValue dep = rest.front();
            rest.erase(rest.begin());
            const std::string label = t(dep["label"].str());
            Body body = [dep, intro, label](Ui& ui, App&, float x, float y, float w) -> float {
                float h = draw::paragraph(ui, Face::regular, t(intro, {{"name", label}}), x, y, w, 1.0f * R, 1.45f * R,
                                          style::text);
                h += 0.8f * R;
                h += facts(ui, x, y + h, w,
                           {{t("Why"), t(dep["purpose"].str()), ""},
                            {t("Source"), dep["source"].str(), ""},
                            {t("Size"), bytes(dep["bytes"].number()), ""}});
                h += 0.8f * R;
                h += draw::paragraph(ui, Face::regular, t("It's checked against a pinned SHA-256 before it's saved."), x,
                                     y + h, w, 1.0f * R, 1.45f * R, muted);
                return h;
            };
            ask(
                app, t("Download {name}?", {{"name", label}}), body, t("Download and continue"), false,
                [&app, dep, rest, intro, done, label] {
                    app.toast(t("Downloading {name}\xE2\x80\xA6", {{"name", label}}));
                    app.api(
                        // The emulator chosen in Components stays in use (issue #6).
                        "POST", "/api/deps/" + dep["id"].str() + "/install", JsonValue::object().set("use", false),
                        [&app, rest, intro, done, label](const Reply& r) {
                            if (!r.ok()) {
                                app.toast(t_msg(r.error()), App::Toast::bad);
                                done(false);
                                return;
                            }
                            app.toast(t("{name} downloaded", {{"name", label}}), App::Toast::ok);
                            app.load_info();
                            run(app, rest, intro, done);
                        },
                        0, 600000);
                },
                [done] { done(false); });
        }
    };
    Step::run(*this, needs, intro, std::move(done));
}

// ---------------------------------------------------------------- the folder picker

namespace {

class Picker : public Overlay {
public:
    bool has_entry = false;
    Entry entry;
    std::vector<Entry> many;  // copy or move several, each keeping its name
    std::function<void()> many_done;
    std::string kind;  // copy, move, pick; update: a game's update, a folder or an image or package chosen in the list
    std::string start;
    std::function<void(const std::string&)> picked;
    JsonValue data;  // the listing
    std::string msg;
    bool err = false;
    std::string name;
    bool over = false;
    bool loaded_once = false;
    std::string take;  // update mode: the image or package chosen this frame
    Sheet sheet;

    void load(App& app, const std::string& path) {
        const int k = key;
        app.get(url("/api/browse", {{"path", path}}), [this, &app, k](const Reply& r) {
            if (!app.overlay_alive(k)) return;
            if (!r.ok()) {
                msg = t_msg(r.error());
                err = true;
                return;
            }
            msg.clear();
            err = false;
            data = r.json;
            fresh = true;
        });
    }
    bool fresh = false;

    // One job each; a toast says how many were queued and what failed.
    void queue_many(App& app, const std::string& folder) {
        struct Count {
            std::size_t left = 0, queued = 0;
            std::vector<std::string> failed;
        };
        auto count = std::make_shared<Count>();
        count->left = many.size();
        const std::string k = kind;
        auto done = many_done;
        for (const auto& e : many) {
            JsonValue body = JsonValue::object();
            body.set("kind", kind);
            body.set("input", e.path);
            body.set("output", child(folder, e.name));
            body.set("overwrite", over);
            const std::string name = e.name;
            app.post("/api/jobs", body, [&app, count, name, done](const Reply& r) {
                if (r.ok())
                    ++count->queued;
                else
                    count->failed.push_back(name + ": " + t_msg(r.error()));
                if (--count->left) return;
                if (count->queued) {
                    app.toast(plural(static_cast<long long>(count->queued), "{n} job queued", "{n} jobs queued"), App::Toast::ok);
                    app.refresh_jobs();
                    if (done) done();
                }
                if (!count->failed.empty())
                    app.toast(count->failed.size() > 1 ? t("{first} (and {n} more)", {{"first", count->failed[0]},
                                                                                      {"n", std::to_string(count->failed.size() - 1)}})
                                                       : count->failed[0],
                              App::Toast::bad);
            });
        }
    }

    std::string cur() const { return data.is_object() ? data["path"].str() : ""; }

    void go(App& app) {
        const std::string c = cur();
        if (c.empty()) return; // not loaded, or the list of drives
        app.close(this);
        if (kind == "pick" || kind == "update") {
            if (picked) picked(c);
            return;
        }
        if (!many.empty()) return queue_many(app, c);
        std::string n = name;
        while (!n.empty() && n.back() == ' ') n.pop_back();
        if (n.empty() || n.find('/') != std::string::npos) {
            app.toast(t("Enter a plain name"), App::Toast::bad);
            return;
        }
        JsonValue body = JsonValue::object();
        body.set("kind", kind);
        body.set("input", entry.path);
        body.set("output", child(c, n));
        body.set("overwrite", over);
        const std::string k = kind;
        app.post("/api/jobs", body, app.or_toast([&app, k](const Reply&) {
            app.toast(k == "copy" ? t("Copy queued") : t("Move queued"), App::Toast::ok);
            app.refresh_jobs();
        }));
        if (picked) picked(c);
    }

    void build(Ui& ui, App& app) override {
        if (!loaded_once) {
            loaded_once = true;
            load(app, start);
        }
        const bool upd = kind == "update", pick = kind == "pick" || upd;
        const long long n_many = static_cast<long long>(many.size());
        const std::string title = upd ? t("Choose the update") : pick ? t("Choose a folder")
                                  : !many.empty() ? (kind == "copy" ? plural(n_many, "Copy {n} item", "Copy {n} items")
                                                                    : plural(n_many, "Move {n} item", "Move {n} items"))
                                                  : t(kind == "copy" ? "Copy {name}" : "Move {name}", {{"name", entry.name}});
        sheet.begin(ui, title, "", Sheet::Size::normal, true);
        const float x = sheet.x(), w = sheet.w();
        float y = sheet.content_top();
        const std::string c = cur();
        // Places by engine (chips).
        if (data.is_object()) {
            std::vector<std::pair<std::string, std::vector<const JsonValue*>>> groups;
            for (const auto& l : app.locations.items()) {
                if (!l["exists"].boolean()) continue;
                const std::string who = l["peer"].str().empty() ? app.here_name() : l["engine"].str();
                auto it = std::find_if(groups.begin(), groups.end(), [&](const auto& g) { return g.first == who; });
                if (it == groups.end()) {
                    groups.push_back({who, {}});
                    it = groups.end() - 1;
                }
                it->second.push_back(&l);
            }
            const float cs = 0.85f * R, ch = cs * 1.45f + 0.6f * R + 2.0f;
            for (const auto& g : groups) {
                float cx = x;
                if (groups.size() > 1) {
                    draw::text_fit(ui, Face::semibold, g.first, x, draw::baseline(y + ch * 0.5f, 0.78f * R), 0.78f * R,
                                   5.0f * R, muted);
                    cx += std::max(5.0f * R, draw::measure(ui, Face::semibold, g.first, 0.78f * R)) + 0.5f * R;
                }
                for (const JsonValue* l : g.second) {
                    const std::string label = short_place((*l)["peer"].str().empty() ? (*l)["label"].str() : (*l)["place"].str());
                    const float cw = draw::measure(ui, Face::regular, label, cs) + 1.6f * R + 2.0f;
                    if (cx + cw > x + w) {
                        cx = x + (groups.size() > 1 ? 5.5f * R : 0.0f);
                        y += ch + 0.4f * R;
                    }
                    const Rect r{cx, y, cw, ch};
                    const bool on = c == (*l)["path"].str();
                    ui.list->bordered_rect(r, ch * 0.5f, field, 1.0f, on ? accent : line2);
                    draw::text(ui, Face::regular, label, r.cx(), draw::baseline(r.cy(), cs), cs, on ? accent : style::text,
                               Align::center);
                    if (ui.item(Id("chip") / (*l)["path"].str(), r, kPill)) load(app, (*l)["path"].str());
                    cx += cw + 0.35f * R;
                }
                y += ch + 0.55f * R;
            }
            y += 0.1f * R;
        }
        // Crumbs.
        {
            const float cs = 1.0f * R;
            std::vector<std::pair<std::string, std::string>> parts = {{"", t("Drives")}};
            if (!c.empty()) {
                const JsonValue* r = app.root_of(c);
                const JsonValue* f = r ? nullptr : app.server_of(c);
                const std::string root = r ? (*r)["root"].str() : f ? (*f)["path"].str() : c;
                parts.push_back({root, app.drive_name(root)});
                std::string acc = root == "/" ? "" : root, rest = c.substr(std::min(root.size(), c.size()));
                std::size_t at = 0;
                while (at < rest.size()) {
                    std::size_t slash = rest.find('/', at);
                    if (slash == std::string::npos) slash = rest.size();
                    if (slash > at) {
                        acc += "/" + rest.substr(at, slash - at);
                        parts.push_back({acc, rest.substr(at, slash - at)});
                    }
                    at = slash + 1;
                }
            }
            float cx = x;
            const float cy = y + cs * 0.725f + 0.1f * R;
            std::size_t first = parts.size() > 4 ? parts.size() - 4 : 0;
            for (std::size_t i = first; i < parts.size(); ++i) {
                if (i > first || first > 0) {
                    draw::chevron(ui, cx + 0.1f * R + cs * 0.2f, cy, cs, 1, dim);
                    cx += 0.2f * R + cs * 0.4f;
                }
                const float tw = std::min(14.0f * R, draw::measure(ui, Face::semibold, parts[i].second, cs));
                const Rect r{cx, cy - cs * 0.725f - 0.1f * R, tw + 0.7f * R, cs * 1.45f + 0.2f * R};
                draw::text_fit(ui, Face::semibold, parts[i].second, cx + 0.35f * R, draw::baseline(cy, cs), cs, tw,
                               i + 1 == parts.size() ? style::text : muted);
                if (ui.item(Id("pcrumb") / parts[i].first, r, 0, 0.45f * R)) load(app, parts[i].first);
                cx += r.w;
                if (cx > x + w) break;
            }
            y += cs * 1.45f + 0.2f * R + 0.5f * R;
        }
        // The folders (.picker).
        {
            const float list_h = 18.0f * R;
            const Rect box{x, y, w, list_h};
            ui.list->bordered_rect(box, 0.8f * R, Color{0, 0, 0, 0}, 1.0f, line);
            // (Update mode: images and packages too, which ✕ takes.)
            static const char* const kGameFiles[] = {"fpkg", "exfat", "ffpfsc", "ffpkg", "ffpfs"};
            std::vector<JsonValue> folders;
            for (const auto& e : data["entries"].items())
                if (e["kind"].str() == "folder" ||
                    (upd && std::find(std::begin(kGameFiles), std::end(kGameFiles), e["kind"].str()) != std::end(kGameFiles)))
                    folders.push_back(e);
            ui.begin_zone("picker", true, false);
            if (fresh && !folders.empty()) {
                ui.set_focus(Id("pick") / folders.front()["path"].str());
                ui.scroll_to_top("picker");
                fresh = false;
            } else if (fresh) {
                fresh = false;
            }
            const float off = ui.begin_scroll("picker", box.inset(1.0f));
            float ry = box.y + 0.3f * R - off;
            if (data.is_object() && folders.empty())
                draw::text(ui, Face::regular, c.empty() ? t("No drives.") : t("No folders here."), box.cx(),
                           draw::baseline(ry + 1.2f * R + 0.725f * R, 1.0f * R), 1.0f * R, muted, Align::center);
            for (const auto& f : folders) {
                const std::string fp = f["path"].str();
                const float rh = 0.4f * R * 2.0f + 2.4f * R;
                ry += 0.15f * R;
                const Rect r{box.x + 0.3f * R, ry, box.w - 0.6f * R, rh};
                const Id id = Id("pick") / fp;
                if (ui.visible(r)) {
                    if (ui.focused(id)) ui.list->rounded_rect(r, 0.7f * R, accent.with_alpha(0.12f));
                    const Rect ic{r.x + 0.6f * R, r.y + 0.4f * R, 2.4f * R, 2.4f * R};
                    const bool file = f["kind"].str() != "folder";
                    Color fill, ink;
                    draw::kind_colors(file ? f["kind"].str() : "folder", &fill, &ink);
                    ui.list->rounded_rect(ic, 0.5f * R, fill);
                    draw::icon(ui, c.empty() ? draw::Icon::drive : file ? draw::Icon::file : draw::Icon::folder, ic.inset(ic.w * 0.225f), ink);
                    draw::text_fit(ui, Face::regular, c.empty() ? app.drive_name(fp) : f["name"].str(),
                                   ic.x + ic.w + 1.0f * R, draw::baseline(r.cy(), 1.05f * R), 1.05f * R,
                                   r.w - ic.w - 2.6f * R, style::text);
                }
                if (ui.item(id, r, 0, 0.7f * R)) {
                    if (f["kind"].str() == "folder") {
                        load(app, fp);
                    } else {  // an image or package: the update (taken once the sheet is drawn)
                        take = fp;
                    }
                }
                ry += rh + 0.15f * R;
            }
            ui.end_scroll(ry + off - box.y + 0.3f * R);
            ui.end_zone();
            y += list_h;
        }
        if (!pick) {
            if (many.empty()) {
                y -= 0.4f * R;
                field_row(ui, app, "pick:name", x, &y, w, t("Name"), &name, "");
            }
            y += 0.5f * R;
            y += switch_row(ui, "pick:over", x, y, w, t("Replace if it already exists"), "", &over);
        } else {
            y += 0.6f * R;
        }
        if (upd)
            y += draw::paragraph(ui, Face::regular, t("Open the update's folder and choose Use this folder, or choose its image or package."),
                                 x, y, w, 0.88f * R, 0.88f * 1.45f * R, warn) + 0.4f * R;
        // Where it goes and how much room there is.
        double need = has_entry && entry.has_size() ? entry.size : 0.0;
        for (const auto& e : many) need += std::max(0.0, e.size);
        std::string space;
        if (data.is_object()) {
            const JsonValue* r = c.empty() ? nullptr : app.root_of(c);
            const JsonValue* srv = r ? nullptr : app.server_of(c);
            if (srv)
                space = App::on_server_text(*srv) + "  \xC2\xB7  " + c;
            else if (r)
                space = t("{size} free on {drive}", {{"size", bytes((*r)["free"].number())},
                                                     {"drive", app.drive_name((*r)["root"].str())}}) +
                        (need > 0 ? " \xC2\xB7 " + t("needs {size}", {{"size", bytes(need)}}) : "") +
                        "  \xC2\xB7  " + app.shown_path(c);
            else
                space = t("Pick a drive and folder.");
        }
        y += draw::paragraph(ui, Face::regular, space, x, y, w, 0.88f * R, 0.88f * 1.45f * R, muted);
        sheet.end_body(ui, y);
        const std::string go_label = pick ? t("Use this folder") : kind == "copy" ? t("Copy here") : t("Move here");
        if (sheet.button(ui, "pick:go", go_label, draw::Button::primary, !data.is_object() || c.empty())) go(app);
        if (sheet.button(ui, "pick:cancel", t("Cancel"), draw::Button::normal)) app.close(this);
        sheet.message(ui, msg, err);
        sheet.end(ui);
        if (!take.empty()) {
            const std::string chosen = take;
            auto done = picked;
            take.clear();
            app.close(this);
            if (done) done(chosen);
        }
    }
    std::vector<Hint> hints(App&) override {
        const std::string go_label = kind == "pick" || kind == "update" ? t("Use this folder") : kind == "copy" ? t("Copy here") : t("Move here");
        // Update mode: ✕ opens a folder or takes an image or package.
        return {{Glyph::cross, kind == "update" ? t("Choose") : t("Open folder")}, {Glyph::circle, t("Cancel")}, {Glyph::square, go_label}};
    }
    void square(App& app) override { go(app); }
};

}  // namespace

void App::open_dest(const Entry* e, const std::string& kind, const std::string& start,
                    std::function<void(const std::string&)> picked) {
    auto p = std::make_unique<Picker>();
    if (e) {
        p->has_entry = true;
        p->entry = *e;
        p->name = e->name;
    }
    p->kind = kind;
    p->start = !start.empty() ? start : e ? dir(e->path) : std::string();
    p->picked = std::move(picked);
    open(std::move(p));
}

void App::open_dest_many(const std::vector<Entry>& list, const std::string& kind, const std::string& start,
                         std::function<void()> done) {
    if (list.empty()) return;
    auto p = std::make_unique<Picker>();
    p->many = list;
    p->many_done = std::move(done);
    p->kind = kind;
    p->start = !start.empty() ? start : dir(list.front().path);
    open(std::move(p));
}

// ---------------------------------------------------------------- Convert

namespace {

struct Format {
    const char* value;
    const char* label;
    const char* hint;
};
// In the order Convert shows them: ShadowMount+'s default first (ConvertDialog.tsx FORMATS).
const Format kFormats[] = {
    {"ffpkg", "FFPKG", "UFS2 image \xC2\xB7 ShadowMount+'s default"},
    {"exfat", "exFAT", "Plain image \xC2\xB7 loads fastest; for games that misbehave"},
    {"ffpfsc", "FFPFSC", "Compressed image \xC2\xB7 smallest; big games may stutter"},
    {"ffpfs", "FFPFS", "PFS image \xC2\xB7 experimental in ShadowMount+"},
    {"fpkg", "FPKG", "Package to install on the console"},
    {"folder", "Folder", "Loose files"},
};
std::string format_label(const std::string& v) {
    for (const auto& f : kFormats)
        if (v == f.value) return f.label;
    return v;
}
std::string format_hint(const std::string& v) {
    for (const auto& f : kFormats)
        if (v == f.value) return t(f.hint);
    return "";
}

// The steps, in order; one with nothing to choose is left out.
const char* const kSteps[] = {"format", "options", "where", "after", "review"};
std::string step_label(const std::string& s) {
    return s == "format" ? t("Format") : s == "options" ? t("Options") : s == "where" ? t("Where") : s == "after" ? t("Afterwards") : t("Review");
}

// A small outlined tag (.tag), accent-coloured for "Recommended"; returns its width.
float tag_at(Ui& ui, const std::string& label, float x, float cy, bool accent_on) {
    const float size = 0.72f * R;
    const float w = draw::measure(ui, Face::regular, label, size) + 0.9f * R + 2.0f, h = size + 0.55f * R;
    ui.list->bordered_rect({x, cy - h * 0.5f, w, h}, 0.4f * R, Color{0, 0, 0, 0}, 1.0f, accent_on ? accent : line2);
    draw::text(ui, Face::regular, label, x + 0.45f * R + 1.0f, draw::baseline(cy, size), size, accent_on ? accent : muted);
    return w;
}

class Convert : public Overlay {
public:
    Entry entry;                 // the first (or only) one
    std::vector<Entry> entries;  // several games (a selection): a job each
    // A dump (open_dump): the source is a game of the console's by title ID
    // ("next": the next game that starts), and nothing is deleted, hidden or installed.
    bool dump = false;
    std::string game_id, game_title, game_version;
    bool game_icon = false, game_running = false;
    bool next() const { return dump && game_id == "next"; }
    // Plans are kept by the source's path (a dump's stand-in path).
    std::string key_of(const JsonValue& sp) const { return dump ? entry.path : sp["input"].str(); }
    std::map<std::string, JsonValue> inspects;    // by path
    std::map<std::string, std::string> problems;  // by path: could not be read
    std::map<std::string, JsonValue> plans;       // by path, for plan_key
    std::map<std::string, std::string> plan_errs;
    std::string to = "ffpkg";
    std::string step = "format";
    std::string first_to;     // the format it opened with
    bool picked = false;      // a format chosen on a card stays; until then, packs keep the game's own format
    std::string dest;
    JsonValue inspect;
    std::string problem;
    int level = 1;  // index: 1 / 6 / 9
    int pkg_comp = 0; // index: stored / kraken
    bool install = false; // FPKG: install it when done, then delete it (ConvertDialog.tsx)
    bool keep_pkg = false; // ...or keep it
    bool drop_bp = true;   // ...and remove the game's ShadowMount+ backports (shown when it has one)
    bool hide_inst = true; // ...and hide an image ShadowMount+ mounts from where it is (shown when one is)
    int profile = 0;
    int lz4_level = 1;  // index: 1 / 9 / 12
    int zstd_level = 1; // index: 1 / 5 / 19
    std::string packs_want;  // "none" | "lz4" | "zstd"; "": as the games are
    bool ampr = true, verify = true, del = false, hide = false, over = false;
    bool bc1 = false; // smaller home-screen pictures (opt-in; not for PS4 games)
    // A package keeps an AMPR emulator the game carries (issue #7: left out by default).
    bool keep_ampr = false;
    // The game's update, merged into it (one game, not several, not a dump; never remembered).
    std::string update;
    bool update_shown() const { return !many() && !dump; }
    std::string name;
    int where = 0;  // index into on-choices
    JsonValue plan;
    std::string plan_key, requested_key, pending_key;
    std::string plan_err;
    float pending_t = 0.0f, waited = 0.0f;
    bool waiting = false;
    std::string msg;
    bool msg_err = false, busy = false;
    bool started = false;
    bool refocus = true;  // a new step: its first choice takes the focus
    std::vector<std::string> steps_now = {"format"};
    Sheet sheet;

    std::vector<std::pair<std::string, std::string>> on_choices(App& app) const {
        std::vector<std::pair<std::string, std::string>> out = {{"", t("This engine")}};
        for (const auto& e : app.peers["engines"].items())
            if (e["paired"].boolean() && e["reachable"].boolean()) out.push_back({e["id"].str(), e["name"].str()});
        return out;
    }

    void start(App& app) {
        started = true;
        if (dump) return;  // nothing to read: the game is read once it runs
        const int k = key;
        for (const auto& e : entries) {
            const std::string path = e.path;
            app.api("GET", url("/api/inspect", {{"path", path}}), JsonValue(),
                    [this, &app, k, path](const Reply& r) {
                        if (!app.overlay_alive(k)) return;
                        if (r.ok())
                            inspects[path] = r.json;
                        else
                            problems[path] = t_msg(r.error());
                        if (path == entry.path) {
                            if (r.ok()) inspect = r.json;
                            else if (entries.size() == 1) problem = t_msg(r.error());
                        }
                    },
                    1, 600000);
        }
    }

    bool many() const { return entries.size() > 1; }
    static std::string format_of(const Entry& e) { return e.game ? "folder" : e.kind; }
    // The packs a game has now ("none" until it has been read).
    std::string packs_of(const Entry& e) const {
        auto it = inspects.find(e.path);
        if (it == inspects.end()) return "none";
        return it->second["lz4_packed"].boolean() ? "lz4" : it->second["zstd_packed"].boolean() ? "zstd" : "none";
    }
    // The packs all of them have, or "mixed" (left as they are).
    std::string now_packs() const {
        const std::string first = packs_of(entries.front());
        for (const auto& e : entries)
            if (packs_of(e) != first) return "mixed";
        return first;
    }
    bool any_shared() const { return std::any_of(entries.begin(), entries.end(), [](const Entry& e) { return e.shared; }); }
    bool any_ps4(App& app) const {
        if (dump) return false;  // PS4 games are not dumped
        for (const auto& e : entries)
            if (const Meta* m = app.meta(e.path, e.mtime, e.size); m && m->platform == "ps4") return true;
        return false;
    }
    // The format all of them share ("" when they differ): converting to it changes only the packs.
    std::string one_format() const {
        for (const auto& e : entries)
            if (format_of(e) != format_of(entries.front())) return "";
        return format_of(entries.front());
    }
    // A clean package (issue #7): installed, the game reads with the console's
    // own APR, so the AMPR emulator it carries is left out and its packs unpacked.
    bool clean(App& app) const { return to == "fpkg" && !any_ps4(app) && !keep_ampr; }
    // zstd packs are for PS5 games in a folder or an image.
    std::vector<std::string> pack_choices(App& app) const {
        if (now_packs() == "mixed" || clean(app)) return {};
        std::vector<std::string> out = {"none", "lz4"};
        if (!any_ps4(app) && to != "fpkg") out.push_back("zstd");
        return out;
    }
    std::string packs(App& app) const {
        const std::string now = now_packs();
        if (now == "mixed") return now;
        if (clean(app)) return "none";
        const std::string w = packs_want.empty() ? now : packs_want;
        const auto c = pack_choices(app);
        return std::find(c.begin(), c.end(), w) != c.end() ? w : now;
    }

    // A PS5 package can go straight to the console's installer.
    bool installable(App& app) const { return to == "fpkg" && app.is_ps5() && !any_ps4(app) && !dump; }

    // The choices the last conversion was queued with (issue #6, prefs
    // "convertLast", ConvertDialog.tsx): the next one starts from them. Never
    // the source's deletion nor its check (that one always starts on), and
    // never unpacking (it depends on the game); a format the games already
    // are falls back to the default.
    bool remembered = false;
    static std::vector<std::string> profile_ids(App& app) {
        std::vector<std::string> ids = {"auto"};
        for (const auto& pr : app.info["lz4_profiles"].items()) ids.push_back(pr["id"].str());
        ids.push_back("scan");
        return ids;
    }
    template <typename T, std::size_t N>
    static int index_of(const T& v, const T (&list)[N], int fallback) {
        for (std::size_t i = 0; i < N; ++i)
            if (list[i] == v) return static_cast<int>(i);
        return fallback;
    }
    void recall(App& app) {
        const JsonValue& l = app.prefs["convertLast"];
        if (!l.is_object()) return;
        remembered = true;
        const std::string last_to = l["to"].str();
        const bool known = std::any_of(std::begin(kFormats), std::end(kFormats), [&](const Format& f) { return last_to == f.value; });
        const bool all_same = std::all_of(entries.begin(), entries.end(), [&](const Entry& e) { return format_of(e) == last_to; });
        if (known && !all_same) {
            to = last_to;
            picked = true;
        }
        static const std::int64_t levels[] = {1, 6, 9}, lz4_levels[] = {1, 9, 12}, zstd_levels[] = {1, 5, 19};
        if (l.has("level")) level = index_of(l["level"].integer(), levels, 1);
        // pkgComp is not brought back: Kraken packages do not start on the console yet.
        if (l.has("lz4Level")) lz4_level = index_of(l["lz4Level"].integer(), lz4_levels, 1);
        if (l.has("zstdLevel")) zstd_level = index_of(l["zstdLevel"].integer(), zstd_levels, 1);
        const auto ids = profile_ids(app);
        const auto it = std::find(ids.begin(), ids.end(), l["profile"].str());
        profile = it == ids.end() ? 0 : static_cast<int>(it - ids.begin());
        const std::string p = l["packs"].str();
        if (p == "lz4" || p == "zstd") packs_want = p;
        if (l.has("ampr")) ampr = l["ampr"].boolean();
        bc1 = l["bc1"].boolean();
        install = l["install"].boolean();
        keep_pkg = l["keepPkg"].boolean();
        keep_ampr = l["keepAmpr"].boolean();
    }
    void remember(App& app) {
        static const int levels[] = {1, 6, 9}, lz4_levels[] = {1, 9, 12}, zstd_levels[] = {1, 5, 19};
        const auto ids = profile_ids(app);
        JsonValue l = JsonValue::object();
        l.set("to", to);
        l.set("level", levels[std::clamp(level, 0, 2)]);
        l.set("pkgComp", pkg_comp == 1 ? "kraken" : "stored");
        l.set("profile", ids[static_cast<std::size_t>(std::clamp(profile, 0, static_cast<int>(ids.size()) - 1))]);
        l.set("lz4Level", lz4_levels[std::clamp(lz4_level, 0, 2)]);
        l.set("zstdLevel", zstd_levels[std::clamp(zstd_level, 0, 2)]);
        if (packs_want == "lz4" || packs_want == "zstd") l.set("packs", packs_want);
        l.set("ampr", ampr);
        l.set("bc1", bc1);
        l.set("keepPkg", keep_pkg);
        if (keep_ampr) l.set("keepAmpr", true); // the switch shows again while it is on
        // Installing is remembered only from a conversion to FPKG that offered it.
        const JsonValue& before = app.prefs["convertLast"];
        if (installable(app)) l.set("install", install);
        else if (before.is_object() && before.has("install")) l.set("install", before["install"].boolean());
        app.prefs.set("convertLast", std::move(l));
    }
    // Back to the defaults; the next conversion starts from them too.
    void use_defaults(App& app) {
        to = first_to;
        picked = false;
        packs_want.clear();
        level = 1;
        pkg_comp = 0;
        profile = 0;
        lz4_level = 1;
        zstd_level = 1;
        ampr = true;
        bc1 = false;
        verify = true;
        install = false;
        keep_pkg = false;
        keep_ampr = false;
        remembered = false;
        refocus = true;  // the row is gone: the chosen format takes the focus
        app.prefs.set("convertLast", JsonValue());
        app.save_prefs();
        app.toast(t("Back to the default choices"), App::Toast::ok);
    }

    // The games that get a job: several games leave out those already in the target format.
    std::vector<Entry> work(App& app) {
        const JsonValue s = spec(app, entry, nullptr);
        std::vector<Entry> out;
        for (const auto& e : entries)
            if (format_of(e) != s["to"].str() || s["lz4"].boolean() || s["lz4_unpack"].boolean() || s["zstd"].boolean() ||
                s["zstd_unpack"].boolean() || s.has("update"))
                out.push_back(e);
        return out;
    }
    // Every job's spec, and a key that changes with any of them.
    std::vector<JsonValue> specs(App& app, std::string* key_out) {
        std::vector<JsonValue> out;
        std::string key_all;
        for (const auto& e : work(app)) {
            std::string k;
            out.push_back(spec(app, e, &k));
            key_all += k + "\n";
        }
        if (key_out) *key_out = key_all;
        return out;
    }

    JsonValue spec(App& app, const Entry& e, std::string* key_out) {
        const std::string now = now_packs(), p = packs(app);
        const bool lz4_on = p == "lz4" && now != "lz4", zstd_on = p == "zstd" && now != "zstd";
        const bool unpack_on = now == "lz4" && p == "none", zunpack_on = now == "zstd" && p == "none";
        const std::string target = to;
        const bool install_on = install && installable(app);
        // A source an update was merged into is never deleted (the output is a different game version).
        const bool update_on = update_shown() && !update.empty();
        const bool del_on = !any_shared() && del && !install_on && !update_on;
        const bool hide_hidden = e.kind == "fpkg" || is_hidden_name(e.name) || del_on || target == "fpkg" || e.shared;
        static const int levels[] = {1, 6, 9};
        static const int lz4_levels[] = {1, 9, 12};
        std::vector<std::string> profiles = {"auto"};
        for (const auto& pr : app.info["lz4_profiles"].items()) profiles.push_back(pr["id"].str());
        profiles.push_back("scan");
        JsonValue s = JsonValue::object();
        if (dump) {
            // A dump names its game, not an input (the engine reads the game's tree).
            s.set("kind", "convert");
            s.set("game", game_id);
            s.set("to", target);
            s.set("output_dir", dest);
            std::string n = next() ? std::string() : name;
            while (!n.empty() && n.back() == ' ') n.pop_back();
            s.set("output_name", n);
            s.set("level", levels[std::clamp(level, 0, 2)]);
            s.set("pkg_compression", pkg_comp == 1 ? "kraken" : "stored");
            s.set("lz4", lz4_on);
            s.set("lz4_profile", profiles[static_cast<std::size_t>(std::clamp(profile, 0, static_cast<int>(profiles.size()) - 1))]);
            s.set("lz4_level", lz4_levels[std::clamp(lz4_level, 0, 2)]);
            if (zstd_on) {
                static const int zstd_levels[] = {1, 5, 19};
                s.set("zstd", true);
                s.set("zstd_level", zstd_levels[std::clamp(zstd_level, 0, 2)]);
            }
            s.set("overwrite", over);
            s.set("ampr_emu", ampr ? "auto" : "off");
            if (bc1) s.set("bc1_pictures", true);
            if (target == "fpkg" && keep_ampr) s.set("keep_ampr_emu", true);
            if (key_out) *key_out = s.dump();
            return s;
        }
        s.set("input", e.path);
        s.set("to", target);
        s.set("output_dir", dest);
        std::string n = many() ? std::string() : name;
        while (!n.empty() && n.back() == ' ') n.pop_back();
        s.set("output_name", n);
        s.set("level", levels[std::clamp(level, 0, 2)]);
        s.set("pkg_compression", pkg_comp == 1 && !any_ps4(app) ? "kraken" : "stored");
        s.set("install_after", install_on);
        s.set("keep_package", install_on && keep_pkg);
        s.set("lz4", lz4_on);
        s.set("lz4_unpack", unpack_on);
        s.set("lz4_profile", profiles[static_cast<std::size_t>(std::clamp(profile, 0, static_cast<int>(profiles.size()) - 1))]);
        s.set("lz4_level", lz4_levels[std::clamp(lz4_level, 0, 2)]);
        if (zstd_on || zunpack_on) {
            static const int zstd_levels[] = {1, 5, 19};
            s.set("zstd", zstd_on);
            s.set("zstd_level", zstd_levels[std::clamp(zstd_level, 0, 2)]);
            s.set("zstd_unpack", zunpack_on);
        }
        s.set("delete_source", del_on);
        s.set("verify", verify);
        s.set("overwrite", over);
        s.set("ampr_emu", ampr ? "auto" : "off");
        s.set("hide_source", !hide_hidden && hide && !del_on);
        if (bc1 && !any_ps4(app)) s.set("bc1_pictures", true);
        if (target == "fpkg" && keep_ampr) s.set("keep_ampr_emu", true);
        if (update_on) s.set("update", update);
        if (key_out) *key_out = s.dump();
        return s;
    }

    static bool has_backport(const JsonValue& p) { return !p["backports"].items().empty(); }
    static bool sees(const JsonValue& p) { return p["shadowmount_sees"].boolean(); }
    // The backports and ShadowMount+ are this engine's: not offered when another engine converts.
    bool installs_here(App& app) const {
        if (!installable(app) || !install) return false;
        const auto choices = on_choices(app);
        const bool where_hidden = choices.size() < 2 || any_shared() || dump;
        return where_hidden || choices[static_cast<std::size_t>(std::clamp(where, 0, static_cast<int>(choices.size()) - 1))].first.empty();
    }
    bool backport_shown(App& app) const {
        if (!installs_here(app)) return false;
        for (const auto& [path, p] : plans)
            if (has_backport(p)) return true;
        return false;
    }
    // ShadowMount+ keeps mounting the image over the installed game: hidden once installed.
    bool hide_inst_shown(App& app) const {
        if (!installs_here(app)) return false;
        for (const auto& [path, p] : plans)
            if (sees(p)) return true;
        return false;
    }

    void go(App& app) {
        std::string key_now;
        const std::vector<JsonValue> all = specs(app, &key_now);
        const bool drop = backport_shown(app) && drop_bp;
        const bool hide_now = hide_inst_shown(app) && hide_inst;
        const bool ready = plan_key == key_now && plan_err.empty() && !plans.empty();
        if (busy || !ready || !problem.empty()) return;
        // The games the engine has a plan for (the others say why in the list).
        std::vector<JsonValue> todo;
        JsonValue needs = JsonValue::array();
        std::vector<std::string> need_ids;
        for (const auto& sp : all) {
            auto it = plans.find(key_of(sp));
            if (it == plans.end()) continue;
            todo.push_back(sp);
            if (drop && has_backport(it->second)) todo.back().set("remove_backport", true);
            if (hide_now && sees(it->second)) todo.back().set("hide_source", true);
            for (const auto& d : it->second["needs"].items())
                if (std::find(need_ids.begin(), need_ids.end(), d["id"].str()) == need_ids.end()) {
                    need_ids.push_back(d["id"].str());
                    needs.push(d);
                }
        }
        JsonValue need_plan = JsonValue::object();
        need_plan.set("needs", needs);
        busy = true;
        const auto choices = on_choices(app);
        const bool where_hidden = choices.size() < 2 || any_shared() || dump;  // a dump runs where its game is
        const std::string on = where_hidden ? "" : choices[static_cast<std::size_t>(std::clamp(where, 0, static_cast<int>(choices.size()) - 1))].first;
        const std::string engine_name =
            on.empty() ? "" : choices[static_cast<std::size_t>(std::clamp(where, 0, static_cast<int>(choices.size()) - 1))].second;
        const int k = key;
        const bool several = many();
        const bool next_dump = next();
        auto submit = [this, &app, todo, on, engine_name, k, several, next_dump] {
            if (!app.overlay_alive(k)) return;
            struct Count {
                std::size_t left = 0;
                std::vector<std::string> outputs, failed;
            };
            auto count = std::make_shared<Count>();
            count->left = todo.size();
            const std::string path = on.empty() ? "/api/jobs" : "/api/peers/" + url_encode(on) + "/jobs";
            const std::string dest_now = dest;
            for (const auto& sp : todo) {
                const std::string input = key_of(sp);
                app.api("POST", path, sp, [this, &app, on, engine_name, k, several, count, input, dest_now, next_dump](const Reply& r) {
                    // A next-game dump has no output yet: its placeholder.
                    if (r.ok())
                        count->outputs.push_back(next_dump ? t("Next game that starts") : base(r.json["spec"]["output"].str()));
                    else
                        count->failed.push_back((several ? base(input) + ": " : std::string()) + t_msg(r.error()));
                    if (--count->left) return;
                    if (!app.overlay_alive(k)) return;
                    busy = false;
                    if (count->outputs.empty()) {
                        msg = count->failed.empty() ? std::string() : count->failed[0];
                        msg_err = true;
                        return;
                    }
                    // A dump's folder is remembered apart: Convert keeps "next to the source" and its engine.
                    if (dump) {
                        app.prefs.set("dumpDest", dest_now);
                    } else {
                        app.prefs.set("dest", dest_now);
                        app.prefs.set("convertOn", on);
                    }
                    remember(app);
                    app.save_prefs();
                    app.close(this);
                    if (dump) app.load_installed_games();
                    const std::string out = count->outputs.size() == 1
                                                ? count->outputs[0]
                                                : plural(static_cast<long long>(count->outputs.size()), "{n} job", "{n} jobs");
                    app.toast(engine_name.empty() ? t("Queued: {name}", {{"name", out}})
                                                  : t("Queued on {engine}: {name}", {{"engine", engine_name}, {"name", out}}),
                              App::Toast::ok);
                    if (!count->failed.empty())
                        app.toast(count->failed.size() > 1
                                      ? t("{first} (and {n} more)", {{"first", count->failed[0]},
                                                                      {"n", std::to_string(count->failed.size() - 1)}})
                                      : count->failed[0],
                                  App::Toast::bad);
                    if (several) app.stop_selecting();
                    app.refresh_jobs(true);
                }, 0, 60000);
            }
        };
        // Components are the converting engine's own: only this engine's are fetched from here.
        if (on.empty()) {
            app.get_needs(need_plan, "This conversion needs {name}, which isn't downloaded yet.", [this, &app, submit, k](bool ok) {
                if (!app.overlay_alive(k)) return;
                if (!ok) {
                    busy = false;
                    msg = t("Not queued: a component is needed.");
                    msg_err = false;
                    return;
                }
                submit();
            });
        } else {
            submit();
        }
    }

    // The game's update: none, or a dump folder, image or package chosen in the picker.
    void pick_update(App& app) {
        const int k = key;
        auto set = [this, &app, k](const std::string& v) {
            if (!app.overlay_alive(k)) return;
            update = v;
        };
        std::vector<Choice> items;
        Choice none;
        none.label = t("None");
        none.sub = t("Convert the game as it is");
        none.selected = update.empty();
        none.act = [set] { set(""); };
        items.push_back(none);
        if (!update.empty()) {
            Choice now;
            now.label = base(update);
            now.sub = app.shown_path(update);
            now.selected = true;
            now.act = [] {};
            items.push_back(now);
        }
        Choice more;
        more.label = t("Choose the update\xE2\x80\xA6");
        const std::string from = !update.empty() ? dir(update) : dir(entry.path);
        more.act = [&app, set, from] { app.open_dest(nullptr, "update", from, set); };
        items.push_back(more);
        choose(app, t("Game update"), std::move(items));
    }

    void pick_dest(App& app) {
        std::vector<Choice> items;
        const int k = key;
        auto set = [this, &app, k](const std::string& v) {
            if (!app.overlay_alive(k)) return;
            dest = v;
            if (!v.empty()) app.remember_folder(v);
        };
        if (!any_shared() && !dump) {  // a dump's source is the game: no folder next to it
            Choice c;
            c.label = many() ? t("Next to each source") : t("Next to the source");
            c.selected = dest.empty();
            c.act = [set] { set(""); };
            items.push_back(c);
        }
        const std::string here = app.here_name();
        std::vector<std::pair<std::string, std::vector<Choice>>> groups = {{here, {}}};
        auto group_of = [&](const std::string& who) -> std::vector<Choice>& {
            for (auto& g : groups)
                if (g.first == who) return g.second;
            groups.push_back({who, {}});
            return groups.back().second;
        };
        auto on_engine = [&app](const std::string& p) {
            const std::string s = app.shown_path(p);
            const std::size_t i = s.find(": ");
            return starts_with(p, "/peer/") && i != std::string::npos ? s.substr(i + 2) : s;
        };
        for (const auto& l : app.locations.items()) {
            const bool peer = !l["peer"].str().empty();
            Choice c;
            c.label = short_place(peer ? l["place"].str() : l["label"].str());
            c.sub = on_engine(l["path"].str());
            c.selected = dest == l["path"].str();
            const std::string p = l["path"].str();
            c.act = [set, p] { set(p); };
            group_of(peer ? l["engine"].str() : here).push_back(c);
        }
        for (const auto& p : app.recent()) {
            if (!app.root_of(p)) continue;
            bool listed = false;
            for (const auto& l : app.locations.items()) listed = listed || l["path"].str() == p;
            if (listed) continue;
            const JsonValue* pd = app.peer_drive_of(p);
            Choice c;
            c.label = base(p);
            c.sub = on_engine(p);
            c.selected = dest == p;
            c.act = [set, p] { set(p); };
            group_of(pd ? (*pd)["engine"].str() : here).push_back(c);
        }
        int shown = 0;
        for (const auto& g : groups) shown += g.second.empty() ? 0 : 1;
        for (auto& g : groups) {
            if (g.second.empty()) continue;
            if (shown > 1) {
                Choice h;
                h.heading = true;
                h.label = g.first;
                items.push_back(h);
            }
            for (auto& c : g.second) items.push_back(std::move(c));
        }
        Choice more;
        more.label = t("Choose a folder\xE2\x80\xA6");
        const std::string from = !dest.empty() ? dest : dump ? std::string("/data") : dir(entry.path);
        more.act = [&app, set, from] { app.open_dest(nullptr, "pick", from, set); };
        items.push_back(more);
        choose(app, t("Save to"), std::move(items));
    }

    void go_to(const std::string& s) {
        if (s == step) return;
        step = s;
        msg.clear();
        refocus = true;
    }
    int at() const {
        const auto it = std::find(steps_now.begin(), steps_now.end(), step);
        return it == steps_now.end() ? 0 : static_cast<int>(it - steps_now.begin());
    }
    void move(int d) {
        const int n = at() + d;
        if (n >= 0 && n < static_cast<int>(steps_now.size())) go_to(steps_now[static_cast<std::size_t>(n)]);
    }

    // Room where the output goes (and how big the games are).
    std::string room(App& app) {
        if (plans.empty()) return "";
        auto it = plans.find(entry.path);
        std::string out = (it != plans.end() ? it->second : plans.begin()->second)["output"].str();
        if (out.empty() && dump) out = dest;  // a next-game dump is named only when a game starts: its folder
        double need = 0;
        for (const auto& e : work(app)) {
            auto in = inspects.find(e.path);
            if (in != inspects.end()) need += in->second["bytes"].number();
        }
        if (const JsonValue* r = app.root_of(out))
            return t("{size} free on {drive}", {{"size", bytes((*r)["free"].number())}, {"drive", app.drive_name((*r)["root"].str())}}) +
                   (need > 0 ? " \xC2\xB7 " + (many() ? t("the games are {size} unpacked", {{"size", bytes(need)}})
                                                      : t("the game is {size} unpacked", {{"size", bytes(need)}}))
                             : "");
        if (const JsonValue* srv = app.server_of(out)) return App::on_server_text(*srv);
        return "";
    }
    std::string dest_label(App& app) const {
        if (dest.empty()) return many() ? t("Next to each source") : t("Next to the source");
        for (const auto& l : app.locations.items())
            if (l["path"].str() == dest) return place_label(l["label"].str());
        return app.shown_path(dest);
    }

    // A note in the warning colour; returns the height it took.
    static float note(Ui& ui, const std::string& text, float x, float y, float w) {
        if (text.empty()) return 0.0f;
        return 0.5f * R + draw::paragraph(ui, Face::regular, text, x, y + 0.5f * R, w, 0.88f * R, 0.88f * 1.45f * R, warn);
    }
    // An indented group (.indent): the line to its left.
    static void indent_line(Ui& ui, float x, float top, float bottom) {
        ui.list->rounded_rect({x + 1.25f * R, top, 2.0f, bottom - top - 0.5f * R}, 0.0f, line);
    }

    void build(Ui& ui, App& app) override {
        if (!started) start(app);
        // The plans for the current choices, asked 150 ms after they change.
        std::string key_now;
        const std::vector<JsonValue> all = specs(app, &key_now);
        const JsonValue s = spec(app, entry, nullptr);  // the choices every job shares
        if (key_now != pending_key) {
            pending_key = key_now;
            pending_t = 0.0f;
        }
        pending_t += ui.dt;
        if (waiting) waited += ui.dt;
        if (!all.empty() && pending_key != requested_key && pending_t > 0.15f) {
            requested_key = pending_key;
            waiting = true;
            waited = 0.0f;
            const int k = key;
            const std::string want = requested_key;
            auto got = std::make_shared<std::pair<std::map<std::string, JsonValue>, std::map<std::string, std::string>>>();
            auto left = std::make_shared<std::size_t>(all.size());
            auto finish = [this, want, got] {
                waiting = false;
                waited = 0.0f;
                plans = got->first;
                plan_errs = got->second;
                plan_key = want;
                auto it = plans.find(entry.path);
                plan = it != plans.end() ? it->second : JsonValue();
                plan_err = many() ? (plans.empty() ? t("None of these can be converted this way.") : std::string())
                                  : (plan_errs.count(entry.path) ? plan_errs[entry.path] : std::string());
                msg.clear();
            };
            for (const auto& sp : all) {
                const std::string input = key_of(sp);
                app.api("POST", "/api/plan", sp, [this, &app, k, want, got, left, input, finish](const Reply& r) {
                    if (!app.overlay_alive(k)) return;
                    if (want != requested_key) return;  // the choices changed meanwhile
                    if (r.ok())
                        got->first[input] = r.json;
                    else
                        got->second[input] = t_msg(r.error());
                    if (--*left == 0) finish();
                }, Engine::kSlow, 600000);
            }
        }
        const std::string target = to;
        // Nothing changes: the games' own format and packs.
        const std::string nothing = all.empty() ? t("Already {format}: choose other asset packs, or another format.",
                                                    {{"format", format_label(target)}})
                                                : std::string();
        const bool plan_ready = nothing.empty() && plan_key == key_now && plan_err.empty() && !plans.empty();
        const std::string now = now_packs(), packs_now = packs(app);
        const bool lz4_on = s["lz4"].boolean(), unpack_on = s["lz4_unpack"].boolean();
        const bool zstd_on = s["zstd"].boolean(), zunpack_on = s["zstd_unpack"].boolean();
        const bool del_on = s["delete_source"].boolean();
        bool hide_hidden = true;
        for (const auto& e : entries)
            hide_hidden = hide_hidden && (e.kind == "fpkg" || is_hidden_name(e.name) || del_on || target == "fpkg" || e.shared || dump);
        const bool ampr_hidden = target == "fpkg" || packs_now == "lz4" || packs_now == "zstd";  // packs bring their emulator
        bool ampr_needed = false, any_unsigned = false, ampr_known = false;
        for (const auto& [path, p] : plans) {
            ampr_needed = ampr_needed || p["ampr_needed"].boolean();
            ampr_known = ampr_known || p.has("ampr_needed");
            any_unsigned = any_unsigned || p["unsigned_executables"].number() > 0;
        }
        // A dump of a game not running yet (or of the next game): whether it
        // needs the emulator is known only once it runs, so it is offered anyway.
        const bool ampr_unknown = dump && !ampr_known;
        const bool ampr_shown = !ampr_hidden && (ampr_needed || ampr_unknown);
        // A package of a game that carries an AMPR emulator or its packs: leave them out, or keep them.
        bool carries = now != "none" && now != "mixed";
        for (const auto& [path, p] : plans)
            carries = carries || p["ships_emulator"].boolean() || p["lz4_packs"].boolean() || p["zstd_packs"].boolean();
        const bool keep_ampr_shown = target == "fpkg" && !any_ps4(app) && !dump && (carries || keep_ampr);
        const auto choices = on_choices(app);
        const bool where_hidden = choices.size() < 2 || any_shared() || dump;
        const auto pchoices = pack_choices(app);

        // What each step holds; empty ones are left out.
        const bool comp_shown = target == "ffpfsc" || (target == "fpkg" && !any_ps4(app));
        const bool update_on = update_shown() && !update.empty();
        const bool del_shown = !any_shared() && !dump && !update_on && !(installable(app) && install);
        const bool has_options = comp_shown || lz4_on || zstd_on || ampr_shown || keep_ampr_shown || !any_ps4(app) || // PS5 games: the pictures switch
                                 update_shown();
        const bool has_after = installable(app) || del_shown || !hide_hidden;
        steps_now.clear();
        for (const char* st : kSteps) {
            const std::string sn = st;
            if ((sn == "options" && !has_options) || (sn == "after" && !has_after)) continue;
            steps_now.push_back(sn);
        }
        const int at_now = at();
        const std::string cur = steps_now[static_cast<std::size_t>(at_now)];
        const bool last = at_now == static_cast<int>(steps_now.size()) - 1;
        if (refocus) {
            ui.reset_focus();
            refocus = false;
        }

        {
            // The game's name after the title.
            const Meta* m0 = dump ? nullptr : app.meta(entry.path, entry.mtime, entry.size);
            sheet.title_aside = next() ? t("Next game that starts")
                                : dump ? (game_title.empty() ? game_id : game_title)
                                : many() ? plural(static_cast<long long>(entries.size()), "{n} game", "{n} games")
                                : m0 && !m0->title.empty() ? m0->title : entry.name;
        }
        sheet.begin(ui, dump ? t("Dump") : t("Convert"), "", Sheet::Size::wide, true);
        const float x = sheet.x(), w = sheet.w();
        float y = sheet.content_top();
        {
            float sx = x;
            const float cy = y + 0.75f * R;
            for (std::size_t i = 0; i < steps_now.size(); ++i) {
                const int ii = static_cast<int>(i);
                const bool is_cur = ii == at_now, done = ii < at_now;
                if (i > 0) {
                    ui.list->rounded_rect({sx, cy - 0.5f, 1.4f * R, 1.0f}, 0.0f, line2);
                    sx += 1.4f * R + 0.9f * R;
                }
                const Rect c{sx, cy - 0.75f * R, 1.5f * R, 1.5f * R};
                ui.list->bordered_rect(c, 0.75f * R, is_cur ? accent : Color{0, 0, 0, 0}, 1.0f, is_cur || done ? accent : line2);
                const std::string n = done ? "\xE2\x9C\x93" : std::to_string(i + 1);
                draw::text(ui, Face::regular, n, c.cx() - draw::measure(ui, Face::regular, n, 0.78f * R) * 0.5f,
                           draw::baseline(cy, 0.78f * R), 0.78f * R, is_cur ? style::text : done ? accent : dim);
                sx += 1.5f * R + 0.45f * R;
                const std::string lab = step_label(steps_now[i]);
                sx += draw::text(ui, is_cur ? Face::semibold : Face::regular, lab, sx, draw::baseline(cy, 0.9f * R), 0.9f * R,
                                 is_cur ? style::text : done ? muted : dim);
                sx += 0.9f * R;
            }
            y += 1.5f * R + 0.8f * R;
            draw::hline(ui, x - 1.5f * R, y, w + 3.0f * R, line);
            y += 0.6f * R;
        }
        const float body_top = y;

        if (cur == "format") {
            if (!pchoices.empty()) {
                std::vector<std::string> labels;
                int idx = 0;
                for (std::size_t i = 0; i < pchoices.size(); ++i) {
                    const std::string& p = pchoices[i];
                    labels.push_back((p == "none" ? t("None") : p == "lz4" ? std::string("LZ4") : std::string("zstd")) +
                                     (p == now ? " \xC2\xB7 " + t("as now") : std::string()));
                    if (p == packs_now) idx = static_cast<int>(i);
                }
                const std::string hint =
                    packs_now == "lz4" ? (now == "zstd" ? t("Replaces the zstd packs; both AMPR emulators read LZ4 packs")
                                                        : t("For ampr_emu games; both AMPR emulators read them"))
                    : packs_now == "zstd" ? (now == "lz4" ? t("Replaces the LZ4 packs with smaller zstd ones; read only by ampr-emu-ng, which goes into the game")
                                                          : t("Smaller than LZ4 and faster to make; read only by ampr-emu-ng, which goes into the game"))
                    : unpack_on  ? t("Turns the packs back into ordinary files; ampr_emu's runtime stays in fakelib")
                    : zunpack_on ? t("Turns the packs back into ordinary files; ampr-emu-ng stays in fakelib")
                                 : t("Big files that hold the game's small ones, read by an AMPR emulator");
                bool changed = false;
                y += choice_row(ui, "cv:packs", x, y, w, t("Asset packs"), hint, labels, &idx, &changed);
                if (changed) {
                    packs_want = pchoices[static_cast<std::size_t>(std::clamp(idx, 0, static_cast<int>(pchoices.size()) - 1))];
                    // Packs a game in its own format (exFAT stays exFAT) until a format is picked; a package is converted anyway.
                    const std::string own = one_format();
                    if (!picked && !dump && !own.empty() && own != "fpkg") to = packs_want == now ? first_to : own;
                }
            }
            y += section(ui, many() ? t("Convert {n} games to", {{"n", std::to_string(entries.size())}}) : t("Convert to"),
                         x + 0.1f * R, y, pchoices.empty() ? 0.2f : 0.6f);
            const std::string same = one_format();
            const float tile_w = (w - 1.0f * R) / 3.0f;
            for (std::size_t row = 0; row * 3 < std::size(kFormats); ++row) {
                float th = 0.0f;
                for (std::size_t c = row * 3; c < row * 3 + 3; ++c)
                    th = std::max(th, 1.0f * R * 1.45f + draw::paragraph_height(ui, Face::regular, t(kFormats[c].hint), tile_w - 1.8f * R,
                                                                                0.8f * R, 0.8f * 1.45f * R));
                const float h = std::max(5.6f * R, th + 1.4f * R + 2.0f);
                for (std::size_t c = row * 3; c < row * 3 + 3; ++c) {
                    const Format& f = kFormats[c];
                    const Rect r{x + static_cast<float>(c - row * 3) * (tile_w + 0.5f * R), y, tile_w, h};
                    const bool sel = target == f.value;
                    ui.list->bordered_rect(r, 0.75f * R, sel ? accent.with_alpha(0.12f) : field, sel ? 2.0f : 1.0f, sel ? accent : line2);
                    const float ty = r.y + (h - th) * 0.5f;
                    const float bl = draw::baseline(ty + 0.725f * R, 1.0f * R);
                    float lx = r.x + 0.9f * R;
                    lx += draw::text(ui, Face::semibold, f.label, lx, bl, 1.0f * R, style::text) + 0.5f * R;
                    if (std::string(f.value) == "ffpkg") lx += tag_at(ui, t("Recommended"), lx, ty + 0.725f * R, true) + 0.35f * R;
                    if (f.value == same) tag_at(ui, t("Current"), lx, ty + 0.725f * R, false);
                    draw::paragraph(ui, Face::regular, t(f.hint), r.x + 0.9f * R, ty + 1.45f * R, tile_w - 1.8f * R, 0.8f * R,
                                    0.8f * 1.45f * R, muted);
                    if (ui.item(Id("fmt") / f.value, r, sel ? kAutofocus : 0u, 0.75f * R)) {
                        to = f.value;
                        picked = true;
                        ui.play(hui::audio::Cue::select);
                        if (steps_now.size() > 1) go_to(steps_now[1]);
                    }
                }
                y += h + 0.5f * R;
            }
            if (packs_now == "zstd")
                y += note(ui, t("Turn off ShadowMount+'s \xE2\x80\x9Cupdate emulators\xE2\x80\x9D: it would swap ampr-emu-ng for "
                                "another emulator that can't read these packs."), x, y - 0.5f * R, w) + 0.5f * R;
            // zstd pass 1 keeps no checkpoints yet: a dump cannot continue from it.
            if (packs_now == "zstd" && dump)
                y += note(ui, t("With zstd packs, closing the game or restarting the engine while it packs starts the dump over."),
                          x, y - 0.5f * R, w) + 0.5f * R;
            if (target == "ffpfsc" && packs_now == "lz4")
                y += note(ui, t("FFPFSC loads slower than exFAT here: the console undoes zlib, then LZ4, and zlib saves little on LZ4 data."),
                          x, y - 0.5f * R, w) + 0.5f * R;
            if (remembered) {
                bool pressed = false;
                y += link_row(ui, "cv:defaults", x, y, w, t("Use the default choices"),
                              t("This starts with the choices of your last conversion"), "", &pressed);
                if (pressed) use_defaults(app);
            }
        } else if (cur == "options") {
            y += section(ui, t("Options for {format}", {{"format", format_label(target)}}), x + 0.1f * R, y, 0.2f);
            // Issue #12: a dumped update merged into the game, one game at the update's version.
            if (update_shown()) {
                const JsonValue& ui_info = plan["update_info"];
                const std::string hint =
                    update_on && ui_info.is_object()
                        ? t("Version {version} over the game's {base}",
                            {{"version", version_text(ui_info["version"].str().empty() ? "?" : ui_info["version"].str())},
                             {"base", version_text(ui_info["base_version"].str().empty() ? "?" : ui_info["base_version"].str())}})
                        : t("Merges the game's update (its dump folder, image or package) into it: one game at the update's version. Experimental.");
                bool pressed = false;
                y += link_row(ui, "cv:update", x, y, w, t("Game update"), hint, update_on ? base(update) : t("None"), &pressed);
                if (pressed) pick_update(app);
            }
            if (target == "ffpfsc")
                y += choice_row(ui, "cv:level", x, y, w, t("Compression"), t("Level 9 matches PS5PKGTool byte for byte"),
                                {t("1 \xC2\xB7 fastest"), t("6 \xC2\xB7 balanced"), t("9 \xC2\xB7 smallest")}, &level);
            // PS4 packages are always written stored.
            if (target == "fpkg" && !any_ps4(app))
                y += choice_row(ui, "cv:pkgcomp", x, y, w, t("Compression"),
                                t("Executables stay uncompressed"),
                                {t("Stored \xC2\xB7 fastest"), t("Kraken \xC2\xB7 smaller")}, &pkg_comp);
            if (target == "fpkg" && !any_ps4(app) && pkg_comp == 1)
                y += note(ui, t("Kraken packages install but do not start on the console yet. Choose Stored to play the game."), x, y, w);
            // The packs themselves are chosen on the Format step; here, how they are made.
            const float ix = x, iw = w;
            if (lz4_on) {
                std::vector<std::string> profiles = {t("Automatic")};
                for (const auto& p : app.info["lz4_profiles"].items()) profiles.push_back(p["label"].str());
                profiles.push_back(t("Scan (untested)"));
                y += choice_row(ui, "cv:profile", ix, y, iw, t("Profile"), t("Automatic uses a console-tested profile when one matches"),
                                profiles, &profile);
                y += choice_row(ui, "cv:lz4level", ix, y, iw, t("LZ4 level"), "",
                                {t("1 \xC2\xB7 fast"), t("9 \xC2\xB7 default"), t("12 \xC2\xB7 smallest")}, &lz4_level);
                const JsonValue& rt = app.info["lz4_runtime"];
                if (rt.is_object() && !rt["present"].boolean())
                    y += draw::paragraph(ui, Face::regular,
                                         t("No ampr_emu runtime yet: only games that ship it can be packed.") + " " + t("Get it in Components"),
                                         ix, y, iw, 0.88f * R, 0.88f * 1.45f * R, warn) + 0.5f * R;
                else if (rt.is_object() && !rt["pinned"].boolean())
                    y += draw::paragraph(ui, Face::regular, t("The runtime file is not the pinned ampr_emu 0.4.2.1 build."), ix, y, iw,
                                         0.88f * R, 0.88f * 1.45f * R, warn) + 0.5f * R;
            }
            if (zstd_on) {
                y += choice_row(ui, "cv:zstdlevel", ix, y, iw, t("zstd level"), "",
                                {t("1 \xC2\xB7 fastest"), t("5 \xC2\xB7 default"), t("19 \xC2\xB7 smallest")}, &zstd_level);
            }
            // Issue #7: an installed package reads with the console's own APR.
            if (keep_ampr_shown)
                y += switch_row(ui, "cv:keepampr", x, y, w, t("Keep the AMPR emulator"),
                                t("An installed package reads with the console's own APR, so an AMPR emulator the game carries is left out and its asset packs unpacked. Keep them only for a package that needs them."),
                                &keep_ampr);
            // ampr_emu for games that use the console's APR (not packages: installed, they have the real one).
            if (ampr_shown)
                y += switch_row(ui, "cv:ampr", x, y, w, t("Add the AMPR emulator"),
                                t("This game uses the console's APR: without an emulator it stops at start from an image or folder"), &ampr);
            // Issue #1: BC1 instead of BC7 for pic0, pic1, pic2; tried on one console so far.
            if (!any_ps4(app))
                y += switch_row(ui, "cv:bc1", x, y, w, t("Smaller home-screen pictures"),
                                t("Encodes the background pictures again as BC1 from their PNGs: about 12 MB less per game, a little less sharp. "
                                  "Experimental: tried on one console."),
                                &bc1);
        } else if (cur == "where") {
            y += section(ui, t("Output"), x + 0.1f * R, y, 0.2f);
            bool pressed = false;
            y += link_row(ui, "cv:dest", x, y, w, t("Save to"), room(app), dest_label(app), &pressed);
            if (pressed) pick_dest(app);
            if (!many() && !next()) {  // a next-game dump is named when a game starts
                y -= 0.5f * R;
                field_row(ui, app, "cv:name", x, &y, w, t("Name"), &name, plan.is_object() ? base(plan["output"].str()) : "");
                y += 0.5f * R;
            }
            y += switch_row(ui, "cv:over", x, y, w, t("Replace the output if it exists"), "", &over);
            if (!where_hidden) {
                std::vector<std::string> labels;
                for (const auto& c : choices) labels.push_back(c.second);
                y += choice_row(ui, "cv:on", x, y, w, t("Convert on"),
                                t("The engine that does the work; the source and the output can be on any paired engine"), labels, &where);
            }
        } else if (cur == "after") {
            y += section(ui, t("When it's done"), x + 0.1f * R, y, 0.2f);
            const float ix = x + 1.25f * R + 0.9f * R + 2.0f, iw = w - (ix - x);
            if (installable(app))
                y += switch_row(ui, "cv:install", x, y, w, t("Install when done"),
                                t("The package goes to the console's installer and is deleted once the installer has read it; it "
                                  "needs room until then"),
                                &install);
            if (installable(app) && install) {
                const float top = y;
                y += switch_row(ui, "cv:keep", ix, y, iw, t("Keep the package"),
                                t("Leaves the .pkg after installing, to install again or elsewhere"), &keep_pkg);
                if (backport_shown(app))
                    y += switch_row(ui, "cv:backport", ix, y, iw, t("Remove the ShadowMount+ backport"),
                                    t("With kstuff running next to ShadowMount+, the installed game starts with the backport too. "
                                      "An image of the game that ShadowMount+ still mounts loses it as well."),
                                    &drop_bp);
                if (hide_inst_shown(app))
                    y += switch_row(ui, "cv:hideinst", ix, y, iw, t("Hide the image from ShadowMount+"),
                                    t("Renames it to .name once installed, so ShadowMount+ stops mounting it over the installed game"),
                                    &hide_inst);
                indent_line(ui, x, top, y);
            }
            if (del_shown)
                y += switch_row(ui, "cv:del", x, y, w, many() ? t("Delete the sources when done") : t("Delete the source when done"),
                                many()                                          ? t("Each one after its conversion succeeds")
                                : entry.kind == "fpkg" || entry.kind == "ffpkg" ? t("Frees {size} after a successful conversion", {{"size", bytes(entry.size)}})
                                                                                : t("Frees its space after a successful conversion"),
                                &del);
            if (del_on) {
                const float top = y;
                y += switch_row(ui, "cv:verify", ix, y, iw, t("Check the output first"),
                                t("Compares every file before deleting; recommended"), &verify);
                indent_line(ui, x, top, y);
            }
            // ShadowMount+ never scans packages, so only images and folders need hiding.
            if (!hide_hidden) {
                bool changed = false;
                y += switch_row(ui, "cv:hide", x, y, w, t("Hide the source from ShadowMount+"),
                                t("Renames it to .name when done, so ShadowMount+ switches to the new image"), &hide, &changed);
                if (changed) {
                    app.prefs.set("hideSource", hide);
                    app.save_prefs();
                }
            }
        } else {
            // Review: one line per step (✕ goes back to it); the source, or the games, on the right.
            const float gap = 1.75f * R;
            const float lw = (w - gap) * 1.25f / 2.25f, rw = w - gap - lw;
            float ly = y + section(ui, t("Review"), x + 0.1f * R, y, 0.2f);
            std::vector<std::string> opt;
            static const int levels[] = {1, 6, 9}, lz4_levels[] = {1, 9, 12}, zstd_levels[] = {1, 5, 19};
            if (update_on) {
                const std::string v = plan["update_info"]["version"].str();
                opt.push_back(v.empty() ? t("Update merged") : t("Update {version} merged", {{"version", version_text(v)}}));
            }
            if (target == "ffpfsc") opt.push_back(t("zlib level {n}", {{"n", std::to_string(levels[std::clamp(level, 0, 2)])}}));
            if (target == "fpkg" && !any_ps4(app)) opt.push_back(pkg_comp == 1 ? t("Kraken") : t("Stored"));
            if (packs_now == "lz4")
                opt.push_back(now == "lz4" ? t("LZ4 packs kept") : t("LZ4 packs, level {n}", {{"n", std::to_string(lz4_levels[std::clamp(lz4_level, 0, 2)])}}));
            if (packs_now == "zstd")
                opt.push_back(now == "zstd" ? t("zstd packs kept") : t("zstd packs, level {n}", {{"n", std::to_string(zstd_levels[std::clamp(zstd_level, 0, 2)])}}));
            if (unpack_on || zunpack_on) opt.push_back(t("Packs unpacked"));
            if (ampr_shown) opt.push_back(ampr ? t("AMPR emulator added") : t("No AMPR emulator"));
            if (keep_ampr_shown) opt.push_back(keep_ampr ? t("AMPR emulator kept") : t("AMPR emulator left out"));
            if (bc1 && !any_ps4(app)) opt.push_back(t("Smaller home-screen pictures"));
            std::vector<std::string> after;
            if (installable(app) && install) after.push_back(keep_pkg ? t("Installed; the package is kept") : t("Installed, then the package is deleted"));
            if (backport_shown(app) && drop_bp) after.push_back(t("The ShadowMount+ backport is removed"));
            if (hide_inst_shown(app) && hide_inst) after.push_back(t("The image is hidden from ShadowMount+ once installed"));
            if (del_on) after.push_back(verify ? t("The output is checked, then the source is deleted") : t("The source is deleted"));
            else if (!hide_hidden && hide) after.push_back(t("The source is hidden from ShadowMount+"));
            if (after.empty()) after.push_back(many() ? t("The sources are kept") : t("The source is kept"));
            auto join = [](const std::vector<std::string>& v) {
                std::string o;
                for (const auto& p : v) o += (o.empty() ? "" : " \xC2\xB7 ") + p;
                return o;
            };
            const std::string engine = !where_hidden && where > 0 ? choices[static_cast<std::size_t>(std::clamp(where, 0, static_cast<int>(choices.size()) - 1))].second : "";
            const bool out_known = many() ? !dest.empty() : plan.is_object() && !plan["output"].str().empty();
            const std::string out = many() || !out_known ? dest_label(app) : app.shown_path(plan["output"].str());
            struct Line { std::string step, main, sub; bool mono; };
            std::vector<Line> lines = {
                {"format", format_label(target), format_hint(target), false},
                {"options", opt.empty() ? t("Nothing to change") : join(opt), "", false},
                {"where", out, (engine.empty() ? "" : t("Converted on {engine}", {{"engine", engine}}) + " \xC2\xB7 ") + room(app), out_known},
                {"after", join(after), "", false},
            };
            for (const auto& ln : lines) {
                if (std::find(steps_now.begin(), steps_now.end(), ln.step) == steps_now.end()) continue;
                const float pad_x = 0.9f * R, pad_y = 0.7f * R, kw = 7.0f * R;
                const float tw = lw - 2.0f * pad_x - kw - 2.0f * R;
                const Face mf = ln.mono ? Face::mono : Face::regular;
                const float mh = draw::paragraph_height(ui, mf, ln.main, tw, 1.0f * R, 1.45f * R);
                const float sh = ln.sub.empty() ? 0.0f : draw::paragraph_height(ui, Face::regular, ln.sub, tw, 0.8f * R, 0.8f * 1.45f * R);
                const Rect r{x, ly, lw, std::max(3.2f * R, mh + sh + 2.0f * pad_y + 2.0f)};
                ui.list->bordered_rect(r, 0.75f * R, field, 1.0f, line);
                draw::text(ui, Face::regular, step_label(ln.step), r.x + pad_x, draw::baseline(r.y + pad_y + 0.85f * R * 0.725f + 0.1f * R, 0.85f * R),
                           0.85f * R, muted);
                draw::paragraph(ui, mf, ln.main, r.x + pad_x + kw, r.y + pad_y, tw, 1.0f * R, 1.45f * R, style::text);
                if (sh > 0) draw::paragraph(ui, Face::regular, ln.sub, r.x + pad_x + kw, r.y + pad_y + mh, tw, 0.8f * R, 0.8f * 1.45f * R, muted);
                draw::chevron(ui, r.x + r.w - 0.9f * R - 0.55f * R, r.y + pad_y + 0.7f * R, 1.1f * R, 1,
                              ui.focused(Id("sum") / ln.step) ? focus : dim);
                if (ui.item(Id("sum") / ln.step, r, 0u, 0.75f * R)) go_to(ln.step);
                ly += r.h + 0.5f * R;
            }
            // What the engine found.
            if (ampr_shown && ampr_unknown)
                ly += note(ui, ampr ? t("The AMPR emulator goes in only if the game turns out to use the console's APR; the engine can tell once the game runs.")
                                    : t("No AMPR emulator, even if the game turns out to use the console's APR."),
                           x, ly - 0.5f * R, lw);
            else if (ampr_shown)
                ly += note(ui, many() ? (ampr ? t("Games that use the console's APR and ship no emulator get ampr_emu in their fakelib.")
                                              : t("Some of these games use the console's APR and ship no emulator: without it, they will likely stop at start."))
                                      : ampr ? t("This game uses the console's APR and ships no emulator: ampr_emu goes into its fakelib.")
                                             : t("This game uses the console's APR and ships no emulator: without it, it will likely stop at start."),
                           x, ly - 0.5f * R, lw);
            if (many() && any_unsigned)
                ly += note(ui, t("Some of these games have unsigned executables, so they would not start: they are fake-signed on the way."), x, ly, lw);
            else if (const long long n = static_cast<long long>(plan["unsigned_executables"].number()); !many() && n > 0)
                ly += note(ui, plural(n, "This game has {n} unsigned executable, so it would not start: it is fake-signed on the way.",
                                      "This game has {n} unsigned executables, so it would not start: they are fake-signed on the way."), x, ly, lw);
            std::string needs;
            std::vector<std::string> ids;
            for (const auto& [path, p] : plans)
                for (const auto& d : p["needs"].items())
                    if (std::find(ids.begin(), ids.end(), d["id"].str()) == ids.end()) {
                        ids.push_back(d["id"].str());
                        needs += (needs.empty() ? "" : ", ") + t(d["label"].str()) + " (" + bytes(d["bytes"].number()) + ")";
                    }
            if (!needs.empty())
                ly += note(ui, t("Needs {list}. You'll be asked to download it when you add this to the queue.", {{"list", needs}}), x, ly, lw);
            if (!many() && plan.is_object()) {
                std::string warns;
                for (const auto& wv : plan["warnings"].items()) warns += (warns.empty() ? "" : " ") + t_msg(wv.str());
                ly += note(ui, warns, x, ly, lw);
            }
            // A dump: when it starts, and that the game must keep running.
            if (dump) {
                const std::string when = next() ? t("The dump takes the next game that starts, once it has run for 30 seconds.")
                                         : !game_running ? t("The dump starts once you start the game and it has run for 30 seconds.")
                                                         : std::string();
                ly += note(ui, (when.empty() ? "" : when + " ") +
                                   t("Keep the game running until the dump finishes; closing it pauses the dump until you start it again."),
                           x, ly, lw);
            }
            const float ry = dump ? game_side(ui, app, x + lw + gap, rw, y)
                             : many() ? many_side(ui, app, x + lw + gap, rw, y, target) : source_side(ui, app, x + lw + gap, rw, y);
            y = std::max(ly, ry);
        }
        sheet.end_body(ui, std::max(y, body_top + 22.0f * R));
        const bool can_go = !busy && plan_ready && problem.empty();
        if (last) {
            if (sheet.button(ui, "cv:go", t("Add to queue"), draw::Button::primary, !can_go, kAutofocus)) go(app);
        } else {
            if (sheet.button(ui, "cv:next", t("Next"), draw::Button::primary, false, at_now > 0 ? kAutofocus : 0u)) move(1);
            if (sheet.button(ui, "cv:go", t("Add to queue"), draw::Button::normal, !can_go)) go(app);
        }
        if (at_now == 0) {
            if (sheet.button(ui, "cv:cancel", t("Cancel"), draw::Button::normal)) app.close(this);
        } else if (sheet.button(ui, "cv:back", t("Back"), draw::Button::normal)) {
            move(-1);
        }
        std::string foot = !nothing.empty() ? nothing : plan_key == key_now ? plan_err : std::string();
        bool foot_err = !foot.empty() || msg_err;
        if (foot.empty()) foot = msg;
        if (foot.empty() && waiting && !plan_ready && waited >= 2.0f) {
            const std::string n = std::to_string(static_cast<int>(waited));
            if (waited < 60.0f)
                foot = t("Reading the source\xE2\x80\xA6 ({n} s)", {{"n", n}});
            else {
                foot = t("The engine hasn't answered for {n} s. It may be busy with the disk; this keeps waiting, or cancel and try again.",
                         {{"n", n}});
                foot_err = true;
            }
        }
        sheet.message(ui, foot, foot_err);
        sheet.end(ui);
    }
    float side_h = 10.0f * R;

    // One game: what it is. Returns the panel's bottom.
    float source_side(Ui& ui, App& app, float sx, float rw, float top) {
        const float px = sx + 1.1f * R, pw = rw - 2.2f * R;
        float yy = top + 1.0f * R;
        const Meta* m = app.meta(entry.path, entry.mtime, entry.size);
        const Rect ic{px, yy, 3.6f * R, 3.6f * R};
        const std::string kind = entry.kind == "folder" && !entry.game ? "folder" : entry.game ? "game" : entry.kind;
        const std::uint32_t tex = m && m->icon ? app.icon(entry.path, entry.mtime) : 0;
        // The panel goes under: drawn first with last frame's height.
        ui.list->bordered_rect({sx, top, rw, side_h}, 0.9f * R, side, 1.0f, line);
        static const std::map<std::string, std::string> labels = {
            {"fpkg", "PKG"}, {"exfat", "EXFAT"}, {"ffpfsc", "FFPFSC"}, {"ffpkg", "FFPKG"}, {"ffpfs", "FFPFS"}};
        const auto lab = labels.find(entry.kind);
        draw::ico(ui, ic, kind, entry.game ? t("GAME") : lab != labels.end() ? lab->second : "", tex);
        const float hx = ic.x + ic.w + 0.9f * R, hw = pw - ic.w - 0.9f * R;
        draw::text_fit(ui, Face::semibold, m && !m->title.empty() ? m->title : entry.name, hx,
                       draw::baseline(ic.cy() - 0.7f * R, 1.05f * R), 1.05f * R, hw, style::text);
        if (m) {
            // The platform pill, then the file name under the title.
            float ppx = draw::platform_pill(ui, m->platform, hx, ic.cy() + 0.75f * R);
            if (ppx) ppx += 0.45f * R;
            if (!m->title.empty())
                draw::text_fit(ui, Face::mono, entry.name, hx + ppx, draw::baseline(ic.cy() + 0.75f * R, 0.85f * R), 0.85f * R, hw - ppx, muted);
        }
        yy += 3.6f * R + 0.6f * R;
        std::vector<Fact> rows;
        if (!problem.empty())
            rows.push_back({t("Problem"), problem, "err"});
        else if (!inspect.is_object())
            rows.push_back({t("Reading"), "\xE2\x80\xA6", ""});
        else {
            rows.push_back({t("Format"), inspect["format"].str() + (inspect["lz4_packed"].boolean()    ? " \xC2\xB7 " + t("LZ4-packed")
                                                                   : inspect["zstd_packed"].boolean() ? " \xC2\xB7 " + t("zstd-packed")
                                                                                                      : ""), ""});
            rows.push_back({t("Title ID"), inspect["title_id"].str().empty() ? "\xE2\x80\x94" : inspect["title_id"].str(), ""});
            rows.push_back({t("Contents"), plural(inspect["files"].integer(), "{n} file", "{n} files") + " \xC2\xB7 " +
                                               bytes(inspect["bytes"].number()), ""});
        }
        yy += facts(ui, px, yy, pw, rows);
        side_h = yy + 1.0f * R - top;
        return top + side_h;
    }

    // A dump's game: icon, title, title ID, version, whether it runs. Returns the panel's bottom.
    float game_side(Ui& ui, App& app, float sx, float rw, float top) {
        const float px = sx + 1.1f * R, pw = rw - 2.2f * R;
        float yy = top + 1.0f * R;
        ui.list->bordered_rect({sx, top, rw, side_h}, 0.9f * R, side, 1.0f, line);
        const Rect ic{px, yy, 3.6f * R, 3.6f * R};
        draw::ico(ui, ic, "game", t("GAME"), !next() && game_icon ? app.game_icon(game_id) : 0);
        const float hx = ic.x + ic.w + 0.9f * R, hw = pw - ic.w - 0.9f * R;
        draw::text_fit(ui, Face::semibold, next() ? t("Next game that starts") : game_title.empty() ? game_id : game_title, hx,
                       draw::baseline(ic.cy(), 1.05f * R), 1.05f * R, hw, style::text);
        yy += 3.6f * R + 0.6f * R;
        std::vector<Fact> rows;
        if (next()) {
            rows.push_back({t("Game"), t("Whichever game starts next on this console"), ""});
        } else {
            rows.push_back({t("Title ID"), game_id, ""});
            rows.push_back({t("Version"), game_version.empty() ? "\xE2\x80\x94" : version_text(game_version), ""});
            rows.push_back({t("Game"), game_running ? t("Running now") : t("Not running"), ""});
        }
        yy += facts(ui, px, yy, pw, rows);
        side_h = yy + 1.0f * R - top;
        return top + side_h;
    }

    // Several games: what each one becomes, or why it is left out. Returns the panel's bottom.
    float many_side(Ui& ui, App& app, float sx, float rw, float top, const std::string& target) {
        const float px = sx + 1.1f * R, pw = rw - 2.2f * R;
        ui.list->bordered_rect({sx, top, rw, side_h}, 0.9f * R, side, 1.0f, line);
        float yy = top + 0.4f * R;
        yy += section(ui, plural(static_cast<long long>(entries.size()), "{n} game", "{n} games"), px + 0.1f * R, yy, 0.4f);
        const std::string label = format_label(target);
        const std::vector<Entry> jobs = work(app);
        auto row = [&](const Entry& e, bool left_out) {
            const Meta* m = app.meta(e.path, e.mtime, e.size);
            draw::hline(ui, px, yy, pw, line);
            yy += 0.4f * R;
            draw::text_fit(ui, Face::semibold, m && !m->title.empty() ? m->title : e.name, px,
                           draw::baseline(yy + 0.5f * R, 0.95f * R), 0.95f * R, pw, left_out ? muted : style::text);
            yy += 0.95f * R * 1.45f;
            std::string line_text;
            Color ink = muted;
            Face face = Face::mono;
            auto pl = plans.find(e.path);
            auto pe = plan_errs.find(e.path);
            auto ie = problems.find(e.path);
            if (left_out) {
                line_text = t("Already {format}: left out", {{"format", label}});
                face = Face::regular;
            } else if (pe != plan_errs.end() || ie != problems.end()) {
                line_text = pe != plan_errs.end() ? pe->second : ie->second;
                ink = bad;
                face = Face::regular;
            } else if (pl != plans.end()) {
                line_text = "\xE2\x86\x92 " + base(pl->second["output"].str());
            } else {
                line_text = "\xE2\x80\xA6";
            }
            draw::text_fit(ui, face, line_text, px, draw::baseline(yy + 0.45f * R, 0.82f * R), 0.82f * R, pw, ink);
            yy += 0.82f * R * 1.45f + 0.35f * R;
            if (pl != plans.end() && !left_out) {
                std::string warns;
                for (const auto& wv : pl->second["warnings"].items()) warns += (warns.empty() ? "" : " ") + t_msg(wv.str());
                if (!warns.empty())
                    yy += draw::paragraph(ui, Face::regular, warns, px, yy, pw, 0.8f * R, 0.8f * 1.45f * R, warn) + 0.3f * R;
            }
        };
        for (const auto& e : jobs) row(e, false);
        for (const auto& e : entries)
            if (std::find_if(jobs.begin(), jobs.end(), [&](const Entry& j) { return j.path == e.path; }) == jobs.end()) row(e, true);
        side_h = yy + 0.6f * R - top;
        return top + side_h;
    }

    std::vector<Hint> hints(App&) override {
        return {{Glyph::dpad, t("Move, change")}, {Glyph::cross, t("Choose")}, {Glyph::circle, t("Back")},
                {Glyph::square, t("Add to queue")}};
    }
    // ○ goes a step back; on the first step it closes.
    void back(App& app) override {
        if (at() == 0) app.close(this);
        else move(-1);
    }
    // □ goes to Review, and queues from there.
    void square(App& app) override {
        if (step != "review") go_to("review");
        else go(app);
    }
};

}  // namespace

void App::open_convert(const Entry& e) { open_convert(std::vector<Entry>{e}); }

// `install`: opened as "Install…" (FPKG, installed when done): it opens on Review.
void App::open_convert(const std::vector<Entry>& list) {
    if (list.empty()) return;
    const Entry& e = list.front();
    auto c = std::make_unique<Convert>();
    c->entry = e;
    c->entries = list;
    // ShadowMount+'s default, unless the games already are FFPKG.
    const bool all_ffpkg = std::all_of(list.begin(), list.end(), [](const Entry& x) { return x.kind == "ffpkg"; });
    c->to = all_ffpkg ? "exfat" : "ffpkg";
    c->first_to = c->to;
    std::string d = prefs["dest"].str();
    // A shared file has no folder on the console: it goes to a place here.
    if (e.shared && d.empty() && !locations.items().empty()) d = locations.items()[0]["path"].str();
    if (!d.empty() && !root_of(d) && !server_of(d)) d.clear();
    c->dest = d;
    c->hide = prefs["hideSource"].boolean();
    const std::string on = prefs["convertOn"].str();
    const auto choices = c->on_choices(*this);
    for (std::size_t i = 0; i < choices.size(); ++i)
        if (choices[i].first == on) c->where = static_cast<int>(i);
    c->recall(*this);
    open(std::move(c));
}

void App::open_dump(const std::string& id, const std::string& title, const std::string& version, bool icon, bool running) {
    auto c = std::make_unique<Convert>();
    // Stands in for a source: a kind that is no format, so every format is a conversion.
    Entry e;
    e.name = title.empty() ? id : title;
    e.path = "game:" + id;
    e.kind = "file";
    c->entry = e;
    c->entries = {e};
    c->dump = true;
    c->game_id = id;
    c->game_title = title;
    c->game_version = version;
    c->game_icon = icon;
    c->game_running = running;
    c->to = c->first_to = "ffpkg";
    // No folder next to a game: the last one a dump used, else this console's first place.
    std::string d = prefs["dumpDest"].str();
    if (!d.empty() && !root_of(d) && !server_of(d)) d.clear();
    if (d.empty())
        for (const auto& l : locations.items())
            if (l["peer"].str().empty() && !l["ftp"].boolean()) {
                d = l["path"].str();
                break;
            }
    c->dest = d;
    c->recall(*this);
    open(std::move(c));
}

// ---------------------------------------------------------------- jobs

void App::job_actions(const JsonValue& j) {
    const JsonValue r = j["result"];
    const std::string state = j["state"].str();
    std::vector<Choice> items;
    auto add = [&](std::string label, std::string sub, bool danger, std::function<void()> act) {
        Choice c;
        c.label = std::move(label);
        c.sub = std::move(sub);
        c.danger = danger;
        c.act = std::move(act);
        items.push_back(std::move(c));
    };
    // Its place among the waiting jobs of the same engine's queue.
    auto engine_of = [](const JsonValue& x) { return x["engine"].is_object() ? x["engine"]["id"].str() : ""; };
    std::vector<const JsonValue*> waiting;
    for (const auto& x : jobs)
        if ((x["state"].str() == "queued" || x["state"].str() == "paused") && engine_of(x) == engine_of(j))
            waiting.push_back(&x);
    int pos = -1;
    for (std::size_t i = 0; i < waiting.size(); ++i)
        if (job_key(*waiting[i]) == job_key(j)) pos = static_cast<int>(i);
    const std::string path = job_path(j);
    auto act = [this](const std::string& method, const std::string& p, JsonValue body) {
        api(method, p, body, [this](const Reply& rep) {
            if (!rep.ok()) toast(t_msg(rep.error()), Toast::bad);
            refresh_jobs();
        });
    };
    const std::string cp = job_cp_text(j);
    if (state == "running")
        add(t("Pause"),
            j["keeps_progress"].boolean() ? t("Keeps its progress; other jobs run meanwhile")
                                          : t("This kind of job can't keep its progress: it starts over when resumed"),
            false, [act, path] { act("POST", path + "/pause", JsonValue::object()); });
    if (state == "paused")
        add(t("Resume"), cp.empty() ? t("Starts from the beginning") : t("Continues from {p}", {{"p", cp}}), false,
            [act, path] { act("POST", path + "/resume", JsonValue::object()); });
    if (state == "queued")
        add(t("Hold"), t("Keep it waiting until you resume it"), false,
            [act, path] { act("POST", path + "/pause", JsonValue::object()); });
    std::string title, to;
    if (pos > 0) {
        std::string other, ignore;
        job_text(*this, *waiting[static_cast<std::size_t>(pos - 1)], &other, &ignore);
        add(t("Move up"), t("Run it before {name}", {{"name", other}}), false, [act, path] {
            JsonValue b = JsonValue::object();
            b.set("direction", -1);
            act("POST", path + "/move", b);
        });
    }
    if (pos >= 0 && pos < static_cast<int>(waiting.size()) - 1) {
        std::string other, ignore;
        job_text(*this, *waiting[static_cast<std::size_t>(pos + 1)], &other, &ignore);
        add(t("Move down"), t("Run it after {name}", {{"name", other}}), false, [act, path] {
            JsonValue b = JsonValue::object();
            b.set("direction", 1);
            act("POST", path + "/move", b);
        });
    }
    if (is_active(j))
        add(t("Cancel"), state == "running" || j["checkpoint"].is_object() ? t("Its partial output is deleted") : "", true,
            [act, path] { act("POST", path + "/cancel", JsonValue::object()); });
    if (state == "failed" || state == "cancelled" || state == "interrupted")
        add(t("Retry"), cp.empty() ? "" : t("Continues from {p}", {{"p", cp}}), false,
            [act, path] { act("POST", path + "/retry", JsonValue::object()); });
    if (state == "done" && !r["output"].str().empty()) {
        const std::string out = r["output"].str();
        add(t("Show in Files"), "", false, [this, out] {
            show_tab(Tab::files);
            browse(dir(out), out);
        });
    }
    if (!r["smp_source"].str().empty()) {
        const std::string p = r["smp_source"].str();
        add(t("Hide {name} from ShadowMount+", {{"name", base(p)}}), t("So ShadowMount+ switches to the new image"), false,
            [this, p] { toggle_hidden(p); });
    }
    if (!r["source_hidden"].str().empty()) {
        const std::string p = r["source_hidden"].str();
        add(t("Show the source to ShadowMount+ again"), t("Renames it back to {name}", {{"name", base(p).substr(1)}}), false,
            [this, p] { toggle_hidden(p); });
    }
    if (!is_active(j))
        add(t("Remove from history"), cp.empty() ? "" : t("Also deletes its partial output"), false,
            [act, path] { act("DELETE", path, JsonValue()); });
    if (items.empty()) return;
    job_text(*this, j, &title, &to);
    choose(*this, title, std::move(items), to);
}

void App::clear_history() {
    std::vector<std::string> theirs;
    for (const auto& j : jobs)
        if (j["engine"].is_object() && !is_active(j)) theirs.push_back(job_path(j));
    post("/api/jobs/clear", JsonValue::object(), [this, theirs](const Reply& r) {
        if (!r.ok()) toast(t_msg(r.error()), Toast::bad);
        for (const auto& p : theirs)
            api("DELETE", p, JsonValue(), [this](const Reply& rr) {
                if (!rr.ok()) toast(t_msg(rr.error()), Toast::bad);
            });
        refresh_jobs(true);
    });
}

}  // namespace alembic::app
