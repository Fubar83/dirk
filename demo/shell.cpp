// Shell integration: icons and thumbnails, previews, file operations, file clipboard.
#include "files.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl_core.h>
#include <sherrors.h>
#include <stdio.h>

using namespace fl;

// ------------------------------------------------------- icons and thumbnails
struct Job { u64 key; int px; bool thumb; wchar_t* path; };
static Arr<Job> s_jobs;
static SRWLOCK s_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_more = CONDITION_VARIABLE_INIT;
static int s_threads, s_idle;

static void Extract(const Job& j, ImageMsg* m) {
    IShellItemImageFactory* f = nullptr;
    HBITMAP bmp = nullptr;
    if (FAILED(SHCreateItemFromParsingName(j.path, nullptr, IID_PPV_ARGS(&f)))) return;
    // The shell answers E_PENDING while it is still working an icon out.
    for (int tries = 0; tries < 60 && f->GetImage({j.px, j.px}, j.thumb ? SIIGBF_RESIZETOFIT : SIIGBF_ICONONLY, &bmp) == E_PENDING; tries++) Sleep(20);
    f->Release();
    if (!bmp) return;
    BITMAP b{};
    GetObjectW(bmp, sizeof b, &b);
    int w = b.bmWidth, h = abs(b.bmHeight);
    if (w > 0 && h > 0 && w <= 512 && h <= 512 && (m->px = (u32*)malloc(w * h * 4)) != nullptr) {
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        HDC dc = GetDC(nullptr);
        GetDIBits(dc, bmp, 0, h, m->px, &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, dc);
        u32 any = 0;
        for (int i = 0; i < w * h; i++) any |= m->px[i];
        if (!(any >> 24)) for (int i = 0; i < w * h; i++) m->px[i] |= 0xFF000000;   // no alpha channel: opaque
        m->w = w;
        m->h = h;
    }
    DeleteObject(bmp);
}

static ImageMsg* NewImage(const Job& j) {
    ImageMsg* m = (ImageMsg*)calloc(1, sizeof(ImageMsg));
    if (!m) abort();
    m->kind = MsgKind::Image;
    m->key = j.key;
    return m;
}

static DWORD WINAPI ImageThread(void*) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        AcquireSRWLockExclusive(&s_lock);
        s_idle++;
        while (!s_jobs.n) SleepConditionVariableSRW(&s_more, &s_lock, INFINITE, 0);
        s_idle--;
        Job j = s_jobs[--s_jobs.n];         // newest first: that is what the user is looking at
        ReleaseSRWLockExclusive(&s_lock);
        ImageMsg* m = NewImage(j);
        Extract(j, m);
        free(j.path);
        PostMsg(m);
    }
}

void RequestImage(u64 key, const wchar_t* path, int px, bool thumb) {
    Job old{};
    AcquireSRWLockExclusive(&s_lock);
    if (s_jobs.n >= 400) { old = s_jobs[0]; s_jobs.Remove(0); }     // scrolled past long ago
    s_jobs.Push({key, px, thumb, _wcsdup(path)});
    bool spawn = !s_idle && s_threads < 3;
    if (spawn) s_threads++;
    ReleaseSRWLockExclusive(&s_lock);
    if (spawn) if (HANDLE t = CreateThread(nullptr, 0, ImageThread, nullptr, 0, nullptr)) CloseHandle(t);
    WakeConditionVariable(&s_more);
    if (old.path) {
        ImageMsg* m = NewImage(old);
        m->dropped = true;
        free(old.path);
        PostMsg(m);
    }
}

// ------------------------------------------------------------------- preview
struct PreviewJob { u32 gen; wchar_t path[kMaxPath]; };

static void AddLine(PreviewMsg* m) { m->lines.Push(m->text.n); }

static void CALLBACK PreviewWork(PTP_CALLBACK_INSTANCE, void* ctx) {
    PreviewJob* j = (PreviewJob*)ctx;
    PreviewMsg* m = (PreviewMsg*)calloc(1, sizeof(PreviewMsg));
    if (!m) abort();
    m->kind = MsgKind::Preview;
    m->gen = j->gen;
    constexpr DWORD kMax = 128 * 1024;
    u8* buf = (u8*)malloc(kMax);
    DWORD n = 0;
    HANDLE f = CreateFileW(j->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        if (buf) ReadFile(f, buf, kMax, &n, nullptr);
        LARGE_INTEGER size;
        m->cut = GetFileSizeEx(f, &size) && size.QuadPart > n;
        CloseHandle(f);
    }
    bool wide = n > 1 && buf[0] == 0xFF && buf[1] == 0xFE;
    if (!wide) for (DWORD i = 0; i < n && i < 8192; i++) if (!buf[i]) { m->binary = true; break; }
    AddLine(m);
    if (m->binary) {
        n = Min(n, (DWORD)8192);
        for (DWORD i = 0; i < n; i += 16) {
            wchar_t line[96];
            int k = swprintf_s(line, L"%06x  ", i);
            for (DWORD c = 0; c < 16; c++) k += i + c < n ? swprintf_s(line + k, 96 - k, L"%02x ", buf[i + c]) : swprintf_s(line + k, 96 - k, L"   ");
            line[k++] = ' ';
            for (DWORD c = 0; c < 16 && i + c < n; c++) line[k++] = buf[i + c] >= 32 && buf[i + c] < 127 ? buf[i + c] : L'.';
            memcpy(m->text.Grow(k), line, k * sizeof(wchar_t));
            AddLine(m);
        }
    } else if (n) {
        wchar_t* w = (wchar_t*)buf + 1;
        int wn = (int)n / 2 - 1;
        wchar_t* conv = nullptr;
        if (!wide) {
            int skip = n > 2 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF ? 3 : 0;
            if (m->cut) {       // do not split a UTF-8 sequence
                DWORD e = n;
                while (e && (buf[e - 1] & 0xC0) == 0x80) e--;
                if (e && buf[e - 1] >= 0xC0) n = e - 1;
            }
            conv = w = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
            if (!conv) abort();
            wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char*)buf + skip, n - skip, conv, n);
            if (!wn) wn = MultiByteToWideChar(CP_ACP, 0, (char*)buf + skip, n - skip, conv, n);
        }
        int col = 0;
        for (int i = 0; i < wn; i++) {
            if (w[i] == '\n') { AddLine(m); col = 0; continue; }
            if (w[i] == '\t') { do m->text.Push(L' '); while (++col % 4); continue; }
            if (w[i] < 32 || col >= 500) continue;
            m->text.Push(w[i]);
            col++;
        }
        AddLine(m);
        free(conv);
    } else AddLine(m);
    free(buf);
    free(j);
    PostMsg(m);
}

void LoadPreview(u32 gen, const wchar_t* path) {
    PreviewJob* j = (PreviewJob*)malloc(sizeof(PreviewJob));
    if (!j) return;
    j->gen = gen;
    wcscpy_s(j->path, path);
    if (!TrySubmitThreadpoolCallback(PreviewWork, j, nullptr)) free(j);
}

// ----------------------------------------------------------- file operations
struct OpJob { HWND owner; Op op; Arr<wchar_t> paths; int count; wchar_t arg[kMaxPath]; UndoSet* undo; Turn turn; };

UndoSet* NewUndo(Op op, int count) {
    UndoSet* s = (UndoSet*)calloc(1, sizeof(UndoSet));
    if (!s) abort();
    s->op = op;
    s->count = count;
    return s;
}
void AddStep(UndoSet* set, UndoStep::Kind kind, const wchar_t* from, const wchar_t* to, _ITEMIDLIST* id) {
    set->steps.Push({kind, from ? _wcsdup(from) : nullptr, to ? _wcsdup(to) : nullptr, id});
}
static void FreeStep(UndoStep& s) { free(s.from); free(s.to); CoTaskMemFree(s.id); }
void FreeUndo(UndoSet* set) {
    if (!set) return;
    for (UndoStep& s : set->steps) FreeStep(s);
    set->steps.Free();
    free(set);
}

static bool Exists(const wchar_t* p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
static bool Below(const wchar_t* folder, const wchar_t* p) {
    size_t n = wcslen(folder);
    return !_wcsnicmp(folder, p, n) && p[n] == '\\';
}
static bool PathOf(IShellItem* it, wchar_t (&out)[kMaxPath], SIGDN form = SIGDN_FILESYSPATH) {
    wchar_t* s = nullptr;
    out[0] = 0;
    if (!it || FAILED(it->GetDisplayName(form, &s)) || !s) return false;
    bool ok = !wcsncpy_s(out, s, _TRUNCATE);
    CoTaskMemFree(s);
    return ok;
}

// Notes what an operation really did, item by item, and collects the steps that reverse it. Windows may skip, merge,
// replace or rename along the way, so this cannot be worked out beforehand.
struct Recorder final : IFileOperationProgressSink {
    UndoSet* set;
    bool restoring = false;         // items come out of the Recycle Bin, so reversing that means recycling them
    Arr<wchar_t*> taken;            // destinations that already existed
    wchar_t made[kMaxPath] = {};    // the last folder that is new. It is reported before its contents, which need no steps of their own

    explicit Recorder(UndoSet* s) : set(s) {}
    void Done() { for (wchar_t* t : taken) free(t); taken.Free(); }

    void Before(IShellItem* item, IShellItem* folder, LPCWSTR name) {
        wchar_t dir[kMaxPath], leaf[kMaxPath], p[kMaxPath];
        if (!PathOf(folder, dir) || ((!name || !*name) && !PathOf(item, leaf, SIGDN_PARENTRELATIVEPARSING))) return;
        size_t n = wcslen(dir);
        _snwprintf_s(p, _TRUNCATE, L"%s%s%s", dir, n && dir[n - 1] == '\\' ? L"" : L"\\", name && *name ? name : leaf);
        if ((!made[0] || !Below(made, p)) && Exists(p)) taken.Push(_wcsdup(p));
    }
    void After(IShellItem* item, IShellItem* result, HRESULT hr, bool moved) {
        wchar_t from[kMaxPath], to[kMaxPath];
        if (FAILED(hr) || hr == COPYENGINE_S_USER_IGNORED || !PathOf(result, to)) return;
        if (made[0] && Below(made, to)) return;
        bool existed = false;
        for (int i = taken.n; i-- && !existed;) if (!_wcsicmp(taken[i], to)) { existed = true; free(taken[i]); taken.Remove(i); }
        DWORD a = GetFileAttributesW(to);
        bool folder = a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY;
        if (existed) {
            if (folder) return;     // merged: its contents report themselves
            set->replaced++;
            if (!moved || restoring) return;
        }
        if (folder) wcscpy_s(made, to);
        if (restoring || !moved) AddStep(set, UndoStep::Recycle, to, nullptr);
        else if (PathOf(item, from)) AddStep(set, UndoStep::Move, to, from);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = id == __uuidof(IUnknown) || id == __uuidof(IFileOperationProgressSink) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }     // lives on the stack of the thread that runs the operation
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem* item, LPCWSTR, HRESULT hr, IShellItem* result) override { After(item, result, hr, true); return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem* item, IShellItem* folder, LPCWSTR name) override { Before(item, folder, name); return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* result) override { After(item, result, hr, true); return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem* item, IShellItem* folder, LPCWSTR name) override { Before(item, folder, name); return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* result) override { After(item, result, hr, false); return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* item, HRESULT hr, IShellItem* result) override {
        wchar_t p[kMaxPath];
        PIDLIST_ABSOLUTE id = nullptr;
        // No result: it was too big for the Recycle Bin, or the drive has none, and it is gone.
        if (SUCCEEDED(hr) && result && PathOf(item, p) && SUCCEEDED(SHGetIDListFromObject(result, &id))) AddStep(set, UndoStep::Restore, nullptr, p, (_ITEMIDLIST*)id);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }
};

// Within a drive a move is only a change of name, and asking for it directly is ten times faster. Anything out of the
// ordinary (another drive, a name that is taken, a file in use, missing rights) fails here without effect, and is left
// to Windows, which knows how to ask, retry and elevate.
static bool QuickMove(const wchar_t* from, const wchar_t* to) { return !Exists(to) && MoveFileExW(from, to, 0); }

static HRESULT Finish(IFileOperation* op, Recorder& rec, bool& aborted) {
    DWORD cookie = 0;
    HRESULT hr = op->Advise(&rec, &cookie);
    if (SUCCEEDED(hr)) {
        hr = op->PerformOperations();
        op->Unadvise(cookie);
    }
    BOOL any = FALSE;
    op->GetAnyOperationsAborted(&any);
    aborted = any;
    return hr;
}

static HRESULT Perform(OpJob* j, Recorder& rec, bool& aborted) {
    IFileOperation* op = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR | FOFX_ADDUNDORECORD;
    // Deleting recycles; Windows still asks before anything is destroyed for good.
    if (j->op == Op::Delete) flags = FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOFX_ADDUNDORECORD;
    IShellItem* dest = nullptr;
    if (j->op == Op::Copy || j->op == Op::Move) {
        hr = SHCreateItemFromParsingName(j->arg, nullptr, IID_PPV_ARGS(&dest));
        // Copying into the folder something is already in makes a duplicate, as in Explorer.
        size_t n = wcslen(j->arg);
        while (n > 3 && j->arg[n - 1] == '\\') n--;
        const wchar_t* name = wcsrchr(j->paths.data, L'\\');
        size_t from = name ? name - j->paths.data : 0;
        if (from == 2) from = 3;
        if (j->op == Op::Copy && from == n && !_wcsnicmp(j->paths.data, j->arg, n)) flags |= FOF_RENAMEONCOLLISION;
    }
    if (SUCCEEDED(hr)) hr = op->SetOperationFlags(flags);
    if (SUCCEEDED(hr)) hr = op->SetOwnerWindow(j->owner);
    int queued = 0;
    for (const wchar_t* p = j->paths.data; SUCCEEDED(hr) && *p; p += wcslen(p) + 1) {
        const wchar_t* leaf = wcsrchr(p, L'\\');
        if (j->op == Op::Move && leaf && leaf[1]) {
            wchar_t to[kMaxPath];
            size_t n = wcslen(j->arg);
            if (_snwprintf_s(to, _TRUNCATE, L"%s%s", j->arg, n && j->arg[n - 1] == '\\' ? leaf + 1 : leaf) > 0 && QuickMove(p, to)) {
                AddStep(rec.set, UndoStep::Move, to, p);
                continue;
            }
        }
        queued++;
        IShellItem* it = nullptr;
        hr = SHCreateItemFromParsingName(p, nullptr, IID_PPV_ARGS(&it));
        if (FAILED(hr)) break;
        if (j->op == Op::Copy) hr = op->CopyItem(it, dest, nullptr, nullptr);
        if (j->op == Op::Move) hr = op->MoveItem(it, dest, nullptr, nullptr);
        if (j->op == Op::Delete) hr = op->DeleteItem(it, nullptr);
        if (j->op == Op::Rename) hr = op->RenameItem(it, j->arg, nullptr);
        it->Release();
    }
    if (SUCCEEDED(hr) && queued) hr = Finish(op, rec, aborted);
    if (dest) dest->Release();
    op->Release();
    return hr;
}

static bool StillThere(const UndoStep& s) {
    if (!s.id) return Exists(s.from);
    IShellItem* it = nullptr;
    wchar_t p[kMaxPath];
    bool there = SUCCEEDED(SHCreateItemFromIDList(s.id, IID_PPV_ARGS(&it))) && PathOf(it, p) && Exists(p);
    if (it) it->Release();
    return there;
}

// Carries out j->undo. What could not be done yet stays in it; things that no longer exist are dropped and counted.
static HRESULT Reverse(OpJob* j, Recorder& rec, bool& aborted, int& missing) {
    Arr<UndoStep>& steps = j->undo->steps;
    IFileOperation* op = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    bool recycle = false;
    int queued = 0;
    // Last in, first out: something may have been put inside something moved earlier.
    for (int i = steps.n; i-- && SUCCEEDED(hr);) {
        UndoStep& s = steps[i];
        IShellItem *it = nullptr, *dir = nullptr;
        if (s.kind == UndoStep::RemoveFolder || s.kind == UndoStep::MakeFolder) {
            bool make = s.kind == UndoStep::MakeFolder;
            if (!make && !Exists(s.from)) missing++;
            else if (make ? CreateDirectoryW(s.from, nullptr) : RemoveDirectoryW(s.from)) AddStep(rec.set, make ? UndoStep::RemoveFolder : UndoStep::MakeFolder, s.from, nullptr);
            else { hr = HRESULT_FROM_WIN32(GetLastError()); break; }
            FreeStep(s);
            steps.Remove(i);
            continue;
        }
        bool quick = s.kind == UndoStep::Move && QuickMove(s.from, s.to);
        if (quick) AddStep(rec.set, UndoStep::Move, s.to, s.from);
        if (quick || !StillThere(s) || FAILED(s.id ? SHCreateItemFromIDList(s.id, IID_PPV_ARGS(&it)) : SHCreateItemFromParsingName(s.from, nullptr, IID_PPV_ARGS(&it)))) {
            if (!quick) missing++;
            FreeStep(s);
            steps.Remove(i);
            continue;
        }
        if (s.kind == UndoStep::Recycle) { hr = op->DeleteItem(it, nullptr); recycle = true; }
        else {
            wchar_t p[kMaxPath];
            wcscpy_s(p, s.to);
            if (wchar_t* name = wcsrchr(p, L'\\')) {
                // Renaming in place also covers a change from a to A, which counts as a conflict when moving.
                size_t n = name - p;
                bool here = s.from && !_wcsnicmp(s.from, p, n + 1) && !wcschr(s.from + n + 1, L'\\');
                if (here) hr = op->RenameItem(it, name + 1, nullptr);
                else {
                    name[p + 2 == name ? 1 : 0] = 0;
                    if (!Exists(p)) SHCreateDirectoryExW(nullptr, p, nullptr);
                    hr = SHCreateItemFromParsingName(p, nullptr, IID_PPV_ARGS(&dir));
                    if (SUCCEEDED(hr)) hr = op->MoveItem(it, dir, wcsrchr(s.to, L'\\') + 1, nullptr);
                }
            }
            rec.restoring |= s.kind == UndoStep::Restore;
        }
        queued++;
        if (dir) dir->Release();
        it->Release();
    }
    if (SUCCEEDED(hr) && queued) {
        hr = op->SetOperationFlags(recycle ? FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING : FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR);
        if (SUCCEEDED(hr)) hr = op->SetOwnerWindow(j->owner);
        if (SUCCEEDED(hr)) hr = Finish(op, rec, aborted);
        int keep = 0;
        for (UndoStep& s : steps) {
            bool same = s.from && s.to && !_wcsicmp(s.from, s.to);      // only the case changed
            if (same ? FAILED(hr) || aborted : StillThere(s)) steps[keep++] = s;
            else FreeStep(s);
        }
        steps.n = keep;
    }
    op->Release();
    return hr;
}

static DWORD WINAPI OpThread(void* ctx) {
    OpJob* j = (OpJob*)ctx;
    DoneMsg* m = (DoneMsg*)calloc(1, sizeof(DoneMsg));
    if (!m) abort();
    m->kind = MsgKind::Done;
    m->op = j->op;
    m->turn = j->turn;
    m->count = j->count;
    m->back = NewUndo(j->op, j->count);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    Recorder rec(m->back);
    m->hr = j->undo ? Reverse(j, rec, m->aborted, m->missing) : Perform(j, rec, m->aborted);
    rec.Done();
    CoUninitialize();
    m->rest = j->undo;
    j->paths.Free();
    free(j);
    PostMsg(m);
    return 0;
}

static void StartJob(OpJob* j) { if (HANDLE t = CreateThread(nullptr, 0, OpThread, j, 0, nullptr)) CloseHandle(t); }

void StartOp(HWND__* owner, Op op, Arr<wchar_t> paths, int count, const wchar_t* arg) {
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = op;
    j->paths = paths;
    j->count = count;
    if (arg) wcscpy_s(j->arg, arg);
    StartJob(j);
}

void StartUndo(HWND__* owner, UndoSet* set, Turn turn) {
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = set->op;
    j->count = set->count;
    j->undo = set;
    j->turn = turn;
    StartJob(j);
}

// ----------------------------------------------------------------- clipboard
static UINT EffectFormat() { return RegisterClipboardFormatW(L"Preferred DropEffect"); }

void ClipboardPutFiles(HWND__* owner, const Arr<wchar_t>& paths, bool cut) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + paths.n * sizeof(wchar_t))) {
        DROPFILES* d = (DROPFILES*)GlobalLock(h);
        d->pFiles = sizeof(DROPFILES);
        d->fWide = TRUE;
        memcpy(d + 1, paths.data, paths.n * sizeof(wchar_t));
        GlobalUnlock(h);
        if (!SetClipboardData(CF_HDROP, h)) GlobalFree(h);
    }
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
        *(DWORD*)GlobalLock(h) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(h);
        if (!SetClipboardData(EffectFormat(), h)) GlobalFree(h);
    }
    CloseClipboard();
}

void ClipboardClear(HWND__* owner) { if (OpenClipboard(owner)) { EmptyClipboard(); CloseClipboard(); } }

bool ClipboardGetFiles(HWND__* owner, Arr<wchar_t>& paths, int& count, bool& cut) {
    count = 0;
    cut = false;
    if (!OpenClipboard(owner)) return false;
    if (HDROP d = (HDROP)GetClipboardData(CF_HDROP)) {
        count = (int)DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        for (int i = 0; i < count; i++) {
            UINT n = DragQueryFileW(d, i, nullptr, 0) + 1;
            DragQueryFileW(d, i, paths.Grow(n), n);
        }
        paths.Push(0);
    }
    if (HANDLE h = GetClipboardData(EffectFormat()))
        if (DWORD* e = (DWORD*)GlobalLock(h)) { cut = *e & DROPEFFECT_MOVE; GlobalUnlock(h); }
    CloseClipboard();
    return count > 0;
}
