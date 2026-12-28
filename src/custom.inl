// Part of main.cpp: the user's own commands, and the list and forms to change those and the keys of all others.
constexpr int kNewOwn = -2, kUsual = -3;       // what the list offers besides commands

// ------------------------------------------------------------------- running
// Without anything to fill in, a command works anywhere. Otherwise it needs a real folder.
static bool OwnFits(const OwnCmd& c) { return IsFiles(g_focus) || !HasMark(c.line, false); }
static RunJob* NewRun(Ui& ui, const wchar_t* line, const wchar_t* name, RunHow how) {
    Tab& t = Cur();
    RunJob* j = (RunJob*)calloc(1, sizeof(RunJob));
    if (!j) abort();
    wcscpy_s(j->line, line);
    wcscpy_s(j->name, name);
    j->how = how;
    j->window = ui.hwnd;
    bool here = IsFiles(g_focus);
    wcscpy_s(j->folder, here ? t.path : g_places[0].path);
    if (here && !Stale(t) && t.list) {
        auto add = [&](const wchar_t* p) { int n = (int)wcslen(p) + 1; memcpy(j->files.Grow(n), p, n * sizeof(wchar_t)); };
        if (Entry* e = At(t, t.cursor)) JoinPath(t.path, t.list->Name(*e), j->file);
        wchar_t p[kMaxPath];
        for (int i : t.view) if (Entry& e = t.list->items[i]; e.marked && j->files.n < 33000) { JoinPath(t.path, t.list->Name(e), p); add(p); }
        if (!j->files.n && j->file[0]) add(j->file);
    }
    j->files.Push(0);
    if (Pane* o = Other(); IsFiles(o)) wcscpy_s(j->other, Cur(o).path);
    return j;
}
static void RunOwn(Ui& ui, const OwnCmd& c) {
    Tab& t = Cur();
    bool items = HasMark(c.line, true), side = g_side_keys;
    CloseTool();
    if (!OwnFits(c)) {
        ui.Toast(t.kind != Kind::Files ? L"Go to a folder first" : t.arc ? L"That doesn't work inside an archive. Copy the files out first" : t.net ? L"That only works inside a share. Open one first" : L"That doesn't work in the Recycle Bin", icon::Info);
        return;
    }
    if (side && items) { ui.Toast(L"That needs a file, and the keys are in the sidebar now. Esc goes back", icon::Info); return; }
    g_side_keys = false;
    if (!items || !Stale(t)) StartRun(NewRun(ui, c.line, c.name, c.how));
}
static void Do(Ui& ui, int who) { if (who >= kOwn) RunOwn(ui, *g_own[who - kOwn]); else Exec(ui, (Cmd)who); }

// ---------------------------------------------------------- lists of commands
struct Offered { int score, order, who; PaletteItem item; };
static Arr<Offered> g_offered;
static void Offer(int who, wchar_t glyph, const wchar_t* name, Str detail, Str keys) {
    Str q = Trim(g_pal.query.View());
    u64 m;
    int s = FuzzyMatch(name, q, &m);
    if (s < 0) {            // typing a key finds what it does
        m = 0;
        for (Str k = keys; s < 0 && !k.empty();) {
            size_t n = Min(k.find(L'|'), k.size());
            if (n == q.size() && CompareStringOrdinal(k.data(), (int)n, q.data(), (int)n, TRUE) == CSTR_EQUAL) s = 0;
            k.remove_prefix(Min(n + 1, k.size()));
        }
    }
    if (s >= 0) g_offered.Push({s, g_offered.n, who, {glyph, 0, name, detail, keys, m}});
}
// Shows what was offered. The one that is chosen, or 0.
static int Choose(Ui& ui, Id id, Str hint) {
    static Arr<PaletteItem> items;
    items.Clear();
    Sort(g_offered.data, g_offered.n, [](const Offered& a, const Offered& b) { return a.score != b.score ? a.score > b.score : a.order < b.order; });
    for (Offered& o : g_offered) items.Push(o.item);
    int pick = ui.Palette(id, g_pal, hint, items.data, items.n), who = pick < 0 ? 0 : g_offered[pick].who;
    g_offered.Clear();
    return who;
}

// --------------------------------------------------------------------- forms
static struct {
    int who;                    // whose, or kNewOwn
    bool list;                  // go back to the list when done
    Keys k;
    Str why;                    // what was wrong with the last keys
    wchar_t name_text[kRunName], line_text[kRunLine];
    TextBuf name, line;
    int how;
    bool menu, busy;
    OwnCmd was;                 // another window may change the list while this is open
    int gen;                    // of the questions about what it would run
    double ask_at;
    wchar_t asked[kRunLine];
    RunMsg* says;
} g_form;

static void OpenKeyList(Ui& ui, bool fresh) {
    int sel = fresh ? 0 : g_pal.sel;
    Scroll scroll = fresh ? Scroll{} : g_pal.scroll;
    ui.OpenPalette(kKeyList, g_pal, fresh ? Str{} : g_pal.query.View());
    g_pal.sel = sel;
    g_pal.scroll = scroll;
}
static void OpenKeys(Ui& ui, int who) {
    g_form.who = who;
    g_form.list = true;
    g_form.why = {};
    KeysNow(who, g_form.k);
    ui.OpenDialog(kKeyForm);
    ui.Focus(kKeyForm + 0x10);
}
static void OpenOwn(Ui& ui, int who, bool from_list) {
    auto& f = g_form;
    f.who = who;
    f.list = from_list;
    f.why = {};
    if (who == kNewOwn) f.was = {};
    else f.was = *g_own[who - kOwn];
    f.name = {f.name_text, kRunName};
    f.line = {f.line_text, kRunLine};
    f.name.Set(f.was.name);
    f.line.Set(f.was.line);
    f.how = (int)f.was.how;
    f.menu = f.was.menu;
    memcpy(f.k, f.was.keys.k, sizeof f.k);
    f.gen++;
    f.busy = false;
    f.asked[0] = 0;
    f.ask_at = 0;
    FreeMsg(f.says);
    f.says = nullptr;
    ui.OpenDialog(kOwnForm);
    ui.Focus(kOwnForm + 0x10);
}
static void OnRun(Ui& ui, RunMsg* m) {
    if (m->gen) {
        if (m->gen != g_form.gen) { FreeMsg(m); return; }
        FreeMsg(g_form.says);
        g_form.says = m;
        g_form.busy = false;
        ui.Redraw();
        return;
    }
    wchar_t b[300], why[200];
    if (m->err == RunError::NoItem) ui.Toast(Fmt(b, L"\u201C%s\u201D needs a file or folder. Move the cursor to one first", m->name), icon::Info);
    else if (m->err == RunError::NoOther) ui.Toast(Fmt(b, L"\u201C%s\u201D needs a folder in the other pane too", m->name), icon::Info);
    else if (m->err == RunError::Long) ui.Toast(Fmt(b, L"That is more than \u201C%s\u201D can take at once. Mark fewer", m->name), icon::Info);
    else if (m->err == RunError::NotFound) ui.Toast(Fmt(b, L"\u201C%.100s\u201D was not found. Is it installed?", m->program), icon::Info);
    else if (m->folder) { if (!ui.AnyOpen()) OpenPlace(ui, m->program); }
    else if (m->code && m->code != ERROR_CANCELLED) {
        Str r = Reason((long)m->code, why);
        ui.Toast(Fmt(b, L"\u201C%s\u201D could not be started. %.*s", m->name, Min((int)r.size(), 140), r.data()), icon::Info);
    }
    FreeMsg(m);
}

static void KeyFields(Ui& ui, Rect r, Id id) {
    float w = (r.W() - 8 * (kMostKeys - 1)) / kMostKeys;
    for (int i = 0; i < kMostKeys; i++) {
        Rect f = r.CutLeft(w);
        r.CutLeft(8);
        if (ui.KeyField(f, id + i, g_form.k[i], g_form.why)) for (int o = 0; o < kMostKeys; o++) if (o != i && g_form.k[o] == g_form.k[i]) g_form.k[o] = {};
    }
}
// Below them: what is wrong, or who loses the keys.
static void KeyNote(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    TextStyle ts{Font::Text, 12};
    if (!g_form.why.empty()) { ui.Text(r, g_form.why, ts, th.danger); return; }
    wchar_t b[300] = L"";
    int before[kMostKeys]{}, n = 0;
    for (Hotkey k : g_form.k) {
        if (!k.vk) continue;
        int o = KeyOwner(k, g_form.who == kNewOwn ? -1 : g_form.who);
        wchar_t tab[24];
        const wchar_t* name = o ? NameOf(o) : nullptr;
        if (!o && k.mods == ModCtrl && k.vk >= '1' && k.vk <= '9') { Fmt(tab, k.vk == '9' ? L"Go to the last tab" : L"Go to tab %d", k.vk - '0'); name = tab; }
        bool twice = false;
        for (int i = 0; i < n; i++) twice |= o && before[i] == o;
        if (!name || twice) continue;
        before[n++] = o;
        wcsncat_s(b, b[0] ? L" and \u201C" : L"Taken from \u201C", _TRUNCATE);
        wcsncat_s(b, name, _TRUNCATE);
        wcsncat_s(b, L"\u201D", _TRUNCATE);
    }
    ui.Text(r, b, ts, th.accent);
}

static const struct { const wchar_t *label, *mark; } kInserts[] = {{L"Folder", L"{folder}"}, {L"File", L"{file}"}, {L"Marked files", L"{files}"}, {L"Name", L"{name}"}, {L"Other pane", L"{other}"}};
static bool OwnBody(Ui& ui, Rect in, void*) {
    auto& f = g_form;
    const Theme& th = ui.theme;
    TextStyle ts{Font::Text, 12};
    auto row = [&](float h, const wchar_t* label) { Rect r = in.CutTop(h); ui.Text(r.CutLeft(72), label, ts, th.muted); return r; };
    ui.TextField(row(28, L"Name"), kOwnForm + 0x10, f.name, L"Open in VS Code");
    in.CutTop(6);
    ui.TextField(row(28, L"Runs"), kOwnForm + 0x11, f.line, L"code {folder}");
    in.CutTop(5);
    Rect marks = row(24, L"Insert");
    for (auto& i : kInserts) {
        if (ui.Button(marks.CutLeft(Min(marks.W(), ui.TextWidth(i.label, {Font::Text, 12.5f}) + 18)), i.label)) ui.Insert(kOwnForm + 0x11, f.line, i.mark);
        marks.CutLeft(5);
    }

    // What that comes down to with what is shown now. Asked a moment after the last change, and one at a time.
    if (wcscmp(f.asked, f.line.data)) { wcscpy_s(f.asked, f.line.data); f.ask_at = ui.time + 0.2; }
    if (f.ask_at && !f.busy && ui.time >= f.ask_at) {
        f.ask_at = 0;
        if (Trim(f.line.View()).empty()) { FreeMsg(f.says); f.says = nullptr; }
        else {
            RunJob* j = NewRun(ui, f.line.data, L"", RunHow::Normal);
            j->gen = f.gen;
            f.busy = true;
            StartRun(j);
        }
    } else if (f.ask_at) ui.WakeIn(Max(0.01, f.ask_at - ui.time));
    in.CutTop(3);
    wchar_t b[kMaxPath * 2 + 32];
    Str says = L"It starts in the folder that is shown";
    bool bad = false;
    if (const RunMsg* m = f.says) {
        if (m->err == RunError::NotFound) { says = Fmt(b, L"\u201C%s\u201D was not found. Its whole path always works", m->program); bad = true; }
        else if (m->err == RunError::NoItem) says = L"Needs a file or folder under the cursor. There is none now";
        else if (m->err == RunError::NoOther) says = L"Needs a folder in the other pane. There is none now";
        else if (m->err == RunError::Long) { says = L"That is too long"; bad = true; }
        else if (m->folder) says = Fmt(b, L"Now: goes to %s", m->program);
        else { const wchar_t* leaf = wcsrchr(m->program, L'\\'); says = Fmt(b, L"Now: %s %s", leaf && leaf[1] ? leaf + 1 : m->program, m->args); }
    }
    ui.Text(row(18, L""), says, ts, bad ? th.danger : th.faint);
    in.CutTop(6);
    KeyFields(ui, row(28, L"Keys"), kOwnForm + 0x20);
    in.CutTop(2);
    KeyNote(ui, row(18, L""));
    in.CutTop(5);
    Rect how = row(28, L"");
    const Str hows[] = {L"Normal", L"No window", L"As admin"};
    const Str menu = L"Item menu";
    float mw = ui.TextWidth(menu) + 30;
    Rect box = how.CutRight(mw);
    how.CutRight(12);
    ui.Segmented(how, kOwnForm + 0x30, hows, 3, f.how);
    bool ok = ui.IsFocused(ui.MakeId(menu)) && ui.Key(VK_RETURN);      // Space is for the box, Enter for all of it
    ui.Checkbox(box, menu, f.menu);
    return ok;
}

static void SaveCustom(Ui& ui) { if (g_settings_on) SaveSettings(); ui.Redraw(); }
static void SaidKeys(Ui& ui, int who, const wchar_t* none) {
    wchar_t b[300], keys[160] = L"";
    for (Hotkey k : g_form.k) if (wchar_t t[48]; k.vk) { if (keys[0]) wcscat_s(keys, L" or "); wcscat_s(keys, KeyText(k, t).data()); }
    ui.Toast(keys[0] ? Fmt(b, L"%s runs \u201C%s\u201D now", keys, NameOf(who)) : Fmt(b, none, NameOf(who)), icon::Check);
}
static int FindOwn(const OwnCmd& c) {       // it may have moved
    int at = g_form.who - kOwn;
    auto same = [&](int i) { return i >= 0 && i < g_own.n && !wcscmp(g_own[i]->name, c.name) && !wcscmp(g_own[i]->line, c.line); };
    if (same(at)) return at;
    for (int i = 0; i < g_own.n; i++) if (same(i)) return i;
    return -1;
}

static void Customizing(Ui& ui) {
    auto& f = g_form;
    if (ui.IsOpen(kKeyList)) {
        bool any = g_unknown.n > 0;
        Offer(kNewOwn, icon::Add, L"New command of your own\u2026", L"Starts any program", {});
        for (int i = 0; i < g_own.n; i++) Offer(kOwn + i, icon::Terminal, g_own[i]->name, g_own[i]->line, g_own[i]->keys.text);
        for (const CmdInfo& c : kCmds) {
            any |= g_keys[c.id] != nullptr;
            if ((!(c.when & NeedsGit) || HasGit()) && (c.id != cNotStandard || g_standard)) Offer(c.id, c.icon, c.name, g_keys[c.id] ? L"Changed" : L"", KeysOf(c));
        }
        if (any) Offer(kUsual, icon::Undo, L"Reset all hotkeys\u2026", {}, {});
        int who = Choose(ui, kKeyList, L"Which command? Enter changes it. A key finds what it does");
        if (who == kNewOwn || who >= kOwn) OpenOwn(ui, who, true);
        else if (who == kUsual) ui.OpenDialog(kKeysReset);
        else if (who > 0) OpenKeys(ui, who);
        return;
    }
    if (ui.IsOpen(kKeysReset)) {
        int r = ui.Dialog(kKeysReset, L"Give all commands their usual keys again?", g_own.n ? L"Your own commands stay, but lose keys that are usually for something else." : L"This can't be undone.", L"Reset");
        if (r == 1) {
            for (KeySet*& s : g_keys) { free(s); s = nullptr; }
            for (wchar_t* u : g_unknown) free(u);
            g_unknown.Clear();
            for (int i = kOwn; i < kOwn + g_own.n; i++) { Keys k; KeysNow(i, k); for (Hotkey x : k) if (x.vk && KeyOwner(x, i)) DropKey(i, x); }
            SaveCustom(ui);
            ui.Toast(L"All commands have their usual keys again", icon::Undo);
        }
        if (r >= 0) OpenKeyList(ui, r == 1);
        return;
    }
    if (ui.IsOpen(kKeyForm)) {
        const CmdInfo& c = *FindCmd((Cmd)f.who);
        Keys usual;
        UsualKeys(c, usual);
        bool as_usual = true;
        for (Hotkey k : f.k) as_usual &= !k.vk || HasKey(usual, k);
        for (Hotkey k : usual) as_usual &= !k.vk || HasKey(f.k, k);
        const Str more[] = {L"Usual keys"};
        int r = ui.Form(kKeyForm, c.name, L"Up to three. Press them in a field; Backspace clears it", L"Save", 48, [](Ui& ui, Rect in, void*) {
            KeyFields(ui, in.CutTop(28), kKeyForm + 0x10);
            in.CutTop(2);
            KeyNote(ui, in);
            return false;
        }, nullptr, more, !as_usual);
        if (r == 2) {           // to look at first, like any other change
            memcpy(f.k, usual, sizeof usual);
            f.why = {};
            ui.OpenDialog(kKeyForm);
            ui.Focus(kKeyForm + 0x10);
            return;
        }
        Keys old;
        KeysNow(f.who, old);
        if (r == 1 && memcmp(old, f.k, sizeof old)) { GiveKeys(f.who, f.k); SaveCustom(ui); SaidKeys(ui, f.who, L"\u201C%s\u201D has no keys of its own now"); }
        if (r >= 0) OpenKeyList(ui, false);
        return;
    }
    if (ui.IsOpen(kOwnForm)) {
        bool old = f.who != kNewOwn, ready = !Trim(f.name.View()).empty() && !Trim(f.line.View()).empty();
        const Str more[] = {L"Delete\u2026"};
        int r = ui.Form(kOwnForm, old ? L"Your command" : L"New command of your own", ready ? L"Tab goes to the next field" : L"Give it a name, and say what it runs", old ? L"Save" : L"Add", 200, OwnBody, nullptr, more, old, {}, ready);
        if (r == 2) { ui.OpenDialog(kOwnDelete); return; }
        if (r == 1) {
            int at = old ? FindOwn(f.was) : -1;
            OwnCmd* c = at < 0 ? (OwnCmd*)calloc(1, sizeof(OwnCmd)) : g_own[at];
            if (!c) abort();
            if (at < 0) { at = g_own.n; g_own.Push(c); }
            Str name = Trim(f.name.View()), line = Trim(f.line.View());
            wcsncpy_s(c->name, name.data(), name.size());
            wcsncpy_s(c->line, line.data(), line.size());
            c->how = (RunHow)f.how;
            c->menu = f.menu;
            GiveKeys(kOwn + at, f.k);
            SaveCustom(ui);
            SaidKeys(ui, kOwn + at, L"\u201C%s\u201D is in the command list now");
        }
        if (r >= 0 && f.list) OpenKeyList(ui, r == 1 && !old);
        return;
    }
    if (ui.IsOpen(kOwnDelete)) {
        wchar_t b[120];
        int r = ui.Dialog(kOwnDelete, Fmt(b, L"Delete \u201C%s\u201D?", f.was.name), L"The program that it starts stays as it is.", L"Delete", nullptr, true);
        if (int at = r == 1 ? FindOwn(f.was) : -1; at >= 0) {
            Keys k;
            KeysNow(kOwn + at, k);
            free(g_own[at]);
            g_own.Remove(at);
            GiveBack(k, cNone);
            SaveCustom(ui);
            ui.Toast(Fmt(b, L"\u201C%s\u201D is gone", f.was.name), icon::Check);
        }
        if (r >= 0) OpenKeyList(ui, r == 1);
    }
}

// ------------------------------------------------------------------ settings
// "k" is for a command with other keys than usual, and "o" for one of the user's own.
static void PutCustom(Arr<wchar_t>& out) {
    auto keys = [](const Keys& k, wchar_t (&b)[160]) {
        b[0] = 0;
        for (Hotkey x : k) if (wchar_t t[48]; x.vk) { if (b[0]) wcscat_s(b, L"|"); wcscat_s(b, KeyText(x, t, true).data()); }
        if (!b[0]) wcscpy_s(b, L"-");
    };
    wchar_t b[160];
    for (const CmdInfo& c : kCmds) if (g_keys[c.id]) { keys(g_keys[c.id]->k, b); Put(out, L"k %s\t%s\n", b, c.name); }
    for (wchar_t* u : g_unknown) Put(out, L"%s\n", u);
    for (OwnCmd* c : g_own) { keys(c->keys.k, b); Put(out, L"o %d %d %s\t%s\t%s\n", (int)c->how, (int)c->menu, b, c->name, c->line); }
}
static void ClearCustom() {
    for (KeySet*& s : g_keys) { free(s); s = nullptr; }
    for (OwnCmd* c : g_own) free(c);
    for (wchar_t* u : g_unknown) free(u);
    g_own.Clear();
    g_unknown.Clear();
}
static void ReadCustom(wchar_t* line) {
    auto keys = [](wchar_t* s, const Keys& usual, Keys& k) {
        int n = 0;
        for (wchar_t* ctx = nullptr, *p = wcstok_s(s, L"|", &ctx); p && n < kMostKeys; p = wcstok_s(nullptr, L"|", &ctx)) {
            Hotkey x = KeyFrom(p);      // someone may have typed it into the file: a letter alone would get in the way of everything
            if (x.vk && (x.mods & (ModCtrl | ModAlt) || KeyProblem(x).empty() || HasKey(usual, x))) k[n++] = x;
        }
    };
    wchar_t* tab = wcschr(line, L'\t');
    if (!tab || !tab[1]) return;
    Keys k{}, usual{};
    if (line[0] == 'k') {
        for (const CmdInfo& c : kCmds) if (!wcscmp(c.name, tab + 1)) {
            *tab = 0;
            UsualKeys(c, usual);
            keys(line + 2, usual, k);
            TakeKeys(c.id, k);
            return;
        }
        g_unknown.Push(_wcsdup(line));
        return;
    }
    wchar_t *end, *second = wcschr(tab + 1, L'\t');
    if (!second || !second[1] || second == tab + 1) return;
    *tab = *second = 0;
    OwnCmd* c = (OwnCmd*)calloc(1, sizeof(OwnCmd));
    if (!c) abort();
    c->how = (RunHow)Clamp((int)wcstol(line + 1, &end, 10), 0, 2);
    c->menu = wcstol(end, &end, 10) != 0;
    wcsncpy_s(c->name, tab + 1, _TRUNCATE);
    wcsncpy_s(c->line, second + 1, _TRUNCATE);
    while (*end == ' ') end++;
    keys(end, usual, k);
    g_own.Push(c);
    TakeKeys(kOwn + g_own.n - 1, k);
}
