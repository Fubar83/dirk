// The views of the tools that cover the panes: renaming several items, and syncing two folders. Part of main.cpp.
constexpr Id kRenFind = 0xBA7C0100, kRenWith = 0xBA7C0200, kRenName = 0xBA7C0300, kRenStart = 0xBA7C0400, kSyncAsk = 0xD1A106EB;

static Rect ToolBar(Ui& ui, Rect& r, wchar_t glyph, Str title) {
    const Theme& th = ui.theme;
    ui.Fill(r, th.panel);
    Rect bar = r.CutTop(32);
    ui.Fill(bar, th.window);
    ui.Fill({bar.x0, bar.y1 - 1, bar.x1, bar.y1}, th.border);
    Caption(ui, bar);
    bar.CutLeft(12);
    ui.Icon(bar.CutLeft(16), glyph, 13, th.accent);
    bar.CutLeft(8);
    ui.Text(bar, title, {Font::Semibold, 12.5f}, th.text);
    return bar;
}

// -------------------------------------------------------------- batch rename
struct RenameRow { u32 path, leaf; u64 time; bool dir; enum : u8 { Fine, Same, Invalid, Twice, Taken } state; wchar_t to[256]; };
static struct {
    Arr<wchar_t> paths;             // the old ones, each ending with a null
    Arr<RenameRow> rows;
    Arr<u64> listed;                // hashes of the old paths, sorted
    Arr<u64> there;                 // of all names in the folder; not used for items from several folders
    bool flat, ext;
    int letters, changes, problems;
    wchar_t find_text[128], with_text[128], name_text[128], start_text[12];
    TextBuf find, with, name, start;
    Scroll scroll;
} g_ren;

static void PutText(wchar_t (&out)[256], int& n, Str s) { for (wchar_t c : s) if (n < 255) out[n++] = c; else n = 256; }

static void PlanRename() {
    auto& g = g_ren;
    g.changes = g.problems = 0;
    int count = _wtoi(g.start.data);
    Arr<u64> fresh;
    for (RenameRow& row : g.rows) {
        const wchar_t *path = g.paths.data + row.path, *old = path + row.leaf;
        Str whole = old, stem = whole, ext{};
        if (!row.dir && !g.ext) { size_t dot = whole.rfind(L'.'); if (dot != Str::npos && dot) { stem = whole.substr(0, dot); ext = whole.substr(dot); } }
        // 1. Find and replace, whatever the case of the letters.
        wchar_t part[256];
        int n = 0;
        Str f = g.find.View();
        for (size_t i = 0; i < stem.size();) {
            bool hit = f.size() && i + f.size() <= stem.size();
            for (size_t k = 0; hit && k < f.size(); k++) hit = FoldCase(stem[i + k]) == FoldCase(f[k]);
            if (hit) { PutText(part, n, g.with.View()); i += f.size(); }
            else PutText(part, n, stem.substr(i++, 1));
        }
        bool fits = n < 256;
        Str replaced{part, (size_t)Min(n, 255)};
        // 2. The pattern.
        int out = 0;
        Str p = g.name.View();
        for (size_t i = 0; i < p.size();) {
            if (p[i] == '*') { PutText(row.to, out, replaced); i++; }
            else if (p[i] == '#') {
                int width = 0;
                while (i < p.size() && p[i] == '#') { i++; width++; }
                wchar_t b[32];
                PutText(row.to, out, Fmt(b, L"%0*d", Min(width, 12), count));
            } else if (p.substr(i, 6) == L"{date}") {
                wchar_t b[32];
                PutText(row.to, out, FormatTime(row.time, b).substr(0, 10));
                i += 6;
            } else PutText(row.to, out, p.substr(i++, 1));
        }
        count++;
        fits &= out < 256;
        // 3. Upper and lower case.
        out = Min(out, 255);
        if (g.letters == 1 || g.letters == 3) CharLowerBuffW(row.to, out);
        if (g.letters == 2) CharUpperBuffW(row.to, out);
        if (g.letters == 3) for (int i = 0; i < out; i++) if (!i || !(IsCharAlphaNumericW(row.to[i - 1]) || row.to[i - 1] == '\'')) CharUpperBuffW(row.to + i, 1);
        PutText(row.to, out, ext);
        fits &= out < 256 && row.leaf + out < kMaxPath;
        row.to[Min(out, 255)] = 0;

        row.state = !fits || !ValidName(row.to) ? RenameRow::Invalid : !wcscmp(row.to, old) ? RenameRow::Same : RenameRow::Fine;
        wchar_t to[kMaxPath + 260];
        Str full = Fmt(to, L"%.*s%s", (int)row.leaf, path, row.to);
        u64 h = HashName(full);
        fresh.Push(h);
        // Names of others in the batch are free by then, or else show up as given twice.
        if (row.state == RenameRow::Fine && !HasHash(g.listed, h) && (g.flat ? GetFileAttributesW(to) != INVALID_FILE_ATTRIBUTES : HasHash(g.there, HashName(row.to)))) row.state = RenameRow::Taken;
    }
    Arr<u64> sorted;
    memcpy(sorted.Grow(fresh.n), fresh.data, fresh.n * sizeof(u64));
    Sort(sorted.data, sorted.n, [](u64 a, u64 b) { return a < b; });
    Arr<u64> twice;
    for (int i = 1; i < sorted.n; i++) if (sorted[i] == sorted[i - 1]) twice.Push(sorted[i]);
    for (int i = 0; i < g.rows.n; i++) {
        RenameRow& row = g.rows[i];
        if (row.state <= RenameRow::Same && HasHash(twice, fresh[i])) row.state = RenameRow::Twice;
        g.changes += row.state == RenameRow::Fine;
        g.problems += row.state > RenameRow::Same;
    }
    fresh.Free();
    sorted.Free();
    twice.Free();
}

static void OpenRename(Ui& ui, Tab& t) {
    auto& g = g_ren;
    if (!t.list) return;
    g.paths.Clear();
    g.rows.Clear();
    g.listed.Clear();
    g.there.Clear();
    g.flat = t.list->flat;
    auto add = [&](Entry& e) {
        wchar_t p[kMaxPath];
        JoinPath(t.path, t.list->Name(e), p);
        const wchar_t* leaf = wcsrchr(p, L'\\');
        int n = (int)wcslen(p) + 1;
        g.rows.Push({(u32)g.paths.n, (u32)(leaf - p) + 1, e.time, e.dir});
        memcpy(g.paths.Grow(n), p, n * sizeof(wchar_t));
        g.listed.Push(HashName(p));
    };
    // In the order on screen, which is what the numbers follow. A filter may hide some of the marked ones.
    if (t.marked) {
        for (int i : t.view) if (t.list->items[i].marked) add(t.list->items[i]);
    } else for (int i : t.view) add(t.list->items[i]);
    if (!g.rows.n) return;
    if (!g.flat) for (Entry& e : t.list->items) g.there.Push(HashName(t.list->Name(e)));
    for (Arr<u64>* a : {&g.listed, &g.there}) Sort(a->data, a->n, [](u64 x, u64 y) { return x < y; });
    g.find = {g.find_text, ARRAYSIZE(g.find_text)};
    g.with = {g.with_text, ARRAYSIZE(g.with_text)};
    g.name = {g.name_text, ARRAYSIZE(g.name_text)};
    g.start = {g.start_text, ARRAYSIZE(g.start_text)};
    g.find.Set({});
    g.with.Set({});
    g.name.Set(L"*");
    g.start.Set(L"1");
    g.letters = 0;
    g.ext = false;
    g.scroll = {};
    PlanRename();
    g_tool = Tool::Rename;
    ui.Focus(kRenFind);
    ui.Redraw();
}

static void RenameView(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    auto& g = g_ren;
    wchar_t b[200];
    ToolBar(ui, r, icon::Rename, Fmt(b, g.rows.n == 1 ? L"Rename %d item" : L"Rename %d items", g.rows.n));
    ui.PushClip(r);
    TextStyle tiny{Font::Text, 12};
    Rect foot = r.CutBottom(48);
    bool changed = false;
    auto field = [&](Rect& row, float label, float w, Str name, Id id, TextBuf& buf, Str hint) {
        ui.Text(row.CutLeft(label), name, tiny, th.muted);
        changed |= ui.TextField(row.CutLeft(w).Center(w, 28), id, buf, hint);
        row.CutLeft(16);
    };
    Rect top = r.CutTop(r.W() > 760 ? 104.0f : 140.0f).Inset(16, 10);
    float half = (top.W() - 16) / 2;
    Rect row = top.CutTop(30);
    field(row, 76, half - 76, L"Find", kRenFind, g.find, L"Text in the name");
    field(row, 84, half - 84, L"Replace with", kRenWith, g.with, L"Nothing");
    top.CutTop(6);
    row = top.CutTop(30);
    bool wide = r.W() > 760;
    field(row, 76, half - 76, L"New name", kRenName, g.name, L"*");
    field(row, 84, 52, L"Count from", kRenStart, g.start, L"1");
    if (!wide) { top.CutTop(6); row = top.CutTop(30); }
    static const Str letters[] = {L"Aa", L"aa", L"AA", L"Title"};
    changed |= ui.Segmented(row.CutLeft(176).Center(176, 26), ui.MakeId(L"letters"), letters, 4, g.letters);
    row.CutLeft(14);
    if (row.W() > 60) changed |= ui.Checkbox(row.CutLeft(Min(130.0f, row.W())), L"Extension too", g.ext);
    top.CutTop(2);
    ui.Text(top, L"*  old name      ##  number, one digit per #      {date}  day it was changed", {Font::Text, 11.5f}, th.faint);
    if (changed) { PlanRename(); ui.Redraw(); }

    ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
    r.y0 += 1;
    constexpr float h = 24;
    Id id = ui.MakeId(L"rename");
    double content = g.rows.n * (double)h + 8;
    if (ui.Key(VK_NEXT)) g.scroll.target += r.H() - h;
    if (ui.Key(VK_PRIOR)) g.scroll.target -= r.H() - h;
    if (ui.Key(VK_DOWN)) g.scroll.target += h;
    if (ui.Key(VK_UP)) g.scroll.target -= h;
    ui.BeginScroll(r, id, content, g.scroll);
    int first = Max(0, (int)(g.scroll.pos / h)), last = Min(g.rows.n, first + (int)(r.H() / h) + 2);
    for (int i = first; i < last; i++) {
        RenameRow& x = g.rows[i];
        float y = r.y0 + 4 + (float)(i * (double)h - g.scroll.pos);
        Rect line = Rect{r.x0, y, r.x1, y + h}.Inset(16, 0);
        if (x.state > RenameRow::Same) ui.Fill({r.x0, y, r.x1, y + h}, Fade(th.danger, 0.12f));
        Rect from = line.CutLeft(half - 24);
        ui.Text(from, g.paths.data + x.path + x.leaf, {}, th.muted);
        ui.Icon(line.CutLeft(40), icon::Forward, 10, x.state == RenameRow::Same ? th.faint : th.muted);
        static const wchar_t* why[] = {nullptr, nullptr, L"Not a valid name", L"Used twice", L"Already exists"};
        if (why[x.state]) ui.Text(line.CutRight(110), why[x.state], tiny, th.danger, Align::Right);
        ui.Text(line, x.state == RenameRow::Same ? Str{L"stays the same"} : Str{x.to}, {}, x.state == RenameRow::Same ? th.faint : x.state == RenameRow::Fine ? th.text : th.danger);
    }
    ui.EndScroll(r, id, content, g.scroll);

    ui.Fill(foot, th.window);
    ui.Fill({foot.x0, foot.y0, foot.x1, foot.y0 + 1}, th.border);
    foot = foot.Inset(16, 10);
    bool can = g.changes && !g.problems;
    bool go = ui.Button(foot.CutRight(100), L"Rename", can ? ButtonKind::Primary : ButtonKind::Normal);
    foot.CutRight(8);
    bool no = ui.Button(foot.CutRight(90), L"Cancel");
    ui.Text(foot, g.problems ? Fmt(b, g.problems == 1 ? L"%d name can't be used" : L"%d names can't be used", g.problems) : g.changes ? Fmt(b, g.changes == 1 ? L"%d name changes" : L"%d names change", g.changes) : Str{L"No name changes yet"},
            tiny, g.problems ? th.danger : th.muted);
    ui.PopClip();
    go |= ui.Key(VK_RETURN);
    no |= ui.Key(VK_ESCAPE);
    if (go && can) {
        g_op_paths.Clear();
        for (RenameRow& x : g.rows) if (x.state == RenameRow::Fine) {
            const wchar_t* p = g.paths.data + x.path;
            int n = (int)wcslen(p) + 1, m = (int)wcslen(x.to) + 1;
            memcpy(g_op_paths.Grow(n), p, n * sizeof(wchar_t));
            memcpy(g_op_paths.Grow(x.leaf), p, x.leaf * sizeof(wchar_t));
            memcpy(g_op_paths.Grow(m), x.to, m * sizeof(wchar_t));
        }
        g_op_paths.Push(0);
        g_op_count = g.changes;
        GiveOp(ui, Op::RenameAll, nullptr);
        ClearMarks(Cur());
        no = true;
    }
    if (no) { CloseTool(); ui.Focus(0); ui.Redraw(); }
}

// ---------------------------------------------------------------------- sync
static struct {
    SyncJob* job;
    SyncMsg* m;                     // the result, or null while comparing
    u32 id;
    u64 scanned;
    wchar_t path[2][kMaxPath];
    int mode, cursor;
    bool all;                       // show what is skipped, too
    Arr<int> view;
    Scroll scroll;
} g_sync;

static void CloseTool() {
    if (g_sync.job) EndSync(g_sync.job);
    g_sync.job = nullptr;
    FreeMsg(g_sync.m);
    g_sync.m = nullptr;
    g_tool = Tool::None;
}

static void SyncRows() {
    auto& g = g_sync;
    g.view.Clear();
    if (g.m) for (int i = 0; i < g.m->rows.n; i++) if (g.all || g.m->rows[i].act != SyncRow::Skip) g.view.Push(i);
    g.cursor = Min(Max(g.cursor, 0), g.view.n - 1);
}

static void CompareAgain(Ui& ui) {
    auto& g = g_sync;
    CloseTool();
    g.scanned = 0;
    g.view.Clear();
    g.cursor = 0;
    g.scroll = {};
    g.job = StartSync(++g.id, g.path[0], g.path[1]);
    g_tool = Tool::Sync;
    ui.Focus(0);
    ui.Redraw();
}

static void OpenSync(Ui& ui) {
    if (!Other() || !IsFiles(g_panes[0]) || !IsFiles(g_panes[1])) { ui.Toast(L"Open the two folders to sync in the left and the right pane", icon::Info); return; }
    const wchar_t *l = Cur(g_panes[0]).path, *r = Cur(g_panes[1]).path;
    if (Inside(l, r) || Inside(r, l)) { ui.Toast(Inside(l, r) && Inside(r, l) ? L"Both panes show the same folder" : L"One of the folders is inside the other", icon::Info); return; }
    wcscpy_s(g_sync.path[0], l);
    wcscpy_s(g_sync.path[1], r);
    g_sync.mode = 0;                // the one that never deletes, whatever was used last
    CompareAgain(ui);
}

static void OnSync(Ui& ui, SyncMsg* m) {
    auto& g = g_sync;
    if (!g.job || m->id != g.id) { FreeMsg(m); return; }
    g.scanned = m->scanned;
    ui.Redraw();
    if (!m->done) { FreeMsg(m); return; }
    EndSync(g.job);
    g.job = nullptr;
    g.m = m;
    PlanSync(*m, (SyncMode)g.mode);
    SyncRows();
}

static bool CanDo(const SyncRow& r, SyncRow::Act a) {
    if (a == SyncRow::Skip) return true;
    if (r.state == SyncRow::Mismatch) return false;
    bool one = r.state == SyncRow::LeftOnly || r.state == SyncRow::RightOnly;
    return a == SyncRow::Remove ? one : r.state != (a == SyncRow::ToRight ? SyncRow::RightOnly : SyncRow::LeftOnly);
}

static void RunSync(Ui& ui) {
    auto& g = g_sync;
    g_op_paths.Clear();
    g_op_count = 0;
    auto put = [](const wchar_t* s) { int n = (int)wcslen(s) + 1; memcpy(g_op_paths.Grow(n), s, n * sizeof(wchar_t)); };
    for (SyncRow& x : g.m->rows) {
        if (x.act == SyncRow::Skip) continue;
        wchar_t p[2][kMaxPath];
        for (int i = 0; i < 2; i++) JoinPath(g.path[i], g.m->Name(x), p[i]);
        int from = x.act == SyncRow::Remove ? x.state == SyncRow::RightOnly : x.act == SyncRow::ToLeft;
        put(x.act == SyncRow::Remove ? L"d" : x.state == SyncRow::LeftOnly || x.state == SyncRow::RightOnly ? L"c" : L"r");
        put(p[from]);
        put(p[!from]);
        g_op_count++;
    }
    g_op_paths.Push(0);
    GiveOp(ui, Op::Sync, nullptr);
    CloseTool();
    ui.Redraw();
}

static void SyncView(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    auto& g = g_sync;
    wchar_t b[300], n1[32], n2[32];
    TextStyle tiny{Font::Text, 12};
    ToolBar(ui, r, icon::Refresh, L"Sync");
    ui.PushClip(r);
    Rect foot = r.CutBottom(48), top = r.CutTop(48).Inset(16, 10);
    static const Str modes[] = {L"Both ways", L"Update right", L"Mirror to right", L"Update left", L"Mirror to left"};
    static const Str what[] = {L"The newer file wins, and nothing is deleted.", L"Copies what is new or newer. Nothing is deleted.", L"Replaces and deletes on the right.",
                               L"Copies what is new or newer. Nothing is deleted.", L"Replaces and deletes on the left."};
    float mw = Min(560.0f, top.W());
    if (ui.Segmented(top.CutLeft(mw), ui.MakeId(L"mode"), modes, 5, g.mode) && g.m) { PlanSync(*g.m, (SyncMode)g.mode); g.scroll = {}; SyncRows(); }
    top.CutLeft(16);
    if (top.W() > 130 && ui.Checkbox(top.CutRight(118), L"Show skipped", g.all)) SyncRows();
    if (top.W() > 200) ui.Text(top, what[g.mode], tiny, th.muted);

    // Columns: the name, date and size on the left, what happens, date and size on the right.
    bool dates = r.W() > 860;
    float side = dates ? 200.0f : 76.0f, act = 44;
    Rect head = r.CutTop(24);
    ui.Fill({head.x0, head.y0, head.x1, head.y0 + 1}, th.border);
    ui.Fill({head.x0, head.y1 - 1, head.x1, head.y1}, th.border);
    head = head.Inset(16, 0);
    auto last_part = [](const wchar_t* p) { const wchar_t* s = wcsrchr(p, L'\\'); return s && s[1] ? s + 1 : p; };
    ui.Text(head.CutRight(side), Fmt(b, L"Right: %s", last_part(g.path[1])), tiny, th.muted, Align::Right);
    head.CutRight(act);
    ui.Text(head.CutRight(side), Fmt(b, L"Left: %s", last_part(g.path[0])), tiny, th.muted, Align::Right);
    ui.Text(head, L"Name", tiny, th.text);

    int to[2] = {}, gone = 0, over = 0;
    u64 bytes = 0;
    if (g.m) for (SyncRow& x : g.m->rows) {
        if (x.act == SyncRow::Remove) gone++;
        if (x.act != SyncRow::ToLeft && x.act != SyncRow::ToRight) continue;
        to[x.act == SyncRow::ToLeft]++;
        bytes += x.size[x.act == SyncRow::ToLeft];
        over += x.state != SyncRow::LeftOnly && x.state != SyncRow::RightOnly;
    }
    int work = to[0] + to[1] + gone;
    bool go = false, close = false;
    if (!g.m) {
        Str s = FormatCount(g.scanned, n1);
        EmptyState(ui, r, icon::Refresh, L"Comparing\u2026", Fmt(b, L"%.*s items looked at", (int)s.size(), s.data()));
    } else if (g.m->failed) EmptyState(ui, r, icon::Lock, L"One of the folders can't be read", L"Nothing can be compared.");
    else if (!g.view.n) {
        Str s = FormatCount(g.m->same, n1);
        EmptyState(ui, r, icon::Check, g.m->rows.n ? L"Nothing to do this way" : L"Both folders are the same",
                   g.m->rows.n ? Fmt(b, g.m->rows.n == 1 ? L"%d difference is skipped." : L"%d differences are skipped.", g.m->rows.n) : Fmt(b, L"%.*s files compared.", (int)s.size(), s.data()));
    } else {
        constexpr float h = 24;
        int page = Max(1, (int)(r.H() / h) - 1), was = g.cursor;
        if (ui.Key(VK_DOWN)) g.cursor++;
        if (ui.Key(VK_UP)) g.cursor--;
        if (ui.Key(VK_NEXT)) g.cursor += page;
        if (ui.Key(VK_PRIOR)) g.cursor -= page;
        if (ui.Key(VK_HOME)) g.cursor = 0;
        if (ui.Key(VK_END)) g.cursor = g.view.n - 1;
        g.cursor = Clamp(g.cursor, 0, g.view.n - 1);
        SyncRow& at = g.m->rows[g.view[g.cursor]];
        if (ui.Key(VK_RIGHT) && CanDo(at, SyncRow::ToRight)) at.act = SyncRow::ToRight;
        if (ui.Key(VK_LEFT) && CanDo(at, SyncRow::ToLeft)) at.act = SyncRow::ToLeft;
        if (ui.Key(VK_DELETE) && CanDo(at, SyncRow::Remove)) at.act = SyncRow::Remove;
        if (ui.Key(VK_SPACE)) {
            if (at.act != SyncRow::Skip) at.act = SyncRow::Skip;
            else {
                SyncRow::Act a = at.state == SyncRow::RightOnly || at.state == SyncRow::RightNewer ? SyncRow::ToLeft : SyncRow::ToRight;
                if (CanDo(at, a)) at.act = a;
            }
            g.cursor = Min(g.cursor + 1, g.view.n - 1);
        }
        if (g.cursor != was) ui.ScrollTo(g.scroll, g.cursor * (double)h, (g.cursor + 1) * (double)h + 8, r.H());
        Id id = ui.MakeId(L"sync");
        double content = g.view.n * (double)h + 8;
        ui.BeginScroll(r, id, content, g.scroll);
        int first = Max(0, (int)(g.scroll.pos / h)), last = Min(g.view.n, first + (int)(r.H() / h) + 2);
        for (int i = first; i < last; i++) {
            SyncRow& x = g.m->rows[g.view[i]];
            float y = r.y0 + 4 + (float)(i * (double)h - g.scroll.pos);
            Rect row{r.x0, y, r.x1, y + h}, in = row.Inset(16, 0);
            Rect rs = in.CutRight(side), mid = in.CutRight(act), ls = in.CutRight(side);
            // The button comes first, so that it gets the mouse.
            Signal m = ui.Interact(id + 1001 + (u64)i * 2, mid), s = ui.Interact(id + 1000 + (u64)i * 2, row);
            if (s.pressed || m.pressed) g.cursor = i;
            if (m.clicked) for (int k = 1; k < 4; k++) {
                SyncRow::Act a = SyncRow::Act((x.act + k) % 4);
                if (CanDo(x, a)) { x.act = a; ui.Redraw(); break; }
            }
            if (i == g.cursor) ui.Box(row, Fade(th.accent, th.dark ? 0.42f : 0.28f), th.accent);
            else if (s.hot || m.hot) ui.Fill(row, th.hover);
            bool skip = x.act == SyncRow::Skip;
            Look look = {x.dir ? icon::Folder : icon::Page, x.dir ? 0xE5B454u : 0x9AA4AEu};
            ui.Icon(in.CutLeft(16), look.icon, 13, Fade(Rgb(look.color), skip ? 0.5f : 1.0f));
            in.CutLeft(8);
            Str name = g.m->Name(x), folder{};
            size_t cut = name.rfind(L'\\');
            if (cut != Str::npos) { folder = name.substr(0, cut); name = name.substr(cut + 1); }
            ui.Text(in, name, {}, skip ? th.faint : th.text);
            in.CutLeft(ui.TextWidth(name) + 12);
            if (folder.size() && in.W() > 40) ui.Text(in, folder, {Font::Text, 11.5f}, th.faint);
            for (int k = 0; k < 2; k++) {
                Rect c = k ? rs : ls;
                if (x.state == (k ? SyncRow::LeftOnly : SyncRow::RightOnly)) continue;
                bool newer = x.state == (k ? SyncRow::RightNewer : SyncRow::LeftNewer);
                Color col = skip ? th.faint : newer ? th.text : th.muted;
                ui.Text(c.CutRight(72), x.dir && x.state != SyncRow::Mismatch ? Str{L"Folder"} : FormatSize(x.size[k], n1), tiny, col, Align::Right);
                if (dates) ui.Text(c, FormatTime(x.time[k], n2), tiny, col, Align::Right);
            }
            Rect pill = mid.Center(28, 18);
            if (m.hot) ui.Fill(pill, th.press, 4);
            if (skip) ui.Text(pill, L"\u2013", {}, th.faint, Align::Center);
            else ui.Icon(pill, x.act == SyncRow::ToRight ? icon::Forward : x.act == SyncRow::ToLeft ? icon::Back : icon::Delete, 11, x.act == SyncRow::Remove ? th.danger : th.accent);
            ui.Tooltip(m, id + 1001 + (u64)i * 2, x.state == SyncRow::Mismatch ? L"A file on one side and a folder on the other. Rename one of them first" : skip ? L"Skipped. Click to change" :
                       x.act == SyncRow::Remove ? L"To the Recycle Bin. Click to change" : x.act == SyncRow::ToRight ? L"Left to right. Click to change" : L"Right to left. Click to change");
        }
        ui.EndScroll(r, id, content, g.scroll);
    }

    ui.Fill(foot, th.window);
    ui.Fill({foot.x0, foot.y0, foot.x1, foot.y0 + 1}, th.border);
    foot = foot.Inset(16, 10);
    go = ui.Button(foot.CutRight(100), L"Sync", work ? ButtonKind::Primary : ButtonKind::Normal);
    foot.CutRight(8);
    close = ui.Button(foot.CutRight(90), L"Cancel");
    foot.CutRight(12);
    if (g.m && (g.m->unread || g.m->links)) {
        wchar_t w[160];
        Str s = g.m->unread ? Fmt(w, g.m->unread == 1 ? L"%d folder can't be read and is left out" : L"%d folders can't be read and are left out", g.m->unread) : Fmt(w, g.m->links == 1 ? L"%d link left out" : L"%d links left out", g.m->links);
        ui.Text(foot.CutRight(Min(ui.TextWidth(s, tiny) + 12, foot.W() / 2)), s, tiny, g.m->unread ? th.danger : th.faint, Align::Right);
    }
    if (work) {
        Str z = FormatSize(bytes, n1);
        ui.Text(foot, Fmt(b, L"%d to the right, %d to the left, %d deleted.  Files: %.*s", to[0], to[1], gone, (int)z.size(), z.data()), tiny, th.muted);
    }
    ui.PopClip();

    if (ui.Key(VK_F5)) { CompareAgain(ui); return; }
    go |= ui.Key(VK_RETURN);
    close |= ui.Key(VK_ESCAPE);
    if (go && work) {
        if (!over && !gone) { RunSync(ui); return; }
        ui.OpenDialog(kSyncAsk);
    } else if (close) { CloseTool(); ui.Redraw(); return; }
    if (ui.IsOpen(kSyncAsk)) {
        wchar_t d[160], a1[64] = {}, a2[64] = {};
        if (over) Fmt(a1, over == 1 ? L"%d file is replaced for good" : L"%d files are replaced for good", over);
        if (gone) Fmt(a2, gone == 1 ? L"%d item goes to the Recycle Bin" : L"%d items go to the Recycle Bin", gone);
        Fmt(d, L"%s%s%s.", a1, over && gone ? L", and " : L"", a2);
        if (ui.Dialog(kSyncAsk, Fmt(b, work == 1 ? L"Make %d change?" : L"Make %d changes?", work), d, L"Sync") == 1) RunSync(ui);
    }
}
