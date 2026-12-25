// Shell integration: icons and thumbnails, previews, file operations, file clipboard.
#include "copy.h"
#include "archive.h"
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <shobjidl_core.h>
#include <wincodec.h>
#include <sherrors.h>
#include <stdio.h>
#include <new>

using namespace haft;

// ------------------------------------------------------- icons and thumbnails
struct Job { u64 key; int px; bool thumb; wchar_t* path; };
static Arr<Job> s_jobs;
static SRWLOCK s_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_more = CONDITION_VARIABLE_INIT;
static int s_threads, s_idle;

// Tells the shell about a file, so that it does not look for it.
struct FakeFile final : IFileSystemBindData {
    LONG refs = 1;
    WIN32_FIND_DATAW data{};
    STDMETHODIMP QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == IID_IFileSystemBindData) { *p = this; AddRef(); return S_OK; }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override { LONG n = InterlockedDecrement(&refs); if (!n) free(this); return n; }
    STDMETHODIMP SetFindData(const WIN32_FIND_DATAW* d) override { data = *d; return S_OK; }
    STDMETHODIMP GetFindData(WIN32_FIND_DATAW* d) override { *d = data; return S_OK; }
};
static HRESULT TypeItem(const wchar_t* name, bool dir, IShellItemImageFactory** f) {
    wchar_t p[MAX_PATH];
    if (_snwprintf_s(p, _TRUNCATE, L"C:\\%s", name) < 0) return E_FAIL;
    IBindCtx* b = nullptr;
    HRESULT hr = CreateBindCtx(0, &b);
    if (FAILED(hr)) return hr;
    void* m = malloc(sizeof(FakeFile));
    if (!m) abort();
    FakeFile* fake = ::new (m) FakeFile;
    fake->data.dwFileAttributes = dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    hr = b->RegisterObjectParam((LPOLESTR)STR_FILE_SYS_BIND_DATA, fake);
    fake->Release();
    if (SUCCEEDED(hr)) hr = SHCreateItemFromParsingName(p, b, IID_PPV_ARGS(f));
    b->Release();
    return hr;
}

static void Extract(const Job& j, ImageMsg* m) {
    IShellItemImageFactory* f = nullptr;
    HBITMAP bmp = nullptr;
    wchar_t file[kMaxPath], locked[kMaxPath];
    const wchar_t* path = IsBin(j.path) ? L"shell:RecycleBinFolder" : j.path;
    HRESULT hr;
    if (path[0] == '?') hr = TypeItem(path[1] ? path + 1 : L"folder", !path[1], &f);
    else if (InArchive(path)) {
        const wchar_t* leaf = wcsrchr(path, L'\\') + 1;
        if (!j.thumb) hr = TypeItem(leaf, !IsArchive(leaf), &f);        // where a tab is
        else if (UnpackTemp(path, file, locked) != ArcError::None) return;
        else hr = SHCreateItemFromParsingName(file, nullptr, IID_PPV_ARGS(&f));
    } else hr = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&f));
    if (FAILED(hr)) return;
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
    bool packed = InArchive(j->path);
    if (packed && buf) {
        u32 got = 0;
        u64 size = 0;
        ReadPacked(j->path, buf, kMax, got, size);
        n = got;
        m->cut = size > n;
    }
    HANDLE f = packed ? INVALID_HANDLE_VALUE : CreateFileW(j->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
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
struct OpJob {
    HWND owner; Op op; Arr<wchar_t> paths; int count; wchar_t arg[kMaxPath]; UndoSet* undo; Turn turn; void* token;
    UndoSet* set;           // what it takes to reverse this
    Copier copy;
    bool asked; Clash how;
    volatile bool own;
    ULONGLONG since, spent;
    // For copies out of an archive: they are unpacked to a hidden folder next to where they go, and then moved.
    wchar_t* temp;
    ArcError arc;
    int bad, odd;
    wchar_t* locked;
    int unread;
    u8* grab; size_t grabbed; HBITMAP picture;       // for Paste: what goes into the file, or a picture that still has to be made into one
};
static Arr<wchar_t*> s_temps;       // the same folders, for FinishOps
static volatile LONG s_busy;        // operations that are not waiting for Windows
static volatile bool s_closing;

UndoSet* NewUndo(Op op, int count) {
    UndoSet* s = (UndoSet*)calloc(1, sizeof(UndoSet));
    if (!s) abort();
    s->op = op;
    s->count = count;
    return s;
}
static bool Folder(const wchar_t* p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY; }
void AddStep(UndoSet* set, UndoStep::Kind kind, const wchar_t* from, const wchar_t* to, _ITEMIDLIST* id) {
    set->steps.Push({kind, from ? _wcsdup(from) : nullptr, to ? _wcsdup(to) : nullptr, id, kind == UndoStep::Move && Folder(from)});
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
        wchar_t from[kMaxPath], to[kMaxPath], record[kMaxPath];
        if (FAILED(hr) || hr == COPYENGINE_S_USER_IGNORED || !PathOf(result, to)) return;
        bool named = PathOf(item, from), restoring = named && BinRecord(from, record);      // reversing that means recycling it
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
        else if (named) AddStep(set, UndoStep::Move, to, from);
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

static HRESULT Finish(IFileOperation* op, Recorder& rec, bool& aborted) {
    DWORD cookie = 0;
    HRESULT hr = op->Advise(&rec, &cookie);
    if (SUCCEEDED(hr)) {
        InterlockedDecrement(&s_busy);
        hr = op->PerformOperations();
        InterlockedIncrement(&s_busy);
        op->Unadvise(cookie);
    }
    BOOL any = FALSE;
    op->GetAnyOperationsAborted(&any);
    aborted = any;
    return hr;
}

// For the files that a copy or a move replaces. Without questions: that they go was agreed to, and where there is no Recycle Bin they go for good.
struct BinSink final : IFileOperationProgressSink {
    Binned* list;
    int n, at = 0;
    BinSink(Binned* l, int count) : list(l), n(count) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = id == __uuidof(IUnknown) || id == __uuidof(IFileOperationProgressSink) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* item, HRESULT hr, IShellItem* result) override {
        wchar_t p[kMaxPath], bin[kMaxPath];
        PIDLIST_ABSOLUTE id = nullptr;
        if (FAILED(hr) || !result || !PathOf(item, p) || !PathOf(result, bin)) return S_OK;
        for (int i = 0; i < n; i++) {       // they come in the order in which they were given
            Binned& r = list[(at + i) % n];
            if (_wcsicmp(r.path, p)) continue;
            at = (at + i + 1) % n;
            if (!r.bin && SUCCEEDED(SHGetIDListFromObject(result, &id))) { r.id = (_ITEMIDLIST*)id; r.bin = _wcsdup(bin); }
            break;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }
};
static void BinChanged() {      // so that Explorer looks again, for the list and the icon
    PIDLIST_ABSOLUTE id;
    if (FAILED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &id))) return;
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST, id, nullptr);
    CoTaskMemFree(id);
}
static void ToBin(Binned* list, int n) {
    BinRun run{};
    wchar_t bin[kMaxPath];
    int left = 0;
    for (int i = 0; i < n; i++) if (BinFile(list[i].path, bin, run)) list[i].bin = _wcsdup(bin); else left++;
    if (left < n) BinChanged();
    if (!left) return;
    IFileOperation* op = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) return;
    BinSink sink(list, n);
    DWORD cookie = 0;
    int queued = 0;
    HRESULT hr = op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI);
    for (int i = 0; i < n && SUCCEEDED(hr); i++) {
        if (list[i].bin) continue;
        IShellItem* it = nullptr;
        if (FAILED(SHCreateItemFromParsingName(list[i].path, nullptr, IID_PPV_ARGS(&it)))) continue;
        queued += SUCCEEDED(op->DeleteItem(it, nullptr));
        it->Release();
    }
    if (SUCCEEDED(hr) && queued && SUCCEEDED(op->Advise(&sink, &cookie))) { op->PerformOperations(); op->Unadvise(cookie); }
    op->Release();
}

static void RunOwn(OpJob* j) {
    j->since = GetTickCount64();
    j->own = true;
    if (j->asked) ResolveCopy(j->copy, j->how); else RunCopy(j->copy);
    j->spent += GetTickCount64() - j->since;
    j->own = false;
}

static void DropTemp(OpJob* j) {
    if (!j->temp) return;
    EraseTree(j->temp);
    AcquireSRWLockExclusive(&s_lock);
    for (int i = 0; i < s_temps.n; i++) if (s_temps[i] == j->temp) { s_temps.Remove(i); break; }
    ReleaseSRWLockExclusive(&s_lock);
    free(j->temp);
    j->temp = nullptr;
}
static HRESULT FromArchive(OpJob* j) {
    Copier& c = j->copy;
    wchar_t dir[kMaxPath], deep[kMaxPath + 8];
    static volatile long runs;
    u32 id = GetCurrentProcessId() * 1000 + InterlockedIncrement(&runs);
    size_t n = wcslen(j->arg);
    while (n && j->arg[n - 1] == '\\') n--;
    auto make = [&] {
        swprintf_s(deep, dir[0] == '\\' ? L"\\\\?\\UNC%s" : L"\\\\?\\%s", dir[0] == '\\' ? dir + 1 : dir);
        if (!CreateDirectoryW(deep, nullptr)) return false;
        SetFileAttributesW(deep, FILE_ATTRIBUTE_HIDDEN);
        return true;
    };
    if (_snwprintf_s(dir, _TRUNCATE, L"%.*s\\~dirk-%x", (int)n, j->arg, id) < 0) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    if (!make()) {      // what may not be written to at all, such as Program Files, is left to Windows, which can ask
        DWORD err = GetLastError();
        wchar_t t[MAX_PATH];
        DWORD k = err == ERROR_ACCESS_DENIED ? GetTempPathW(MAX_PATH, t) : 0;
        if (!k || k >= MAX_PATH) return HRESULT_FROM_WIN32(err);
        swprintf_s(dir, L"%s~dirk-%x", t, id);
        if (!make()) return HRESULT_FROM_WIN32(GetLastError());
    }
    j->temp = _wcsdup(deep);
    AcquireSRWLockExclusive(&s_lock);
    s_temps.Push(j->temp);
    ReleaseSRWLockExclusive(&s_lock);

    Unpacking* u = (Unpacking*)calloc(1, sizeof(Unpacking));
    if (!u) abort();
    u->stop = &c.stop; u->bytes = &c.bytes; u->total = &c.total; u->files = &c.files; u->of = &c.of;
    Arr<wchar_t> outs;
    j->since = GetTickCount64();
    j->own = true;
    j->arc = Unpack(j->paths.data, dir, *u, outs);
    j->spent += GetTickCount64() - j->since;
    j->own = false;
    j->bad = u->bad;
    j->odd = u->odd;
    c.lost += u->links;
    c.gone += u->gone;
    free(j->locked);
    j->locked = _wcsdup(u->locked);
    free(u);
    size_t len = wcslen(j->paths.data);
    bool all = len > 2 && !wcscmp(j->paths.data + len - 2, L"\\*");
    if (j->arc == ArcError::None && !c.stop) for (const wchar_t* p = outs.data; *p; p += wcslen(p) + 1) {
        const wchar_t* leaf = wcsrchr(p, L'\\');
        wchar_t to[kMaxPath], own[kMaxPath];
        if (_snwprintf_s(to, _TRUNCATE, L"%.*s%s", (int)n, j->arg, leaf) < 0) { c.gone++; continue; }
        if (all && Exists(to) && UniqueName(to, false, own)) wcscpy_s(to, own);
        if (Exists(p)) AddCopy(c, p, to);       // or it was damaged
    }
    outs.Free();
    if (c.stop || j->arc == ArcError::Stopped) { c.stop = 1; j->arc = ArcError::None; return S_OK; }
    return j->arc == ArcError::None ? S_OK : j->arc == ArcError::Full ? HRESULT_FROM_WIN32(ERROR_DISK_FULL) : j->arc == ArcError::Write ? HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) : E_FAIL;
}

// Copies and moves, except for what only Windows can do.
static HRESULT Transfer(OpJob* j) {
    Copier& c = j->copy;
    bool packed = j->temp || (!j->asked && (InArchive(j->paths.data)));
    if (packed && j->op == Op::Move) return HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT);
    c.move = j->op == Op::Move || packed;
    if (!j->asked) {
        DWORD a = GetFileAttributesW(j->arg);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        if (packed) if (HRESULT hr = FromArchive(j); FAILED(hr) || c.stop) return hr;
        size_t n = wcslen(j->arg);
        while (n && j->arg[n - 1] == '\\') n--;
        if (!packed) for (const wchar_t* p = j->paths.data; *p && !c.stop; p += wcslen(p) + 1) {
            const wchar_t* leaf = wcsrchr(p, L'\\');
            wchar_t to[kMaxPath];
            if (!leaf || !leaf[1] || _snwprintf_s(to, _TRUNCATE, L"%.*s%s", (int)n, j->arg, leaf) < 0) { c.gone++; continue; }
            // Copying into the folder something is already in makes a duplicate, as in Explorer.
            if (j->op == Op::Copy && !_wcsicmp(p, to) && !UniqueName(p, true, to)) { c.gone++; continue; }
            AddCopy(c, p, to);
        }
    }
    RunOwn(j);
    return c.hr;
}

// The rest: Windows knows how to ask, retry and get more rights.
static HRESULT Leftovers(Copier& c, IFileOperation* op, int& queued) {
    HRESULT hr = S_OK;
    for (CopyTask& t : c.failed) {
        wchar_t* path[] = {t.from, t.to};
        for (wchar_t*& p : path) {       // the shell has no use for the prefix
            if (!wcsncmp(p, L"\\\\?\\UNC\\", 8)) { p += 6; p[0] = '\\'; }
            else if (!wcsncmp(p, L"\\\\?\\", 4)) p += 4;
        }
        if (!c.move && t.kind == CopyTask::Folder) c.lost += CountLinks(t.from);
        wchar_t* leaf = wcsrchr(path[1], L'\\');
        wchar_t dir[kMaxPath];
        if (!leaf || _snwprintf_s(dir, _TRUNCATE, L"%.*s\\", (int)(leaf - path[1]), path[1]) < 0) { c.gone++; continue; }
        IShellItem *it = nullptr, *dest = nullptr;
        HRESULT r = SHCreateItemFromParsingName(path[0], nullptr, IID_PPV_ARGS(&it));
        if (SUCCEEDED(r)) r = SHCreateItemFromParsingName(dir, nullptr, IID_PPV_ARGS(&dest));
        if (SUCCEEDED(r)) r = c.move ? op->MoveItem(it, dest, leaf + 1, nullptr) : op->CopyItem(it, dest, leaf + 1, nullptr);
        if (SUCCEEDED(r)) queued++; else hr = r;
        if (it) it->Release();
        if (dest) dest->Release();
    }
    return hr;
}

// Out of the Recycle Bin: back to where things were, or gone for good.
static HRESULT FromBin(OpJob* j) {
    Copier& c = j->copy;
    c.move = true;
    wchar_t record[kMaxPath];
    if (j->op == Op::Erase) {
        j->since = GetTickCount64();
        c.of = j->count;
        j->own = true;
    }
    if (!j->asked) for (const wchar_t* p = j->paths.data; *p && !c.stop;) {
        const wchar_t* to = p + wcslen(p) + 1;
        if (!BinRecord(p, record)) c.gone++;            // nothing but the contents of the bin is ever touched
        else if (j->op == Op::Restore) {
            wchar_t up[kMaxPath];
            wcscpy_s(up, to);
            if (wchar_t* slash = wcsrchr(up, L'\\')) *slash = 0;
            if (!Exists(up)) SHCreateDirectoryExW(nullptr, up, nullptr);
            AddCopy(c, p, to);
        } else {
            wchar_t deep[kMaxPath + 8];
            swprintf_s(deep, L"\\\\?\\%s", p);
            if (!Exists(p)) c.gone++;
            else if (!EraseTree(deep)) c.kept++;
            InterlockedIncrement64(&c.files);
        }
        p = to + wcslen(to) + 1;
    }
    if (j->op == Op::Erase) j->own = false;
    else RunOwn(j);
    return c.hr;
}
// What came out of somewhere it can't go back to: undoing that puts it into the Recycle Bin.
static void Recycled(UndoSet& set) {
    int keep = 0;
    for (UndoStep& s : set.steps) {
        if (s.kind == UndoStep::Move) { s.kind = UndoStep::Recycle; free(s.to); s.to = nullptr; }
        if (s.kind == UndoStep::MakeFolder) FreeStep(s); else set.steps[keep++] = s;
    }
    set.steps.n = keep;
}
// A record goes once what it describes has gone.
static void TidyBin(OpJob* j) {
    wchar_t record[kMaxPath];
    for (const wchar_t* p = j->paths.data; *p;) {
        if (BinRecord(p, record) && !Exists(p)) DeleteFileW(record);
        p += wcslen(p) + 1;
        p += wcslen(p) + 1;
    }
    Recycled(*j->set);      // not back under their old names there
}

// Makes two folders alike. What gets replaced was agreed to beforehand; a name that has turned up since is asked about.
static HRESULT SyncOwn(OpJob* j) {
    Copier& c = j->copy;
    if (j->asked) { RunOwn(j); return c.hr; }
    for (const wchar_t* pass : {L"r", L"c"}) {
        for (const wchar_t* p = j->paths.data; *p && !c.stop;) {
            const wchar_t *from = p + wcslen(p) + 1, *to = from + wcslen(from) + 1;
            if (*p == *pass) AddCopy(c, from, to);
            p = to + wcslen(to) + 1;
        }
        RunOwn(j);
        if (*pass == 'r' && c.clash.n && !c.stop && !c.hr) {
            j->asked = true;
            j->how = Clash::Replace;
            RunOwn(j);
            j->asked = false;
        }
        if (FAILED(c.hr)) break;
    }
    return c.hr;
}
static HRESULT SyncDelete(OpJob* j, Recorder& rec, bool& aborted) {
    IFileOperation* op = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    hr = op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOFX_ADDUNDORECORD);
    if (SUCCEEDED(hr)) hr = op->SetOwnerWindow(j->owner);
    int queued = 0;
    for (const wchar_t* p = j->paths.data; SUCCEEDED(hr) && *p;) {
        const wchar_t *from = p + wcslen(p) + 1, *to = from + wcslen(from) + 1;
        if (*p == 'd') {
            IShellItem* it = nullptr;
            if (FAILED(SHCreateItemFromParsingName(from, nullptr, IID_PPV_ARGS(&it)))) j->copy.gone++;
            else { hr = op->DeleteItem(it, nullptr); it->Release(); queued++; }
        }
        p = to + wcslen(to) + 1;
    }
    if (SUCCEEDED(hr) && queued) hr = Finish(op, rec, aborted);
    op->Release();
    return hr;
}

static HRESULT PackJob(OpJob* j, bool& aborted) {
    Copier& c = j->copy;
    Packing p{&c.stop, &c.scanning, &c.bytes, &c.total, &c.files, &c.of};
    j->since = GetTickCount64();
    j->own = true;
    ArcError e = MakeZip(j->paths.data, j->arg, p);
    j->spent += GetTickCount64() - j->since;
    j->own = false;
    c.lost = p.links;
    c.gone = p.gone;
    j->unread = p.unread;
    if (e == ArcError::None) { AddStep(j->set, UndoStep::Recycle, j->arg, nullptr); return S_OK; }
    if (e == ArcError::Stopped) { aborted = true; return S_OK; }
    j->arc = e;
    return e == ArcError::Full ? HRESULT_FROM_WIN32(ERROR_DISK_FULL) : E_FAIL;
}

static HRESULT SavePng(HBITMAP picture, const wchar_t* path) {
    IWICImagingFactory* wic = nullptr;
    IWICBitmap* bits = nullptr;
    IWICStream* out = nullptr;
    IWICBitmapEncoder* png = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    UINT w = 0, h = 0;
    WICPixelFormatGUID form = GUID_WICPixelFormat24bppBGR;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr)) hr = wic->CreateBitmapFromHBITMAP(picture, nullptr, WICBitmapIgnoreAlpha, &bits);
    if (SUCCEEDED(hr)) hr = bits->GetSize(&w, &h);
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&out);
    if (SUCCEEDED(hr)) hr = out->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &png);
    if (SUCCEEDED(hr)) hr = png->Initialize(out, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = png->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&form);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bits, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = png->Commit();
    for (IUnknown* u : {(IUnknown*)frame, (IUnknown*)png, (IUnknown*)out, (IUnknown*)bits, (IUnknown*)wic}) if (u) u->Release();
    return hr;
}
static HRESULT PasteJob(OpJob* j) {
    wchar_t p[kMaxPath], other[kMaxPath];
    wcscpy_s(p, j->arg);
    HANDLE h;
    while ((h = CreateFileW(p, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS || !UniqueName(j->arg, false, other)) return HRESULT_FROM_WIN32(err);
        wcscpy_s(p, other);
    }
    HRESULT hr = S_OK;
    for (size_t at = 0; at < j->grabbed && SUCCEEDED(hr);) {
        DWORD did = 0;
        if (!WriteFile(h, j->grab + at, (DWORD)Min<size_t>(j->grabbed - at, 1 << 26), &did, nullptr) || !did) hr = HRESULT_FROM_WIN32(GetLastError());
        at += did;
    }
    CloseHandle(h);
    if (j->picture) hr = SavePng(j->picture, p);
    if (FAILED(hr)) DeleteFileW(p);
    else AddStep(j->set, UndoStep::Recycle, p, nullptr);
    return hr;
}

static HRESULT Perform(OpJob* j, Recorder& rec, bool& aborted) {
    if (j->op == Op::Pack) return PackJob(j, aborted);
    if (j->op == Op::Paste) return PasteJob(j);
    bool bin = j->op == Op::Restore || j->op == Op::Erase, own = bin || j->op == Op::Copy || j->op == Op::Move || j->op == Op::RenameAll || j->op == Op::Sync;
    if (j->op == Op::RenameAll) RenamePairs(j->copy, j->paths.data);
    HRESULT hr = bin ? FromBin(j) : j->op == Op::Sync ? SyncOwn(j) : j->op == Op::RenameAll ? S_OK : own ? Transfer(j) : S_OK;
    aborted = j->copy.stop && SUCCEEDED(hr);
    if (j->op == Op::Sync && SUCCEEDED(hr) && !aborted && !j->copy.clash.n && !s_closing) hr = SyncDelete(j, rec, aborted);
    if (FAILED(hr) || aborted || (own && (!j->copy.failed.n || s_closing))) return hr;
    IFileOperation* op = nullptr;
    hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (FAILED(hr)) return hr;
    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR | FOFX_ADDUNDORECORD;
    // Deleting recycles; Windows still asks before anything is destroyed for good.
    if (j->op == Op::Delete) flags = FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOFX_ADDUNDORECORD;
    hr = op->SetOperationFlags(flags);
    if (SUCCEEDED(hr)) hr = op->SetOwnerWindow(j->owner);
    int queued = 0;
    HRESULT left = own && SUCCEEDED(hr) ? Leftovers(j->copy, op, queued) : S_OK;
    if (!own) for (const wchar_t* p = j->paths.data; SUCCEEDED(hr) && *p; p += wcslen(p) + 1) {
        queued++;
        IShellItem* it = nullptr;
        hr = SHCreateItemFromParsingName(p, nullptr, IID_PPV_ARGS(&it));
        if (FAILED(hr)) break;
        hr = j->op == Op::Delete ? op->DeleteItem(it, nullptr) : op->RenameItem(it, j->arg, nullptr);
        it->Release();
    }
    if (SUCCEEDED(hr) && queued) hr = Finish(op, rec, aborted);
    op->Release();
    return FAILED(hr) ? hr : left;
}

static bool StillThere(const UndoStep& s) {
    if (!s.id) return Exists(s.from);
    IShellItem* it = nullptr;
    wchar_t p[kMaxPath];
    bool there = SUCCEEDED(SHCreateItemFromIDList(s.id, IID_PPV_ARGS(&it))) && PathOf(it, p) && Exists(p);
    if (it) it->Release();
    return there;
}

static bool MakeParent(const wchar_t* p) {
    wchar_t up[kMaxPath];
    wcscpy_s(up, p);
    if (wchar_t* slash = wcsrchr(up, L'\\')) *slash = 0;
    return Exists(up) || SHCreateDirectoryExW(nullptr, up, nullptr) == ERROR_SUCCESS;
}
// Carries out j->undo. What could not be done yet stays in it; things that no longer exist are dropped and counted.
static HRESULT Reverse(OpJob* j, Recorder& rec, bool& aborted, int& missing) {
    Arr<UndoStep>& steps = j->undo->steps;
    IFileOperation* op = nullptr;
    HRESULT hr = S_OK;
    bool recycle = false;
    int queued = 0;
    // What Windows has to do is collected, and done as soon as something else follows that depends on it.
    BinRun run{};
    bool binned = false;
    int judged = steps.n;       // steps from here on are over
    auto flush = [&](int first) {
        if (SUCCEEDED(hr) && queued) {
            hr = op->SetOperationFlags(recycle ? FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING : FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR);
            if (SUCCEEDED(hr)) hr = op->SetOwnerWindow(j->owner);
            if (SUCCEEDED(hr)) hr = Finish(op, rec, aborted);
            // Now, since what comes next may put something else in the same place.
            int keep = first, left = 0;
            for (int i = first; i < steps.n; i++) {
                UndoStep& s = steps[i];
                bool same = s.from && s.to && !_wcsicmp(s.from, s.to);      // only the case changed
                if (i >= judged || (same ? FAILED(hr) || aborted : StillThere(s))) { left += i < judged; steps[keep++] = s; }
                else {
                    wchar_t record[kMaxPath];
                    if (s.kind == UndoStep::Restore && !s.id && BinRecord(s.from, record)) DeleteFileW(record);
                    FreeStep(s);
                }
            }
            steps.n = keep;
            judged = first;
            aborted |= left && first;       // the rest may depend on it
        }
        queued = 0;
        if (op) op->Release();
        op = nullptr;
    };
    auto own = [&] { if (j->copy.work.n || j->copy.folders.n) { RunOwn(j); if (FAILED(j->copy.hr)) hr = j->copy.hr; } };
    // Last in, first out: something may have been put inside something moved earlier.
    for (int i = steps.n; i-- && SUCCEEDED(hr);) {
        UndoStep& s = steps[i];
        IShellItem *it = nullptr, *dir = nullptr;
        if (s.kind != UndoStep::Move) own();
        if (queued && (s.kind == UndoStep::Recycle) != recycle) flush(i + 1);
        if (FAILED(hr) || aborted) break;
        if (!op) hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
        if (FAILED(hr)) break;
        if (s.kind == UndoStep::RemoveFolder || s.kind == UndoStep::MakeFolder) {
            bool make = s.kind == UndoStep::MakeFolder;
            if (!make && !Exists(s.from)) missing++;
            else if (make ? CreateDirectoryW(s.from, nullptr) : RemoveDirectoryW(s.from)) AddStep(rec.set, make ? UndoStep::RemoveFolder : UndoStep::MakeFolder, s.from, nullptr);
            else { hr = HRESULT_FROM_WIN32(GetLastError()); break; }
            FreeStep(s);
            steps.Remove(i);
            judged--;
            continue;
        }
        // Moves are done here, unless only the case changes or Windows has to ask.
        bool quick = false;
        wchar_t bin[kMaxPath];
        if (s.kind == UndoStep::Recycle && BinFile(s.from, bin, run)) { AddStep(rec.set, UndoStep::Restore, bin, s.from); quick = binned = true; }
        if (s.kind == UndoStep::Restore && s.from && BinRecord(s.from, bin) && !Exists(s.to) && (MoveFileExW(s.from, s.to, 0) || (GetLastError() == ERROR_PATH_NOT_FOUND && MakeParent(s.to) && MoveFileExW(s.from, s.to, 0)))) {
            DeleteFileW(bin);
            AddStep(rec.set, UndoStep::Recycle, s.to, nullptr);
            quick = binned = true;
        }
        if (s.kind == UndoStep::Move && !Exists(s.to) && Exists(s.from)) {
            if (MoveFileExW(s.from, s.to, 0)) { AddStep(rec.set, UndoStep::Move, s.to, s.from); quick = true; }
            else if (GetLastError() == ERROR_NOT_SAME_DEVICE || GetLastError() == ERROR_PATH_NOT_FOUND) {
                MakeParent(s.to);
                j->copy.move = true;
                AddCopy(j->copy, s.from, s.to);
                quick = true;
            }
        }
        if (quick || !StillThere(s) || FAILED(s.id ? SHCreateItemFromIDList(s.id, IID_PPV_ARGS(&it)) : SHCreateItemFromParsingName(s.from, nullptr, IID_PPV_ARGS(&it)))) {
            if (!quick) missing++;
            FreeStep(s);
            steps.Remove(i);
            judged--;
            continue;
        }
        recycle = s.kind == UndoStep::Recycle;
        if (recycle) hr = op->DeleteItem(it, nullptr);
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
        }
        queued++;
        if (dir) dir->Release();
        it->Release();
    }
    if (SUCCEEDED(hr) && !aborted) own();
    flush(0);
    if (binned) BinChanged();
    return hr;
}

static DWORD WINAPI OpThread(void* ctx) {
    OpJob* j = (OpJob*)ctx;
    Copier& c = j->copy;
    DoneMsg* m = (DoneMsg*)calloc(1, sizeof(DoneMsg));
    if (!m) abort();
    m->kind = MsgKind::Done;
    m->job = j;
    m->op = j->op;
    m->turn = j->turn;
    m->count = j->count;
    if (!j->set) j->set = NewUndo(j->op, j->count);
    c.set = j->set;
    c.recycle = ToBin;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    Recorder rec(j->set);
    m->hr = j->undo ? Reverse(j, rec, m->aborted, m->missing) : Perform(j, rec, m->aborted);
    rec.Done();
    CoUninitialize();
    for (CopyTask& t : c.failed) { free(t.from); free(t.to); }
    c.failed.Clear();
    if (!j->undo && SUCCEEDED(m->hr) && !m->aborted) m->clashes = c.clash.n;
    if (!m->clashes) {
        if (!j->undo && (j->op == Op::Restore || j->op == Op::Erase)) TidyBin(j);
        if (j->temp) { Recycled(*j->set); DropTemp(j); }
        // Links into a folder that was moved or renamed would lead nowhere now.
        if (j->op == Op::RenameAll) RelinkRenamed(c, *j->set);
        else if (!c.crossed) for (UndoStep& s : j->set->steps) if (s.kind == UndoStep::Move) AddRelink(c, s.to, s.from);
        j->asked = false;
        c.stop = 0;
        if (c.folders.n) RunOwn(j);
        m->back = j->set;
        j->set = nullptr;
        m->rest = j->undo;
        j->undo = nullptr;
        m->token = j->token;
        m->kept = c.kept;
        m->gone = c.gone;
        m->lost = c.lost;
        m->inside = c.inside;
        m->here = c.here;
        m->arc = (u8)j->arc;
        m->unread = j->unread;
        m->bad = j->bad;
        m->odd = j->odd;
        m->locked = j->locked;
        size_t len = j->paths.data ? wcslen(j->paths.data) : 0;
        m->unpacked = j->op == Op::Copy && len > 2 && !wcscmp(j->paths.data + len - 2, L"\\*");
    }
    PostMsg(m);
    InterlockedDecrement(&s_busy);
    return 0;
}

static OpJob* StartJob(OpJob* j) {
    InterlockedIncrement(&s_busy);
    if (HANDLE t = CreateThread(nullptr, 0, OpThread, j, 0, nullptr)) CloseHandle(t);
    return j;
}

OpJob* StartOp(HWND__* owner, Op op, Arr<wchar_t> paths, int count, const wchar_t* arg, void* token) {
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = op;
    j->paths = paths;
    j->token = token;
    j->count = count;
    if (arg) wcscpy_s(j->arg, arg);
    return StartJob(j);
}

OpJob* StartUndo(HWND__* owner, UndoSet* set, Turn turn) {
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = set->op;
    j->count = set->count;
    j->undo = set;
    j->turn = turn;
    return StartJob(j);
}

void AnswerClash(OpJob* j, Clash how) {
    j->asked = true;
    j->how = how;
    StartJob(j);
}
OpState GetOp(OpJob* j) {
    const Copier& c = j->copy;
    bool own = j->own;
    return {own, c.scanning > 0, !j->undo && !c.swapping, c.stop != 0, j->op, (u64)c.bytes, (u64)c.total, (int)c.files, (int)c.of, float(j->spent + (own ? GetTickCount64() - j->since : 0)) / 1000};
}
void StopOp(OpJob* j) { j->copy.stop = 1; WakeAllConditionVariable((CONDITION_VARIABLE*)&j->copy.more); }
void RetryOp(OpJob* j) {
    FreeCopy(j->copy);
    j->copy = {};
    j->arc = ArcError::None;
    j->unread = 0;
    j->spent = 0;
    StartJob(j);
}
void EndOp(OpJob* j) {
    FreeCopy(j->copy);
    j->paths.Free();
    free(j->locked);
    free(j->grab);
    if (j->picture) DeleteObject(j->picture);
    free(j);
}
void FinishOps() {
    s_closing = true;
    while (s_busy > 0) Sleep(10);
    for (wchar_t* t : s_temps) EraseTree(t);        // of those that were waiting for an answer
}

// ----------------------------------------------------------------- clipboard
static HGLOBAL DropList(const Arr<wchar_t>& paths) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + paths.n * sizeof(wchar_t));
    if (!h) return nullptr;
    DROPFILES* d = (DROPFILES*)GlobalLock(h);
    d->pFiles = sizeof(DROPFILES);
    d->fWide = TRUE;
    memcpy(d + 1, paths.data, paths.n * sizeof(wchar_t));
    GlobalUnlock(h);
    return h;
}
static UINT EffectFormat() { return RegisterClipboardFormatW(L"Preferred DropEffect"); }

void ClipboardPutFiles(HWND__* owner, const Arr<wchar_t>& paths, bool cut) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    if (HGLOBAL h = DropList(paths)) if (!SetClipboardData(CF_HDROP, h)) GlobalFree(h);
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
        *(DWORD*)GlobalLock(h) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(h);
        if (!SetClipboardData(EffectFormat(), h)) GlobalFree(h);
    }
    CloseClipboard();
}

static UINT PackedFormat() { return RegisterClipboardFormatW(L"Dirk Packed Files"); }

void ClipboardPutPacked(HWND__* owner, const Arr<wchar_t>& paths) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, paths.n * sizeof(wchar_t))) {
        memcpy(GlobalLock(h), paths.data, paths.n * sizeof(wchar_t));
        GlobalUnlock(h);
        if (!SetClipboardData(PackedFormat(), h)) GlobalFree(h);
        else SetClipboardData(CF_HDROP, nullptr);
    }
    CloseClipboard();
}
static bool PackedPaths(Arr<wchar_t>& paths, int& count) {     // the clipboard is open
    HANDLE h = GetClipboardData(PackedFormat());
    const wchar_t* p = h ? (const wchar_t*)GlobalLock(h) : nullptr;
    int n = p ? int(GlobalSize(h) / sizeof(wchar_t)) : 0;
    count = 0;
    for (int i = 0; i < n && p[i];) {       // whoever put it there: stay within it
        int b = i;
        while (i < n && p[i]) i++;
        if (i == n || i - b >= kMaxPath) break;
        i++;
        memcpy(paths.Grow(i - b), p + b, (i - b) * sizeof(wchar_t));
        count++;
    }
    if (count) paths.Push(0);
    if (p) GlobalUnlock(h);
    return count > 0;
}
void ClipboardRender(u32 format, bool (*fetch)(Arr<wchar_t>& paths)) {
    Arr<wchar_t> paths;
    int count;
    if (format == CF_HDROP && PackedPaths(paths, count) && fetch(paths))
        if (HGLOBAL h = DropList(paths)) if (!SetClipboardData(CF_HDROP, h)) GlobalFree(h);
    paths.Free();
}

void ClipboardClear(HWND__* owner) { if (OpenClipboard(owner)) { EmptyClipboard(); CloseClipboard(); } }

bool ClipboardGetFiles(HWND__* owner, Arr<wchar_t>& paths, int& count, bool& cut) {
    count = 0;
    cut = false;
    if (!OpenClipboard(owner)) return false;
    if (PackedPaths(paths, count)) { CloseClipboard(); return true; }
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

// How long the PNG file at p is, up to its end mark, or 0 if it is none.
static size_t PngSize(const u8* p, size_t n) {
    if (n < 8 || memcmp(p, "\x89PNG\r\n\x1a\n", 8)) return 0;
    for (size_t at = 8; n - at >= 12;) {
        size_t len = (size_t)p[at] << 24 | p[at + 1] << 16 | p[at + 2] << 8 | p[at + 3];
        if (len > n - at - 12) break;
        at += len + 12;
        if (!memcmp(p + at - len - 8, "IEND", 4)) return at;
    }
    return 0;
}
// Text comes first: spreadsheets and the like add a picture of it. Many programs offer a picture as a PNG file, which
// may be transparent; the others leave it to Windows to make a bitmap of whatever they have.
OpJob* StartPaste(HWND__* owner, const wchar_t* folder) {
    if (!OpenClipboard(owner)) return nullptr;
    u8* grab = nullptr;
    size_t size = 0;
    HBITMAP picture = nullptr;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) if (const wchar_t* s = (const wchar_t*)GlobalLock(h)) {
        size_t n = wcsnlen(s, GlobalSize(h) / sizeof(wchar_t));
        bool blank = true;
        for (size_t i = 0; i < n && blank; i++) blank = s[i] <= ' ';
        int k = blank || n > INT_MAX ? 0 : WideCharToMultiByte(CP_UTF8, 0, s, (int)n, nullptr, 0, nullptr, nullptr);
        if (k > 0 && (grab = (u8*)malloc(k)) != nullptr) size = WideCharToMultiByte(CP_UTF8, 0, s, (int)n, (char*)grab, k, nullptr, nullptr);
        GlobalUnlock(h);
    }
    bool text = grab;
    if (!text) if (HANDLE h = GetClipboardData(RegisterClipboardFormatW(L"PNG"))) if (const u8* p = (const u8*)GlobalLock(h)) {
        size_t n = PngSize(p, GlobalSize(h));
        if (n && (grab = (u8*)malloc(n)) != nullptr) { memcpy(grab, p, n); size = n; }
        GlobalUnlock(h);
    }
    if (!grab) if (HANDLE h = GetClipboardData(CF_BITMAP)) picture = (HBITMAP)CopyImage(h, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    CloseClipboard();
    if (!grab && !picture) return nullptr;
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = Op::Paste;
    j->count = 1;
    j->grab = grab;
    j->grabbed = size;
    j->picture = picture;
    SYSTEMTIME t;
    GetLocalTime(&t);
    size_t n = wcslen(folder);
    _snwprintf_s(j->arg, _TRUNCATE, L"%s%s%s %04d-%02d-%02d %02d.%02d.%02d%s", folder, n && folder[n - 1] == '\\' ? L"" : L"\\", text ? L"Text" : L"Picture",
                 t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, text ? L".txt" : L".png");
    return StartJob(j);
}

// ------------------------------------------------------- Windows' own menu
// Stands in for an extension that is to be left out. COM asks it before looking in the registry, so the extension's code
// is not even loaded. This only holds for our own process.
struct Refuse : IClassFactory {
    STDMETHODIMP QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == IID_IClassFactory) { *p = this; return S_OK; }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown*, REFIID, void** p) override { *p = nullptr; return E_ACCESSDENIED; }
    STDMETHODIMP LockServer(BOOL) override { return S_OK; }
};
struct Blocked {
    Arr<DWORD> cookies;
    void Add(const wchar_t* id) {
        static Refuse refuse;
        CLSID c;
        DWORD k;
        if (id[0] == '{' && SUCCEEDED(CLSIDFromString(id, &c)) && SUCCEEDED(CoRegisterClassObject(c, &refuse, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &k))) cookies.Push(k);
    }
    void Lift() { for (DWORD k : cookies) CoRevokeClassObject(k); cookies.Free(); }
};

static IContextMenu* MenuFor(HWND owner, const wchar_t* folder, const wchar_t* paths) {
    IContextMenu* cm = nullptr;
    if (paths[0]) {
        Arr<_ITEMIDLIST*> ids;
        IShellItemArray* items = nullptr;
        PathsToIds(paths, ids);
        if (ids.n && SUCCEEDED(SHCreateShellItemArrayFromIDLists(ids.n, (PCIDLIST_ABSOLUTE*)ids.data, &items))) {
            items->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&cm));
            items->Release();
        }
        for (auto id : ids) ILFree(id);
        ids.Free();
        return cm;
    }
    IShellItem* it = nullptr;
    IShellFolder* sf = nullptr;
    if (FAILED(SHCreateItemFromParsingName(folder, nullptr, IID_PPV_ARGS(&it)))) return nullptr;
    if (SUCCEEDED(it->BindToHandler(nullptr, BHID_SFObject, IID_PPV_ARGS(&sf)))) { sf->CreateViewObject(owner, IID_PPV_ARGS(&cm)); sf->Release(); }
    it->Release();
    return cm;
}

constexpr UINT kFirst = 1, kLast = 0x7000;
static volatile bool s_warm;        // the first menu in a process lacks what store apps add, because Windows is still finding it
constexpr ULONGLONG kFinding = 800; // ms it takes, with some room

static HMENU Fill(IContextMenu* cm, bool folder) {
    UINT flags = CMF_EXPLORE | (folder ? CMF_NODEFAULT : CMF_CANRENAME);
    if (!s_warm) {
        ULONGLONG t = GetTickCount64();
        HMENU m = CreatePopupMenu();
        cm->QueryContextMenu(m, 0, kFirst, kLast, flags);
        DestroyMenu(m);
        while (!s_warm && GetTickCount64() - t < kFinding) Sleep(10);
        s_warm = true;
    }
    HMENU m = CreatePopupMenu();
    cm->QueryContextMenu(m, 0, kFirst, kLast, flags);
    return m;
}

struct MenuEntry { UINT id; bool line; wchar_t text[80], verb[96]; };
static MenuEntry EntryAt(IContextMenu* cm, HMENU m, int i) {
    MenuEntry e{};
    MENUITEMINFOW mi{sizeof mi};
    mi.fMask = MIIM_ID | MIIM_STRING | MIIM_FTYPE;
    mi.dwTypeData = e.text;
    mi.cch = ARRAYSIZE(e.text);
    GetMenuItemInfoW(m, i, TRUE, &mi);
    e.id = mi.wID;
    e.line = mi.fType & MFT_SEPARATOR;
    if (!e.line && e.id >= kFirst && e.id < kLast && FAILED(cm->GetCommandString(e.id - kFirst, GCS_VERBW, nullptr, (LPSTR)e.verb, ARRAYSIZE(e.verb)))) e.verb[0] = 0;
    return e;
}

static void Prune(IContextMenu* cm, HMENU m, const IdList& skip) {
    for (int i = GetMenuItemCount(m); i--;) {
        MenuEntry e = EntryAt(cm, m, i);
        if (e.verb[0]) for (int k = 0; k < skip.n; k++) if (skip[k][0] == '=' && !_wcsicmp(skip[k] + 1, e.verb)) { DeleteMenu(m, i, MF_BYPOSITION); break; }
    }
    // Leaving entries out can put lines next to each other or at an end.
    bool line = true;
    for (int i = 0; i < GetMenuItemCount(m); i++) {
        bool now = EntryAt(cm, m, i).line;
        if (now && line) DeleteMenu(m, i--, MF_BYPOSITION);
        line = now;
    }
    int n = GetMenuItemCount(m);
    if (n && EntryAt(cm, m, n - 1).line) DeleteMenu(m, n - 1, MF_BYPOSITION);
}

// Submenus such as Send to and New are only filled while the menu is open, through messages to its owner.
static IContextMenu2* s_cm2;
static IContextMenu3* s_cm3;
static WNDPROC s_proc;
static LRESULT CALLBACK MenuProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM || msg == WM_MENUCHAR) {
        LRESULT r = 0;
        if (s_cm3 && SUCCEEDED(s_cm3->HandleMenuMsg2(msg, wp, lp, &r))) return msg == WM_MENUCHAR ? r : msg == WM_INITMENUPOPUP ? 0 : TRUE;
        if (!s_cm3 && s_cm2 && msg != WM_MENUCHAR && SUCCEEDED(s_cm2->HandleMenuMsg(msg, wp, lp))) return msg == WM_INITMENUPOPUP ? 0 : TRUE;
    }
    return CallWindowProcW(s_proc, h, msg, wp, lp);
}

// Classic menus are white unless asked. These entry points have no names, but have been there since Windows 10 1903.
static void DarkMenus(bool dark) {
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return;
    auto mode = (int(WINAPI*)(int))GetProcAddress(ux, MAKEINTRESOURCEA(135));
    auto flush = (void(WINAPI*)())GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (mode && flush) { mode(dark ? 2 : 3); flush(); }
}

MenuDo ShowShellMenu(HWND__* owner, const wchar_t* folder, const wchar_t* paths, int x, int y, bool dark, const IdList& skip) {
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    Blocked block;
    for (int i = 0; i < skip.n; i++) block.Add(skip[i]);
    MenuDo out = MenuDo::Nothing;
    if (IContextMenu* cm = MenuFor(owner, folder, paths)) {
        HMENU m = Fill(cm, !paths[0]);
        Prune(cm, m, skip);
        cm->QueryInterface(IID_PPV_ARGS(&s_cm3));
        cm->QueryInterface(IID_PPV_ARGS(&s_cm2));
        DarkMenus(dark);
        s_proc = (WNDPROC)SetWindowLongPtrW(owner, GWLP_WNDPROC, (LONG_PTR)MenuProc);
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        UINT id = (UINT)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, owner, nullptr);
        if (id >= kFirst && id < kLast) {
            wchar_t verb[96] = L"";
            if (FAILED(cm->GetCommandString(id - kFirst, GCS_VERBW, nullptr, (LPSTR)verb, ARRAYSIZE(verb)))) verb[0] = 0;
            // Ours can be undone, and stay in this window.
            static const struct { const wchar_t* verb; MenuDo what; } ours[] = {{L"rename", MenuDo::Rename}, {L"delete", MenuDo::Delete},
                {L"copy", MenuDo::Copy}, {L"cut", MenuDo::Cut}, {L"open", MenuDo::Open}};
            DWORD attr = GetFileAttributesW(paths);
            bool one_folder = paths[0] && !paths[wcslen(paths) + 1] && attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_DIRECTORY;
            if (paths[0]) for (auto& o : ours) if (!_wcsicmp(verb, o.verb) && (o.what != MenuDo::Open || one_folder)) out = o.what;
            if (out == MenuDo::Nothing) {
                CMINVOKECOMMANDINFOEX ci{sizeof ci};
                ci.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                if (GetKeyState(VK_CONTROL) < 0) ci.fMask |= CMIC_MASK_CONTROL_DOWN;
                if (GetKeyState(VK_SHIFT) < 0) ci.fMask |= CMIC_MASK_SHIFT_DOWN;
                ci.hwnd = owner;
                ci.lpVerb = MAKEINTRESOURCEA(id - kFirst);
                ci.lpVerbW = MAKEINTRESOURCEW(id - kFirst);
                ci.lpDirectoryW = folder;
                ci.nShow = SW_SHOWNORMAL;
                ci.ptInvoke = {x, y};
                cm->InvokeCommand((CMINVOKECOMMANDINFO*)&ci);
            }
        }
        SetWindowLongPtrW(owner, GWLP_WNDPROC, (LONG_PTR)s_proc);
        if (s_cm3) s_cm3->Release();
        if (s_cm2) s_cm2->Release();
        s_cm3 = nullptr;
        s_cm2 = nullptr;
        DestroyMenu(m);
        cm->Release();
    }
    block.Lift();
    return out;
}

void WarmShellMenu(const wchar_t* folder, const IdList& skip) {
    static bool started;
    if (started || s_warm) return;
    started = true;
    struct Warm { wchar_t folder[kMaxPath]; Arr<wchar_t*> skip; };
    Warm* w = (Warm*)calloc(1, sizeof(Warm));
    if (!w) return;
    wcscpy_s(w->folder, folder);
    for (int i = 0; i < skip.n; i++) w->skip.Push(_wcsdup(skip[i]));
    HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        Warm* w = (Warm*)p;
        OleInitialize(nullptr);
        Blocked block;
        for (wchar_t* s : w->skip) block.Add(s);
        wchar_t item[kMaxPath + 1] = {};        // a folder, seen from outside, brings in most of them
        wcscpy_s(item, kMaxPath, w->folder);
        if (IContextMenu* cm = MenuFor(nullptr, w->folder, item)) {
            ULONGLONG t = GetTickCount64();
            HMENU m = CreatePopupMenu();
            cm->QueryContextMenu(m, 0, kFirst, kLast, CMF_EXPLORE);
            if (GetTickCount64() - t < kFinding) Sleep(DWORD(kFinding - (GetTickCount64() - t)));
            s_warm = true;
            // Extensions stay loaded while this thread lives, and some finish their own start in the background.
            Sleep(60000);
            DestroyMenu(m);
            cm->Release();
        }
        block.Lift();
        for (wchar_t* s : w->skip) free(s);
        w->skip.Free();
        free(w);
        OleUninitialize();
        return 0;
    }, w, 0, nullptr);
    if (t) CloseHandle(t);
}

static bool RegText(const wchar_t* key, const wchar_t* value, wchar_t* out, DWORD chars) {
    DWORD size = chars * sizeof(wchar_t);
    out[0] = 0;
    return !RegGetValueW(HKEY_CLASSES_ROOT, key, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, out, &size) && out[0];
}

// Scripts often open in an editor instead; then there is no handler.
static bool RunsFiles(const wchar_t* ext) {
    wchar_t id[64];
    DWORD n = ARRAYSIZE(id);
    return SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_SHELLEXTENSION, ext, L"DropHandler", id, &n));
}
// Whether files can be dropped on this one: a program, a script that Windows runs, or a shortcut to one of them.
bool TakesFiles(const wchar_t* path) {
    static wchar_t last[kMaxPath];      // asked again for every movement of the pointer
    static bool takes;
    if (!wcscmp(path, last)) return takes;
    wcsncpy_s(last, path, _TRUNCATE);
    takes = false;
    const wchar_t* ext = PathFindExtensionW(path);
    bool known = false;
    for (const wchar_t* x : {L".exe", L".com", L".bat", L".cmd", L".lnk", L".vbs", L".vbe", L".js", L".jse", L".wsf", L".py", L".pyw"}) known |= !_wcsicmp(ext, x);
    if (!known) return false;
    if (!_wcsicmp(ext, L".lnk")) {      // one to a folder is no program
        IShellLinkW* l = nullptr;
        IPersistFile* f = nullptr;
        wchar_t to[MAX_PATH] = L"";
        WIN32_FIND_DATAW d{};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&l))) && SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->Load(path, STGM_READ))) l->GetPath(to, MAX_PATH, &d, 0);
        if (f) f->Release();
        if (l) l->Release();
        return takes = to[0] && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && _wcsicmp(PathFindExtensionW(to), L".lnk") && RunsFiles(PathFindExtensionW(to));
    }
    return takes = RunsFiles(ext);
}

// What a program file says about itself.
static bool FileText(const wchar_t* file, const wchar_t* what, wchar_t* out, size_t chars) {
    DWORD none, size = GetFileVersionInfoSizeW(file, &none);
    void* v = size ? malloc(size) : nullptr;
    bool ok = false;
    struct { WORD lang, page; } *t = nullptr;
    UINT n = 0;
    if (v && GetFileVersionInfoW(file, 0, size, v) && VerQueryValueW(v, L"\\VarFileInfo\\Translation", (void**)&t, &n) && n >= 4) {
        wchar_t q[80], *s = nullptr;
        swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\%s", t->lang, t->page, what);
        if (VerQueryValueW(v, q, (void**)&s, &n) && n > 1) { wcsncpy_s(out, chars, s, _TRUNCATE); ok = true; }
    }
    free(v);
    return ok;
}

static bool Listed(const Arr<MenuExt>& a, const wchar_t* id) { for (int i = 0; i < a.n; i++) if (!_wcsicmp(a[i].id, id)) return true; return false; }

static void AddHandlers(const wchar_t* cls, Arr<MenuExt>& out) {
    wchar_t path[300], sub[128], key[400], dll[MAX_PATH], full[MAX_PATH], sys[MAX_PATH];
    HKEY k;
    swprintf_s(path, L"%s\\shellex\\ContextMenuHandlers", cls);
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, path, 0, KEY_READ, &k)) return;
    UINT sn = GetSystemDirectoryW(sys, MAX_PATH);
    for (DWORD i = 0, n = ARRAYSIZE(sub); !RegEnumKeyExW(k, i, sub, &n, nullptr, nullptr, nullptr, nullptr); i++, n = ARRAYSIZE(sub)) {
        MenuExt x{};
        CLSID c;
        swprintf_s(key, L"%s\\%s", path, sub);
        if (!(RegText(key, nullptr, x.id, ARRAYSIZE(x.id)) && x.id[0] == '{')) wcsncpy_s(x.id, sub, _TRUNCATE);
        if (x.id[0] != '{' || FAILED(CLSIDFromString(x.id, &c)) || Listed(out, x.id)) continue;
        swprintf_s(key, L"CLSID\\%s\\InprocServer32", x.id);
        if (!RegText(key, nullptr, dll, ARRAYSIZE(dll))) continue;
        if (!SearchPathW(nullptr, dll, nullptr, MAX_PATH, full, nullptr)) wcscpy_s(full, dll);
        x.windows = !_wcsnicmp(full, sys, sn);
        const wchar_t* file = wcsrchr(full, '\\');
        if (x.windows && file && !_wcsicmp(file, L"\\shell32.dll")) continue;     // built in: Windows does not ask COM for these, so they are left out entry by entry
        swprintf_s(key, L"CLSID\\%s", x.id);
        if (!RegText(key, nullptr, x.name, ARRAYSIZE(x.name)) && !(!x.windows && FileText(full, L"FileDescription", x.name, ARRAYSIZE(x.name))))
            wcsncpy_s(x.name, sub[0] == '{' ? wcsrchr(full, '\\') ? wcsrchr(full, '\\') + 1 : full : sub, _TRUNCATE);
        if (x.windows) wcscpy_s(x.from, L"Windows");
        else if (!FileText(full, L"ProductName", x.from, ARRAYSIZE(x.from))) wcscpy_s(x.from, L"Extension");
        out.Push(x);
    }
    RegCloseKey(k);
}

static void AddEntries(const wchar_t* folder, const wchar_t* path, Arr<MenuExt>& out) {
    wchar_t list[kMaxPath + 1] = {};
    wcscpy_s(list, kMaxPath, path);
    IContextMenu* cm = MenuFor(nullptr, folder, list);
    if (!cm) return;
    HMENU m = Fill(cm, !path[0]);
    static const wchar_t* keep[] = {L"open", L"cut", L"copy", L"paste", L"link", L"delete", L"rename", L"properties", L"New"};
    for (int i = 0; i < GetMenuItemCount(m); i++) {
        MenuEntry e = EntryAt(cm, m, i);
        MenuExt x{};
        bool basic = e.line || !e.verb[0] || !e.text[0];
        for (const wchar_t* k : keep) basic |= !_wcsicmp(e.verb, k);
        swprintf_s(x.id, L"=%.90s", e.verb);
        if (basic || Listed(out, x.id)) continue;
        int n = 0;
        for (const wchar_t* c = e.text; *c && *c != '\t'; c++) if (*c != '&' || c[1] == '&') x.name[n++] = *c;
        wcscpy_s(x.from, L"Menu entry");
        out.Push(x);
    }
    DestroyMenu(m);
    cm->Release();
}

void ListMenuExts(const wchar_t* folder, const wchar_t* item, Arr<MenuExt>& out) {
    out.Clear();
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    for (const wchar_t* c : {L"*", L"AllFilesystemObjects", L"Directory", L"Folder", L"Directory\\Background", L"Drive"}) AddHandlers(c, out);
    wchar_t type[128];
    const wchar_t* ext = wcsrchr(item, '.');
    if (ext && !wcschr(ext, '\\') && RegText(ext, nullptr, type, ARRAYSIZE(type))) AddHandlers(type, out);
    // With every extension held back, what is left are entries that come without one.
    Blocked block;
    for (MenuExt& x : out) block.Add(x.id);
    if (item[0]) AddEntries(folder, item, out);
    AddEntries(folder, folder, out);
    AddEntries(folder, L"", out);
    block.Lift();
    Sort(out.data, out.n, [](const MenuExt& a, const MenuExt& b) { return a.windows != b.windows ? b.windows : _wcsicmp(a.name, b.name) < 0; });
}

// ------------------------------------------------- opening folders with Dirk
// Folders and drives get a verb of ours, and it becomes the one for a double click. Win+E has a class of its own, whose
// command can be replaced. All of it is per user, and what was there before is kept next to it.
static const wchar_t* const kFolderKeys[] = {L"Software\\Classes\\Directory\\shell", L"Software\\Classes\\Drive\\shell"};
static const wchar_t* const kWinE = L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell\\opennewwindow";
static const wchar_t* const kBefore = L"DirkBefore";
constexpr REGSAM kView = KEY_WOW64_64KEY;       // also for the 32-bit version: Explorer reads these

static bool UserText(const wchar_t* key, const wchar_t* value, wchar_t* out, DWORD chars) {
    HKEY k;
    out[0] = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_QUERY_VALUE | kView, &k)) return false;
    DWORD size = chars * sizeof(wchar_t);
    bool ok = !RegGetValueW(k, nullptr, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, out, &size);
    RegCloseKey(k);
    if (!ok) out[0] = 0;
    return ok;
}
static bool SetUserText(const wchar_t* key, const wchar_t* value, const wchar_t* text) {     // null: takes it away
    HKEY k;
    if (!text) {
        LSTATUS s = RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_SET_VALUE | kView, &k);
        if (s) return s == ERROR_FILE_NOT_FOUND;
        s = RegDeleteValueW(k, value);
        RegCloseKey(k);
        return !s || s == ERROR_FILE_NOT_FOUND;
    }
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE | kView, nullptr, &k, nullptr)) return false;
    bool ok = !RegSetValueExW(k, value, 0, REG_SZ, (const BYTE*)text, (DWORD)((wcslen(text) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return ok;
}
static void DropUserKey(const wchar_t* key) {      // only if nothing is in it
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_READ | kView, &k)) return;
    DWORD keys = 1, values = 1;
    LSTATUS s = RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(k);
    if (!s && !keys && !values) RegDeleteKeyExW(HKEY_CURRENT_USER, key, kView, 0);
}
// The program in the command that opens a folder; false if folders don't go to Dirk.
static bool StandardExe(wchar_t (&exe)[kMaxPath]) {
    wchar_t v[64], cmd[kMaxPath + 32], key[128];
    if (!UserText(kFolderKeys[0], nullptr, v, ARRAYSIZE(v)) || _wcsicmp(v, L"dirk")) return false;
    swprintf_s(key, L"%s\\dirk\\command", kFolderKeys[0]);
    if (!UserText(key, nullptr, cmd, ARRAYSIZE(cmd)) || cmd[0] != '"') { exe[0] = 0; return true; }
    wcsncpy_s(exe, cmd + 1, _TRUNCATE);
    if (wchar_t* q = wcschr(exe, '"')) *q = 0;
    return true;
}
Standard IsStandard() {
    wchar_t exe[kMaxPath], own[kMaxPath];
    if (!StandardExe(exe)) return Standard::No;
    GetModuleFileNameW(nullptr, own, kMaxPath);
    return _wcsicmp(exe, own) ? Standard::Other : Standard::Yes;
}
bool SetStandard(bool on) {
    wchar_t own[kMaxPath], cmd[kMaxPath + 32], key[192], v[kMaxPath + 32];
    DWORD n = GetModuleFileNameW(nullptr, own, kMaxPath);
    if (!n || n >= kMaxPath) return false;
    bool ok = true;
    for (const wchar_t* at : kFolderKeys) {
        swprintf_s(key, L"%s\\dirk", at);
        bool had = UserText(at, nullptr, v, ARRAYSIZE(v)), ours = had && !_wcsicmp(v, L"dirk");
        if (on) {
            wchar_t sub[192];
            if (!ours) ok &= SetUserText(key, kBefore, had ? v : nullptr);
            ok &= SetUserText(key, nullptr, L"Open with Dirk");
            swprintf_s(cmd, L"\"%s\"", own);
            ok &= SetUserText(key, L"Icon", cmd);
            swprintf_s(cmd, L"\"%s\" --open \"%%1\"", own);
            swprintf_s(sub, L"%s\\command", key);
            ok = ok && SetUserText(sub, nullptr, cmd) && SetUserText(at, nullptr, L"dirk");     // last, when all it needs is there
        } else {
            if (ours) ok &= SetUserText(at, nullptr, UserText(key, kBefore, v, ARRAYSIZE(v)) ? v : nullptr);
            HKEY k;
            if (ok && !RegOpenKeyExW(HKEY_CURRENT_USER, at, 0, KEY_ALL_ACCESS | kView, &k)) {
                LSTATUS s = RegDeleteTreeW(k, L"dirk");
                ok &= !s || s == ERROR_FILE_NOT_FOUND;
                RegCloseKey(k);
            }
            DropUserKey(at);
        }
    }
    swprintf_s(key, L"%s\\command", kWinE);
    bool had = UserText(key, nullptr, v, ARRAYSIZE(v)), ours = had && wcsstr(v, L"\" --open");
    if (on) {
        if (had && !ours) ok &= SetUserText(key, kBefore, v);
        swprintf_s(cmd, L"\"%s\" --open", own);
        ok = ok && SetUserText(key, L"DelegateExecute", L"") && SetUserText(key, nullptr, cmd);
    } else if (ours) {
        if (UserText(key, kBefore, v, ARRAYSIZE(v))) ok = SetUserText(key, nullptr, v) && SetUserText(key, kBefore, nullptr) && ok;
        else {
            ok = SetUserText(key, nullptr, nullptr) && SetUserText(key, L"DelegateExecute", nullptr) && ok;
            // The keys that were made for it, from the inside out.
            for (int i = 0; i < 4; i++) { DropUserKey(key); if (wchar_t* s = wcsrchr(key, L'\\')) *s = 0; }
        }
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}
void RepairStandard() {
    wchar_t exe[kMaxPath];
    if (StandardExe(exe) && GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES && (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)) SetStandard(true);
}
