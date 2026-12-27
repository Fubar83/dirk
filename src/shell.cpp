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

// Windows' picture for a kind of thing. Nothing is asked about the thing itself, which may be on a server that doesn't answer.
static HBITMAP StockIcon(wchar_t kind, int px) {
    SHSTOCKICONID id = kind == 'p' ? SIID_DESKTOPPC : kind == 's' ? SIID_SERVERSHARE : kind == 'd' ? SIID_DRIVENET : kind == 'x' ? SIID_DRIVENETDISABLED : SIID_MYNETWORK;
    SHSTOCKICONINFO s{sizeof s};
    HICON h = nullptr;
    ICONINFO i{};
    if (FAILED(SHGetStockIconInfo(id, SHGSI_ICONLOCATION, &s)) || PrivateExtractIconsW(s.szPath, s.iIcon, px, px, &h, nullptr, 1, 0) != 1 || !h) return nullptr;
    if (GetIconInfo(h, &i) && i.hbmMask) DeleteObject(i.hbmMask);
    DestroyIcon(h);
    return i.hbmColor;
}

// Whether a folder was given an icon of its own that is no longer there, as OneDrive's after it moved to another place. The shell
// would show an empty page.
static bool LostIcon(const wchar_t* folder) {
    wchar_t ini[kMaxPath + 16], v[MAX_PATH], file[MAX_PATH];
    swprintf_s(ini, L"%s\\desktop.ini", folder);
    if (GetFileAttributesW(ini) & kAway) return false;       // not there, or only online
    if (!GetPrivateProfileStringW(L".ShellClassInfo", L"IconResource", L"", v, ARRAYSIZE(v), ini) && !GetPrivateProfileStringW(L".ShellClassInfo", L"IconFile", L"", v, ARRAYSIZE(v), ini)) return false;
    if (wchar_t* comma = wcsrchr(v, L','); comma && !wcschr(comma, L'\\')) *comma = 0;      // the number of the icon in the file
    DWORD n = ExpandEnvironmentStringsW(v, file, ARRAYSIZE(file));
    return n && n <= ARRAYSIZE(file) && file[0] && file[1] == ':' && FileAttr(file) == INVALID_FILE_ATTRIBUTES;
}

static void Extract(const Job& j, ImageMsg* m) {
    IShellItemImageFactory* f = nullptr;
    HBITMAP bmp = nullptr;
    wchar_t file[kMaxPath], locked[kMaxPath];
    const wchar_t* path = IsBin(j.path) ? L"shell:RecycleBinFolder" : j.path;
    HRESULT hr = S_OK;
    bool stock = path[0] == '?' && path[1] == '!';
    if (stock) bmp = StockIcon(path[2], j.px);
    else if (bool plain = path[0] != '?' && !j.thumb && LostIcon(path); path[0] == '?' || plain) hr = TypeItem(path[1] && !plain ? path + 1 : L"folder", !path[1] || plain, &f);
    else if (InArchive(path)) {
        const wchar_t* leaf = wcsrchr(path, L'\\') + 1;
        if (!j.thumb) hr = TypeItem(leaf, !IsArchive(leaf), &f);        // where a tab is
        else if (UnpackTemp(path, file, locked) != ArcError::None) return;
        else hr = SHCreateItemFromParsingName(file, nullptr, IID_PPV_ARGS(&f));
    } else hr = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&f));
    if (FAILED(hr)) return;
    // The shell answers E_PENDING while it is still working an icon out.
    if (f) for (int tries = 0; tries < 60 && f->GetImage({j.px, j.px}, j.thumb ? SIIGBF_RESIZETOFIT : SIIGBF_ICONONLY, &bmp) == E_PENDING; tries++) Sleep(20);
    if (f) f->Release();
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
        else if (stock) for (int i = 0; i < w * h; i++) {      // as the shell gives them: the colours times the alpha
            u32 c = m->px[i], a = c >> 24;
            m->px[i] = a << 24 | ((c >> 16 & 255) * a / 255) << 16 | ((c >> 8 & 255) * a / 255) << 8 | (c & 255) * a / 255;
        }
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
    wchar_t* deep = Long(j->path);
    HANDLE f = packed ? INVALID_HANDLE_VALUE : CreateFileW(deep, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    free(deep);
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
    bool fixing; Fix fix; Snag snag;                // the same for what is stuck
    Arr<UndoStep> aside;    // what was skipped of an undo
    int skipped, forever, blocked;
    long blocked_why;                   // 0: the names are taken
    bool tidied;            // Sync: what is too much has been deleted
    volatile bool own;
    ULONGLONG since, spent;
    // For copies out of an archive: they are unpacked to a hidden folder next to where they go, and then moved.
    wchar_t* temp;
    ArcError arc;
    int bad, odd;
    wchar_t* locked;
    int unread, unsaved;
    u8* grab; size_t grabbed; HBITMAP picture;       // for Paste: what goes into the file, or a picture that still has to be made into one
};
static Arr<wchar_t*> s_temps;       // the same folders, for FinishOps
static volatile LONG s_busy;        // operations that are not waiting for an administrator
static volatile bool s_closing;

UndoSet* NewUndo(Op op, int count) {
    UndoSet* s = (UndoSet*)calloc(1, sizeof(UndoSet));
    if (!s) abort();
    s->op = op;
    s->count = count;
    return s;
}
static bool Folder(const wchar_t* p) { DWORD a = FileAttr(p); return a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY; }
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

static bool Exists(const wchar_t* p) { return FileAttr(p) != INVALID_FILE_ATTRIBUTES; }
static bool PathOf(IShellItem* it, wchar_t (&out)[kMaxPath], SIGDN form = SIGDN_FILESYSPATH) {
    wchar_t* s = nullptr;
    out[0] = 0;
    if (!it || FAILED(it->GetDisplayName(form, &s)) || !s) return false;
    bool ok = !wcsncpy_s(out, s, _TRUNCATE);
    CoTaskMemFree(s);
    return ok;
}

// Windows never shows a window of its own for any of this. What needs an answer is asked by the app, see Snag.
constexpr DWORD kQuiet = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_SILENT | FOF_NOERRORUI;
constexpr DWORD kAsAdmin = FOFX_SHOWELEVATIONPROMPT;      // but for this one, which no program may draw

// Finds out where in the Recycle Bin things went. strict: what can't go there stays, and is marked.
struct BinSink final : IFileOperationProgressSink {
    Binned* list;
    int n, at = 0;
    bool strict, refused = false;
    volatile long* stop;
    BinSink(Binned* l, int count, bool s, volatile long* st) : list(l), n(count), strict(s), stop(st) {}
    Binned* Find(IShellItem* item) {
        wchar_t p[kMaxPath];
        if (PathOf(item, p)) for (int i = 0; i < n; i++) {       // they come in the order in which they were given
            Binned& r = list[(at + i) % n];
            if (Icmp(r.path, p)) continue;
            at = (at + i) % n;
            return &r;
        }
        return nullptr;
    }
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
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem* item) override {
        if (!strict || flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) return S_OK;
        if (Binned* r = Find(item)) { r->no = refused = true; }
        return E_ABORT;     // it would be gone for good
    }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* item, HRESULT hr, IShellItem* result) override {
        wchar_t bin[kMaxPath];
        PIDLIST_ABSOLUTE id = nullptr;
        if (FAILED(hr) || !result || !PathOf(result, bin)) return S_OK;
        Binned* r = Find(item);
        if (r && !r->bin && SUCCEEDED(SHGetIDListFromObject(result, &id))) { r->id = (_ITEMIDLIST*)id; r->bin = _wcsdup(bin); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return stop && *stop ? E_ABORT : S_OK; }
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
static void ByWindows(Binned* list, int n, bool strict, volatile long* stop = nullptr, HWND owner = nullptr) {      // owner: as an administrator
    for (bool again = true; again && !(stop && *stop);) {
        again = false;
        IFileOperation* op = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) return;
        BinSink sink(list, n, strict, stop);
        DWORD cookie = 0;
        int queued = 0;
        HRESULT hr = op->SetOperationFlags(kQuiet | FOFX_RECYCLEONDELETE | (owner ? kAsAdmin : 0));
        if (owner) op->SetOwnerWindow(owner);
        for (int i = 0; i < n && SUCCEEDED(hr); i++) {
            if (list[i].bin || list[i].no) continue;
            IShellItem* it = nullptr;
            if (FAILED(SHCreateItemFromParsingName(list[i].path, nullptr, IID_PPV_ARGS(&it)))) continue;
            queued += SUCCEEDED(op->DeleteItem(it, nullptr));
            it->Release();
        }
        if (SUCCEEDED(hr) && queued && SUCCEEDED(op->Advise(&sink, &cookie))) { op->PerformOperations(); op->Unadvise(cookie); }
        op->Release();
        if (!sink.refused) return;
        // One that can't go to the bin ends all of it. The rest gets another try, unless it is on a drive that has none.
        again = true;
        for (int i = 0; i < n; i++) if (list[i].no) {
            wchar_t root[] = {list[i].path[0], ':', '\\', 0};
            if (list[i].path[0] != '\\' && GetDriveTypeW(root) == DRIVE_FIXED) continue;
            for (int k = 0; k < n; k++) if (!list[k].bin && !Nicmp(list[k].path, list[i].path, 3)) list[k].no = true;
            break;
        }
    }
}
// For the files that a copy or a move replaces. That they go was agreed to, and where there is no Recycle Bin they go for good.
static void ToBin(Binned* list, int n) {
    BinRun run{};
    wchar_t bin[kMaxPath];
    int left = 0;
    for (int i = 0; i < n; i++) if (BinFile(list[i].path, bin, run) == BinEnd::Done) list[i].bin = _wcsdup(bin); else left++;
    EndSlide(run.to);
    if (left < n) BinChanged();
    if (left) ByWindows(list, n, false);
    if (n) AskBin(list[0].path[0]);
}

// ----------------------------------------------------------- what is in the way
bool IsAdmin() { return IsUserAnAdmin(); }
extern "C" LONG NTAPI NtQueryInformationFile(HANDLE, void*, void*, ULONG, int);

// Why something can't be deleted.
static long WhyNot(const wchar_t* path) {
    wchar_t* p = Long(path);
    HANDLE h = CreateFileW(p, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    long err = h == INVALID_HANDLE_VALUE ? (long)GetLastError() : ERROR_ACCESS_DENIED;
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    free(p);
    return err;
}
// The first thing at or below a path that a program has open. Windows won't rename a folder while there is one.
static wchar_t* FindOpen(const wchar_t* p, int& left, ULONGLONG until) {
    HANDLE h = CreateFileW(p, DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    else if (GetLastError() == ERROR_SHARING_VIOLATION) return _wcsdup(p);
    WIN32_FIND_DATAW d;
    DWORD a = GetFileAttributesW(p);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || a & FILE_ATTRIBUTE_REPARSE_POINT) return nullptr;
    size_t n = wcslen(p);
    wchar_t* sub = (wchar_t*)malloc((n + MAX_PATH + 2) * sizeof(wchar_t));
    if (!sub) abort();
    swprintf_s(sub, n + 3, L"%s\\*", p);
    wchar_t* found = nullptr;
    HANDLE f = FindFirstFileExW(sub, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
            wcscpy_s(sub + n + 1, MAX_PATH + 1, d.cFileName);
            if (--left > 0 && GetTickCount64() < until) found = FindOpen(sub, left, until);
        } while (!found && left > 0 && FindNextFileW(f, &d));
        FindClose(f);
    }
    free(sub);
    return found;
}
static bool ProgramName(DWORD pid, wchar_t (&out)[80]) {
    wchar_t exe[MAX_PATH], key[80];
    DWORD n = MAX_PATH, unused;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    bool ok = h && QueryFullProcessImageNameW(h, 0, exe, &n);
    if (h) CloseHandle(h);
    if (!ok) return false;
    const wchar_t* leaf = wcsrchr(exe, L'\\');
    wcsncpy_s(out, leaf ? leaf + 1 : exe, _TRUNCATE);
    DWORD size = GetFileVersionInfoSizeW(exe, &unused);
    void* info = size ? malloc(size) : nullptr;
    struct { WORD language, page; }* t;
    wchar_t* text;
    UINT len;
    if (info && GetFileVersionInfoW(exe, 0, size, info) && VerQueryValueW(info, L"\\VarFileInfo\\Translation", (void**)&t, &len) && len >= 4) {
        swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", t->language, t->page);
        if (VerQueryValueW(info, key, (void**)&text, &len) && len > 1 && text[0] > ' ') wcsncpy_s(out, text, _TRUNCATE);
    }
    free(info);
    return true;
}
// Which program has it open.
static void WhoHas(const wchar_t* p, wchar_t (&out)[80]) {
    HANDLE h = CreateFileW(p, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    struct { ULONG n; ULONG_PTR id[250]; } b{};
    void* status[2];
    if (h == INVALID_HANDLE_VALUE) return;
    if (NtQueryInformationFile(h, status, &b, sizeof b, 47 /*FileProcessIdsUsingFileInformation*/) >= 0)
        for (ULONG i = 0; i < b.n && i < 250 && !out[0]; i++) if (b.id[i] != GetCurrentProcessId()) ProgramName((DWORD)b.id[i], out);
    CloseHandle(h);
}
static Snag SnagOf(const CopyTask& t) {
    switch (t.err) {
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_USER_MAPPED_FILE: case ERROR_BUSY: case ERROR_DELETE_PENDING: return Snag::Busy;
    case ERROR_PRIVILEGE_NOT_HELD: case ERROR_ELEVATION_REQUIRED: return Snag::Rights;
    case ERROR_ACCESS_DENIED: {     // also what Windows says about a folder with something open in it
        int left = 20000;
        wchar_t *from = Long(t.from), *open = FindOpen(from, left, GetTickCount64() + 700);
        free(from);
        free(open);
        if (open) return Snag::Busy;
        return OnNetwork(t.from) || (t.to && OnNetwork(t.to)) ? Snag::Other : Snag::Rights;       // being an administrator of this PC says nothing to a server
    }
    }
    return Snag::Other;
}
// Fills in what the app needs to ask about the first kind of problem there is.
static void Describe(OpJob* j, DoneMsg* m) {
    Arr<CopyTask>& all = j->copy.failed;
    for (CopyTask& t : all) if (t.snag == Snag::None) t.snag = SnagOf(t);
    const CopyTask& t = all[0];
    j->snag = m->snag = t.snag;
    for (CopyTask& x : all) m->stuck += x.snag == t.snag;
    m->erase = !t.to;
    m->why = t.err;
    const wchar_t* named = t.from;
    wchar_t *open = nullptr, *from = Long(t.from);
    if (t.snag == Snag::Busy) {
        int left = 20000;
        open = FindOpen(from, left, GetTickCount64() + 700);
        if (!open && t.to) { wchar_t* to = Long(t.to); open = FindOpen(to, left = 100, GetTickCount64() + 200); free(to); }      // the one to be replaced
        if (open) { WhoHas(open, m->who); named = open; }
    }
    const wchar_t* leaf = wcsrchr(named, L'\\');
    wcsncpy_s(m->what, leaf && leaf[1] ? leaf + 1 : named, _TRUNCATE);
    free(open);
    free(from);
}
Str Reason(long err, wchar_t (&buf)[200]) {
    DWORD code = HRESULT_FACILITY(err) == FACILITY_WIN32 && err < 0 ? HRESULT_CODE(err) : (DWORD)err;
    switch (code) {
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return L"Something with that name already exists";
    case ERROR_ACCESS_DENIED: return L"Windows doesn't allow it here";
    case ERROR_WRITE_PROTECT: return L"It can only be read, not changed";
    case ERROR_PATH_NOT_FOUND: case ERROR_FILE_NOT_FOUND: return L"It is no longer there";
    case ERROR_FILENAME_EXCED_RANGE: return L"The path would be too long";
    case ERROR_INVALID_NAME: return L"That drive doesn't allow such a name";
    case ERROR_FILE_TOO_LARGE: return L"The file is too large for that drive";
    case ERROR_CRC: case ERROR_READ_FAULT: case ERROR_SECTOR_NOT_FOUND: return L"The drive can't read it";
    case ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING: case ERROR_CLOUD_FILE_PROVIDER_TERMINATED: return L"It is stored online, and the app that brings it here isn't running";
    case ERROR_CLOUD_FILE_NETWORK_UNAVAILABLE: case ERROR_CLOUD_FILE_REQUEST_TIMEOUT: case ERROR_CLOUD_FILE_UNSUCCESSFUL: case ERROR_CLOUD_FILE_REQUEST_ABORTED: return L"It is stored online, and can't be downloaded now";
    case ERROR_CLOUD_FILE_ACCESS_DENIED: return L"The app that keeps it in step with the cloud doesn't allow it";
    case ERROR_CLOUD_FILE_NOT_IN_SYNC: return L"It is stored online, and has not been downloaded completely";
    case ERROR_NOT_READY: case ERROR_DEV_NOT_EXIST: case ERROR_BAD_NETPATH: case ERROR_NETNAME_DELETED: case ERROR_DEVICE_NOT_CONNECTED: return L"The drive isn't connected any more";
    }
    if (NetWhy why = WhyNet(code); why == NetWhy::NoAnswer || why == NetWhy::NoNetwork) return L"The server doesn't answer";
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, (DWORD)err, 0, buf, ARRAYSIZE(buf), nullptr);
    while (n && (buf[n - 1] <= ' ' || buf[n - 1] == '.')) n--;
    for (DWORD i = 0; i < n; i++) if (buf[i] < ' ') buf[i] = ' ';
    if (n) return {buf, n};
    n = swprintf_s(buf, L"Windows error %08lX", err);
    return {buf, n};
}

struct Own {        // while the job is at work, for the progress
    OpJob* j;
    bool outer;
    explicit Own(OpJob* job) : j(job), outer(!job->own) { if (outer) { j->since = GetTickCount64(); j->own = true; } }
    ~Own() { if (outer) { j->spent += GetTickCount64() - j->since; j->own = false; } }
};
static void RunOwn(OpJob* j) {
    Own own(j);
    if (j->asked) ResolveCopy(j->copy, j->how); else RunCopy(j->copy);
}

// Into the Recycle Bin. Takes over the paths.
static void Recycle(OpJob* j, Arr<wchar_t*>& paths) {
    Copier& c = j->copy;
    Own own(j);
    BinRun run{};
    Arr<Binned> rest;
    bool any = false;
    wchar_t bin[kMaxPath];
    c.of += paths.n;
    for (wchar_t* p : paths) {
        BinEnd end = BinEnd::Done;
        if (c.stop) {}
        else if ((end = BinFile(p, bin, run)) == BinEnd::Done) { AddStep(j->set, UndoStep::Restore, bin, p); any = true; }
        else if ((end == BinEnd::Never || end == BinEnd::Windows) && !Exists(p)) { c.gone++; end = BinEnd::Done; }
        else if (end == BinEnd::Never) Unable(c, p, Snag::NoBin, 0);
        else if (end == BinEnd::Failed) { long err = (long)GetLastError(); if (Exists(p)) Unable(c, p, Snag::None, err); else c.gone++; }
        if (end == BinEnd::Windows) { rest.Push({p}); continue; }
        c.files++;
        free(p);
    }
    paths.Free();
    EndSlide(run.to);
    if (rest.n) ByWindows(rest.data, rest.n, true, &c.stop);
    for (Binned& r : rest) {
        if (r.bin) AddStep(j->set, UndoStep::Restore, r.bin, r.path, r.id);
        else if (r.no) Unable(c, r.path, Snag::NoBin, 0);
        else if (!c.stop && Exists(r.path)) Unable(c, r.path, Snag::None, WhyNot(r.path));
        free(r.bin);
        free((wchar_t*)r.path);
        c.files++;
    }
    rest.Free();
    if (any) { BinChanged(); AskBin(run.root); }
}
static void AddPath(Arr<wchar_t*>& to, const wchar_t* p) { to.Push(_wcsdup(p)); }

void DropTemp(wchar_t* temp) {
    if (!temp) return;
    EraseTree(temp);
    AcquireSRWLockExclusive(&s_lock);
    for (int i = 0; i < s_temps.n; i++) if (s_temps[i] == temp) { s_temps.Remove(i); break; }
    ReleaseSRWLockExclusive(&s_lock);
    free(temp);
}
wchar_t* MakeTemp(const wchar_t* folder, long& err) {
    wchar_t dir[kMaxPath], deep[kMaxPath + 8];
    static volatile long runs;
    u32 id = GetCurrentProcessId() * 1000 + InterlockedIncrement(&runs);
    size_t n = wcslen(folder);
    while (n && folder[n - 1] == '\\') n--;
    auto make = [&] {
        swprintf_s(deep, dir[0] == '\\' ? L"\\\\?\\UNC%s" : L"\\\\?\\%s", dir[0] == '\\' ? dir + 1 : dir);
        bool ok = CreateDirectoryW(deep, nullptr);
        err = ok ? 0 : (long)GetLastError();
        if (ok) SetFileAttributesW(deep, FILE_ATTRIBUTE_HIDDEN);
        return ok;
    };
    if (_snwprintf_s(dir, _TRUNCATE, L"%.*s\\~dirk-%x", (int)n, folder, id) < 0) { err = ERROR_FILENAME_EXCED_RANGE; return nullptr; }
    if (!make()) {      // what may not be written to at all, such as Program Files, takes an administrator in the end
        wchar_t t[MAX_PATH];
        DWORD k = err == ERROR_ACCESS_DENIED ? GetTempPathW(MAX_PATH, t) : 0;
        if (!k || k >= MAX_PATH) return nullptr;
        swprintf_s(dir, L"%s~dirk-%x", t, id);
        if (!make()) return nullptr;
    }
    wchar_t* temp = _wcsdup(deep);
    AcquireSRWLockExclusive(&s_lock);
    s_temps.Push(temp);
    ReleaseSRWLockExclusive(&s_lock);
    return temp;
}
static HRESULT FromArchive(OpJob* j) {
    Copier& c = j->copy;
    long err;
    size_t n = wcslen(j->arg);
    while (n && j->arg[n - 1] == '\\') n--;
    if (!(j->temp = MakeTemp(j->arg, err))) return HRESULT_FROM_WIN32(err);
    wchar_t dir[kMaxPath], *plain = Plain(j->temp);
    wcscpy_s(dir, plain);
    free(plain);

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

// Copies and moves.
static HRESULT Transfer(OpJob* j) {
    Copier& c = j->copy;
    bool packed = j->temp || (!j->asked && (InArchive(j->paths.data)));
    if (packed && j->op == Op::Move) return HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT);
    c.move = j->op == Op::Move || packed;
    bool arrived = j->temp && !j->asked;        // what is in there came from another program
    if (!j->asked) {
        DWORD a = FileAttr(j->arg);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        if (packed && !arrived) if (HRESULT hr = FromArchive(j); FAILED(hr) || c.stop) return hr;
        size_t n = wcslen(j->arg);
        while (n && j->arg[n - 1] == '\\') n--;
        if (!packed || arrived) for (const wchar_t* p = j->paths.data; *p && !c.stop; p += wcslen(p) + 1) {
            const wchar_t* leaf = wcsrchr(p, L'\\');
            wchar_t to[kMaxPath];
            if (!leaf || !leaf[1] || _snwprintf_s(to, _TRUNCATE, L"%.*s%s", (int)n, j->arg, leaf) < 0) { c.gone++; continue; }
            // Copying into the folder something is already in makes a duplicate, as in Explorer.
            if (j->op == Op::Copy && !Icmp(p, to) && !UniqueName(p, true, to)) { c.gone++; continue; }
            AddCopy(c, p, to);
        }
    }
    RunOwn(j);
    return c.hr;
}

// What only an administrator can copy or move. Windows asks for one, and does it.
static void AsAdmin(OpJob* j, Arr<CopyTask>& tasks) {
    Copier& c = j->copy;
    for (CopyTask& t : tasks) {
        wchar_t *a = Plain(t.from), *b = Plain(t.to);
        free(t.from);
        free(t.to);
        t.from = a;
        t.to = b;
        if (t.kind == CopyTask::Folder) { RemoveDirectoryW(t.to); if (!c.move) c.lost += CountLinks(t.from); }     // one that was made for it and is still empty
    }
    for (bool replace : {false, true}) {
        IFileOperation* op = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) break;
        op->SetOperationFlags(kQuiet | kAsAdmin | (replace ? 0 : FOF_RENAMEONCOLLISION));
        op->SetOwnerWindow(j->owner);
        int queued = 0;
        for (CopyTask& t : tasks) {
            wchar_t* leaf = wcsrchr(t.to, L'\\');
            wchar_t dir[kMaxPath];
            if (t.replace != replace || !leaf || _snwprintf_s(dir, _TRUNCATE, L"%.*s\\", (int)(leaf - t.to), t.to) < 0) continue;
            IShellItem *it = nullptr, *dest = nullptr;
            HRESULT r = SHCreateItemFromParsingName(t.from, nullptr, IID_PPV_ARGS(&it));
            if (SUCCEEDED(r)) r = SHCreateItemFromParsingName(dir, nullptr, IID_PPV_ARGS(&dest));
            if (SUCCEEDED(r)) queued += SUCCEEDED(c.move ? op->MoveItem(it, dest, leaf + 1, nullptr) : op->CopyItem(it, dest, leaf + 1, nullptr));
            if (it) it->Release();
            if (dest) dest->Release();
        }
        if (queued) op->PerformOperations();
        op->Release();
    }
    for (CopyTask& t : tasks) {
        if (!Exists(t.to) || (c.move && Exists(t.from) && Icmp(t.from, t.to))) c.kept++;
        else {
            if (t.replace) j->set->replaced++;
            if (c.move) AddStep(j->set, UndoStep::Move, t.to, t.from);
            else if (!t.replace && !t.fresh) AddStep(j->set, UndoStep::Recycle, t.to, nullptr);
        }
        FreeTask(t);
    }
}

// Deletes for good, after a look at how much there is.
static void Erase(OpJob* j, Arr<wchar_t*>& paths) {
    Copier& c = j->copy;
    Own own(j);
    c.scanning++;
    for (wchar_t* p : paths) WalkTree(p, {false, &c.stop, &c.of, nullptr});
    c.scanning--;
    for (wchar_t* p : paths) {
        if (!c.stop) {
            if (!Exists(p)) c.gone++;
            else if (WalkTree(p, {true, &c.stop, &c.files, nullptr})) j->forever++;
            else if (!c.stop) {
                wchar_t* plain = Plain(p);
                Unable(c, plain, Snag::None, WhyNot(plain));
                free(plain);
            }
        }
        free(p);
    }
    paths.Free();
}

// Goes on with what was stuck, as the user said.
static void GoOn(OpJob* j) {
    Copier& c = j->copy;
    Arr<CopyTask> mine, others;
    for (CopyTask& t : c.failed) (t.snag == j->snag ? mine : others).Push(t);
    c.failed.Free();
    c.failed = others;
    j->asked = false;
    if (j->fix == Fix::Skip) {
        for (CopyTask& t : mine) {
            if (j->undo) {      // it can be tried again
                wchar_t *a = Plain(t.from), *b = t.to ? Plain(t.to) : nullptr;
                j->aside.Push({b ? UndoStep::Move : UndoStep::Recycle, a, b, nullptr, t.kind == CopyTask::Folder});
            }
            j->skipped++;
            FreeTask(t);
        }
        mine.Free();
        return;
    }
    Arr<wchar_t*> paths;        // to delete
    Arr<CopyTask> rest;
    for (CopyTask& t : mine) {
        if (t.to) { rest.Push(t); continue; }
        paths.Push(j->fix == Fix::Forever || j->op == Op::Erase ? Long(t.from) : _wcsdup(t.from));
        FreeTask(t);
    }
    mine.Free();
    if (j->fix == Fix::Admin) {
        InterlockedDecrement(&s_busy);      // the program may be closed meanwhile
        if (rest.n) AsAdmin(j, rest);
        Arr<Binned> list;
        for (wchar_t* p : paths) list.Push({p});
        if (list.n) ByWindows(list.data, list.n, true, nullptr, j->owner);
        InterlockedIncrement(&s_busy);
        for (Binned& b : list) {
            if (b.bin) AddStep(j->set, UndoStep::Restore, b.bin, b.path, b.id);
            else if (b.no) Unable(c, b.path, Snag::NoBin, 0);
            else if (Exists(b.path)) c.kept++;
            free(b.bin);
            free((wchar_t*)b.path);
        }
        list.Free();
        paths.Free();
    } else {
        if (paths.n) { if (j->fix == Fix::Forever || j->op == Op::Erase) Erase(j, paths); else Recycle(j, paths); }
        for (CopyTask& t : rest) AddAgain(c, t);
        if (rest.n) RunOwn(j);
    }
    rest.Free();
}

// Out of the Recycle Bin: back to where things were, or gone for good.
static HRESULT FromBin(OpJob* j) {
    Copier& c = j->copy;
    c.move = true;
    wchar_t record[kMaxPath];
    Arr<wchar_t*> gone;
    if (!j->asked) for (const wchar_t* p = j->paths.data; *p && !c.stop;) {
        const wchar_t* to = p + wcslen(p) + 1;
        if (!BinRecord(p, record)) c.gone++;            // nothing but the contents of the bin is ever touched
        else if (j->op == Op::Restore) {
            wchar_t up[kMaxPath];
            wcscpy_s(up, to);
            if (wchar_t* slash = wcsrchr(up, L'\\')) *slash = 0;
            if (!Exists(up)) SHCreateDirectoryExW(nullptr, up, nullptr);
            AddCopy(c, p, to);
        } else gone.Push(Long(p));
        p = to + wcslen(to) + 1;
    }
    if (j->op == Op::Erase) Erase(j, gone);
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
static void SyncDelete(OpJob* j) {
    Arr<wchar_t*> paths;
    j->tidied = true;
    for (const wchar_t* p = j->paths.data; *p;) {
        const wchar_t *from = p + wcslen(p) + 1, *to = from + wcslen(from) + 1;
        if (*p == 'd') AddPath(paths, from);
        p = to + wcslen(to) + 1;
    }
    if (paths.n) Recycle(j, paths);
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
    wchar_t* deep = Long(p);
    while ((h = CreateFileW(deep, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(deep);
        if (err != ERROR_FILE_EXISTS || !UniqueName(j->arg, false, other)) return HRESULT_FROM_WIN32(err);
        wcscpy_s(p, other);
        deep = Long(p);
    }
    HRESULT hr = S_OK;
    for (size_t at = 0; at < j->grabbed && SUCCEEDED(hr);) {
        DWORD did = 0;
        if (!WriteFile(h, j->grab + at, (DWORD)Min<size_t>(j->grabbed - at, 1 << 26), &did, nullptr) || !did) hr = HRESULT_FROM_WIN32(GetLastError());
        at += did;
    }
    CloseHandle(h);
    if (j->picture) hr = SavePng(j->picture, deep);
    if (FAILED(hr)) DeleteFileW(deep);
    else AddStep(j->set, UndoStep::Recycle, p, nullptr);
    free(deep);
    return hr;
}

static HRESULT Rename(OpJob* j) {
    const wchar_t *p = j->paths.data, *leaf = wcsrchr(p, L'\\');
    wchar_t to[kMaxPath];
    if (!leaf || _snwprintf_s(to, _TRUNCATE, L"%.*s\\%s", (int)(leaf - p), p, j->arg) < 0) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    if (Icmp(p, to) && Exists(to)) return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);       // never into a folder of that name
    j->copy.move = true;
    AddCopy(j->copy, p, to);
    RunOwn(j);
    return j->copy.hr;
}
static HRESULT Perform(OpJob* j, bool& aborted) {
    Copier& c = j->copy;
    HRESULT hr = S_OK;
    switch (j->op) {
    case Op::Pack: return PackJob(j, aborted);
    case Op::Paste: return PasteJob(j);
    case Op::Restore: case Op::Erase: hr = FromBin(j); break;
    case Op::RenameAll: RenamePairs(c, j->paths.data); break;
    case Op::Rename: hr = Rename(j); break;
    case Op::Sync: hr = SyncOwn(j); break;
    case Op::Delete: {
        Arr<wchar_t*> paths;
        for (const wchar_t* p = j->paths.data; *p; p += wcslen(p) + 1) AddPath(paths, p);
        Recycle(j, paths);
        break;
    }
    default: hr = Transfer(j);
    }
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

static bool MakeParent(const wchar_t* p) {
    wchar_t up[kMaxPath];
    wcscpy_s(up, p);
    wchar_t* slash = wcsrchr(up, L'\\');
    if (!slash || slash < up + 3) return false;
    *slash = 0;
    if (Exists(up)) return true;
    if (!MakeParent(up)) return false;
    wchar_t* deep = Long(up);
    bool ok = CreateDirectoryW(deep, nullptr);
    free(deep);
    return ok;
}
// Carries out j->undo, the last step first: something may have been put inside something moved earlier. Steps that can't be
// done since their place is taken stay in it; things that no longer exist are dropped and counted.
static HRESULT Reverse(OpJob* j, int& missing) {
    Arr<UndoStep>& steps = j->undo->steps;
    Copier& c = j->copy;
    HRESULT hr = S_OK;
    Arr<wchar_t*> old;          // to the Recycle Bin, together, before anything else needs their place
    bool emptier = false;
    Slider slide{};
    auto flush = [&] {
        EndSlide(slide);
        if (old.n) { Recycle(j, old); old = {}; }
        if (c.work.n || c.folders.n) { RunOwn(j); if (FAILED(c.hr)) hr = c.hr; }
    };
    Own own(j);
    j->blocked = 0;
    j->blocked_why = 0;
    c.move = true;
    for (UndoStep& s : steps) c.of += s.kind != UndoStep::Recycle;
    for (int i = steps.n; i-- && SUCCEEDED(hr) && !c.stop;) {
        UndoStep& s = steps[i];
        if (s.kind != UndoStep::Recycle && (old.n || s.kind != UndoStep::Move)) flush();
        if (FAILED(hr) || c.stop) break;
        bool taken = false;
        wchar_t record[kMaxPath];
        switch (s.kind) {
        case UndoStep::RemoveFolder: case UndoStep::MakeFolder: {
            bool make = s.kind == UndoStep::MakeFolder;
            EndSlide(slide);
            wchar_t* deep = Long(s.from);
            if (!make && !Exists(s.from)) missing++;
            else if (make ? CreateDirectoryW(deep, nullptr) : RemoveDirectoryW(deep)) AddStep(j->set, make ? UndoStep::RemoveFolder : UndoStep::MakeFolder, s.from, nullptr);
            else hr = HRESULT_FROM_WIN32(GetLastError());
            free(deep);
            break;
        }
        case UndoStep::Recycle:
            if (Exists(s.from)) AddPath(old, s.from); else missing++;
            break;
        case UndoStep::Restore: case UndoStep::Move: {
            bool bin = s.kind == UndoStep::Restore;
            if (bin && !s.from) {       // somewhere that only Windows knows
                if (!StillThere(s)) { missing++; break; }
                if (Exists(s.to)) { taken = true; break; }
                IShellItem *it = nullptr, *dir = nullptr;
                IFileOperation* op = nullptr;
                wchar_t up[kMaxPath];
                MakeParent(s.to);
                wcscpy_s(up, s.to);
                if (wchar_t* slash = wcsrchr(up, L'\\')) slash[1] = 0;
                if (SUCCEEDED(SHCreateItemFromIDList(s.id, IID_PPV_ARGS(&it))) && SUCCEEDED(SHCreateItemFromParsingName(up, nullptr, IID_PPV_ARGS(&dir))) &&
                    SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) {
                    op->SetOperationFlags(kQuiet);
                    if (SUCCEEDED(op->MoveItem(it, dir, wcsrchr(s.to, L'\\') + 1, nullptr))) op->PerformOperations();
                }
                for (IUnknown* u : {(IUnknown*)it, (IUnknown*)dir, (IUnknown*)op}) if (u) u->Release();
                if (Exists(s.to)) AddStep(j->set, UndoStep::Recycle, s.to, nullptr); else taken = true;
                break;
            }
            if (!Exists(s.from)) { missing++; break; }
            if (Icmp(s.from, s.to) && Exists(s.to)) { taken = true; break; }
            wchar_t *from = Long(s.from), *to = Long(s.to);
            bool ok = (bin || !Leaves(c, from, to)) && Slide(slide, from, to);
            DWORD err = GetLastError();
            if (!ok && err == ERROR_PATH_NOT_FOUND && MakeParent(s.to)) { ok = MoveFileExW(from, to, 0); err = GetLastError(); }
            if (ok && !bin) Adopt(c, from, to);
            free(from);
            free(to);
            if (ok && bin) {
                if (BinRecord(s.from, record)) DeleteFileW(record);
                emptier = true;
                AddStep(j->set, UndoStep::Recycle, s.to, nullptr);
            } else if (ok) AddStep(j->set, UndoStep::Move, s.to, s.from);
            else if (bin) { taken = true; if (err != ERROR_ALREADY_EXISTS) j->blocked_why = (long)err; }
            else { MakeParent(s.to); AddCopy(c, s.from, s.to); }        // to another drive, or it will say what is wrong
            break;
        }
        }
        c.files += s.kind != UndoStep::Recycle;
        if (taken) { j->blocked++; continue; }
        if (FAILED(hr)) break;
        FreeStep(s);
        steps.Remove(i);
    }
    flush();
    if (emptier) BinChanged();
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
    // Our own look at a folder must not be what keeps the one above it in place.
    if (j->undo) { for (UndoStep& s : j->undo->steps) if (s.dir) LetGoCaches(s.from); }
    else if (j->op != Op::Copy && j->op != Op::Pack && j->op != Op::Paste) for (const wchar_t* p = j->paths.data; *p; p += wcslen(p) + 1) if (p[1]) LetGoCaches(p);
    if (j->fixing) { GoOn(j); m->hr = c.hr; }
    if (SUCCEEDED(m->hr) && !c.stop) {
        if (j->undo) m->hr = Reverse(j, m->missing);
        else if (!j->fixing) m->hr = Perform(j, m->aborted);
    }
    // Only after everything else went well.
    if (j->op == Op::Sync && !j->undo && SUCCEEDED(m->hr) && !c.stop && !c.clash.n && !c.failed.n && !j->skipped && !j->tidied && !s_closing) SyncDelete(j);
    j->fixing = false;
    m->aborted |= c.stop && SUCCEEDED(m->hr);
    bool fine = SUCCEEDED(m->hr) && !m->aborted;
    if (!j->undo && fine) m->clashes = c.clash.n;
    if (!m->clashes && fine && c.failed.n && !s_closing) Describe(j, m);
    CoUninitialize();
    if (!m->clashes && !m->stuck) {
        for (CopyTask& t : c.failed) FreeTask(t);
        c.failed.Clear();
        if (!j->undo && (j->op == Op::Restore || j->op == Op::Erase)) TidyBin(j);
        if (j->temp) { Recycled(*j->set); DropTemp(j->temp); j->temp = nullptr; }
        if (j->undo) for (UndoStep& s : j->aside) j->undo->steps.Push(s); else for (UndoStep& s : j->aside) FreeStep(s);
        j->aside.Free();
        m->skipped = j->skipped + c.passed;
        m->forever = j->forever;
        m->blocked = j->blocked;
        if (j->blocked) m->why = j->blocked_why;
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
        m->stale = c.stale;
        m->gone = c.gone;
        m->lost = c.lost;
        m->inside = c.inside;
        m->here = c.here;
        m->arc = (u8)j->arc;
        m->unread = j->unread;
        m->unsaved = j->unsaved;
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

OpJob* StartArrival(HWND__* owner, wchar_t* temp, const wchar_t* folder, int unsaved) {
    OpJob* j = (OpJob*)calloc(1, sizeof(OpJob));
    if (!j) abort();
    j->owner = owner;
    j->op = Op::Copy;
    j->temp = temp;
    j->unsaved = unsaved;
    wcscpy_s(j->arg, folder);
    wchar_t p[kMaxPath + 8];
    WIN32_FIND_DATAW d;
    swprintf_s(p, L"%s\\*", temp);
    HANDLE h = FindFirstFileW(p, &d);
    if (h != INVALID_HANDLE_VALUE) {
        do if (wcscmp(d.cFileName, L".") && wcscmp(d.cFileName, L"..") && _snwprintf_s(p, _TRUNCATE, L"%s\\%s", temp, d.cFileName) > 0) {
            wchar_t* plain = Plain(p);
            size_t n = wcslen(plain) + 1;
            memcpy(j->paths.Grow((int)n), plain, n * sizeof(wchar_t));
            free(plain);
            j->count++;
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    j->paths.Push(0);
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
void AnswerSnag(OpJob* j, Fix how) {
    j->fixing = true;
    j->fix = how;
    StartJob(j);
}
OpState GetOp(OpJob* j) {
    const Copier& c = j->copy;
    bool own = j->own;
    return {own, c.scanning > 0, !j->undo && !c.swapping, c.stop != 0, j->op, j->turn, (u64)c.bytes, (u64)c.total, c.away > 0 ? (u64)c.away : 0, (int)c.files, (int)c.of, float(j->spent + (own ? GetTickCount64() - j->since : 0)) / 1000};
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

bool ClipboardPutFiles(HWND__* owner, const Arr<wchar_t>& paths, bool cut) {
    if (!ClipboardOpen(owner)) return false;
    EmptyClipboard();
    bool ok = false;
    if (HGLOBAL h = DropList(paths)) { ok = SetClipboardData(CF_HDROP, h); if (!ok) GlobalFree(h); }
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
        *(DWORD*)GlobalLock(h) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(h);
        if (!SetClipboardData(EffectFormat(), h)) GlobalFree(h);
    }
    CloseClipboard();
    return ok;
}

static UINT PackedFormat() { return RegisterClipboardFormatW(L"Dirk Packed Files"); }

bool ClipboardPutPacked(HWND__* owner, const Arr<wchar_t>& paths) {
    if (!ClipboardOpen(owner)) return false;
    EmptyClipboard();
    bool ok = false;
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, paths.n * sizeof(wchar_t))) {
        memcpy(GlobalLock(h), paths.data, paths.n * sizeof(wchar_t));
        GlobalUnlock(h);
        ok = SetClipboardData(PackedFormat(), h);
        if (!ok) GlobalFree(h);
        else SetClipboardData(CF_HDROP, nullptr);
    }
    CloseClipboard();
    return ok;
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

void ClipboardClear(HWND__* owner) { if (ClipboardOpen(owner)) { EmptyClipboard(); CloseClipboard(); } }

bool ClipboardGetFiles(HWND__* owner, Arr<wchar_t>& paths, int& count, bool& cut) {
    count = 0;
    cut = false;
    if (!ClipboardOpen(owner)) return false;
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
    if (!ClipboardOpen(owner)) return nullptr;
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

// ------------------------------------------------------------- opening files
bool HasApp(const wchar_t* path) {
    const wchar_t* ext = PathFindExtensionW(path);
    wchar_t b[300];
    if (!*ext) return false;
    for (ASSOCSTR what : {ASSOCSTR_PROGID, ASSOCSTR_COMMAND}) {
        DWORD n = ARRAYSIZE(b);
        HRESULT hr = AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, what, ext, nullptr, b, &n);
        if (hr == S_OK || hr == E_POINTER) return true;
    }
    return false;
}
static Arr<IAssocHandler*> s_apps;
void ListApps(const wchar_t* path, Arr<AppName>& out) {
    for (IAssocHandler* a : s_apps) a->Release();
    s_apps.Clear();
    out.Clear();
    const wchar_t* ext = PathFindExtensionW(path);
    IEnumAssocHandlers* e = nullptr;
    IAssocHandler* a;
    ULONG got;
    if (FAILED(SHAssocEnumHandlers(*ext ? ext : L".", ASSOC_FILTER_NONE, &e))) return;
    while (e->Next(1, &a, &got) == S_OK && got) {
        LPWSTR name = nullptr;
        AppName x{};
        bool known = FAILED(a->GetUIName(&name)) || !name || !*name;
        if (!known) wcsncpy_s(x.name, name, _TRUNCATE);
        CoTaskMemFree(name);
        for (AppName& o : out) known |= !Icmp(o.name, x.name);
        if (known) { a->Release(); continue; }
        out.Push(x);
        s_apps.Push(a);
    }
    e->Release();
}
bool OpenWith(int app, const wchar_t* path) {
    IShellItem* it = nullptr;
    IDataObject* d = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&it));
    if (SUCCEEDED(hr)) hr = it->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&d));
    if (SUCCEEDED(hr)) hr = s_apps[app]->Invoke(d);
    for (IUnknown* u : {(IUnknown*)it, (IUnknown*)d}) if (u) u->Release();
    return SUCCEEDED(hr);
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
        if (e.verb[0]) for (int k = 0; k < skip.n; k++) if (skip[k][0] == '=' && !Icmp(skip[k] + 1, e.verb)) { DeleteMenu(m, i, MF_BYPOSITION); break; }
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
            DWORD attr = FileAttr(paths);
            bool one_folder = paths[0] && !paths[wcslen(paths) + 1] && attr != INVALID_FILE_ATTRIBUTES && attr & FILE_ATTRIBUTE_DIRECTORY;
            if (paths[0]) for (auto& o : ours) if (!Icmp(verb, o.verb) && (o.what != MenuDo::Open || one_folder)) out = o.what;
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
    for (const wchar_t* x : {L".exe", L".com", L".bat", L".cmd", L".lnk", L".vbs", L".vbe", L".js", L".jse", L".wsf", L".py", L".pyw"}) known |= !Icmp(ext, x);
    if (!known) return false;
    if (!Icmp(ext, L".lnk")) {      // one to a folder is no program
        IShellLinkW* l = nullptr;
        IPersistFile* f = nullptr;
        wchar_t to[MAX_PATH] = L"";
        WIN32_FIND_DATAW d{};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&l))) && SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->Load(path, STGM_READ))) l->GetPath(to, MAX_PATH, &d, 0);
        if (f) f->Release();
        if (l) l->Release();
        return takes = to[0] && !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && Icmp(PathFindExtensionW(to), L".lnk") && RunsFiles(PathFindExtensionW(to));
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

static bool Listed(const Arr<MenuExt>& a, const wchar_t* id) { for (int i = 0; i < a.n; i++) if (!Icmp(a[i].id, id)) return true; return false; }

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
        x.windows = !Nicmp(full, sys, sn);
        const wchar_t* file = wcsrchr(full, '\\');
        if (x.windows && file && !Icmp(file, L"\\shell32.dll")) continue;     // built in: Windows does not ask COM for these, so they are left out entry by entry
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
        for (const wchar_t* k : keep) basic |= !Icmp(e.verb, k);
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
    Sort(out.data, out.n, [](const MenuExt& a, const MenuExt& b) { return a.windows != b.windows ? b.windows : Icmp(a.name, b.name) < 0; });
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
    if (!UserText(kFolderKeys[0], nullptr, v, ARRAYSIZE(v)) || Icmp(v, L"dirk")) return false;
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
    return Icmp(exe, own) ? Standard::Other : Standard::Yes;
}
bool SetStandard(bool on) {
    wchar_t own[kMaxPath], cmd[kMaxPath + 32], key[192], v[kMaxPath + 32];
    DWORD n = GetModuleFileNameW(nullptr, own, kMaxPath);
    if (!n || n >= kMaxPath) return false;
    bool ok = true;
    for (const wchar_t* at : kFolderKeys) {
        swprintf_s(key, L"%s\\dirk", at);
        bool had = UserText(at, nullptr, v, ARRAYSIZE(v)), ours = had && !Icmp(v, L"dirk");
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
