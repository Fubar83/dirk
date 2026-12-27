// The network: what a server shares, which computers there are, drives with a letter that are really shares, and signing in.
// Windows does the talking. It is never allowed to put up windows of its own, and may take its time: nothing in here but the
// short questions at the top may be called from the thread that draws.
#include "copy.h"
#include <windows.h>
#include <winnetwk.h>
#include <wincred.h>
#include <shlobj.h>
#include <stdio.h>

using namespace haft;

// Most people never need it, so it is not there from the start.
struct Mpr {
    decltype(&WNetOpenEnumW) open;
    decltype(&WNetEnumResourceW) next;
    decltype(&WNetCloseEnum) close;
    decltype(&WNetGetConnectionW) remote;
    decltype(&WNetAddConnection2W) add;
    decltype(&WNetCancelConnection2W) cancel;
    DWORD(APIENTRY* restore)(HWND, LPCWSTR, BOOL);
};
static const Mpr* Net() {
    static Mpr m;
    static bool ok;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, void*, void**) -> BOOL {
        HMODULE l = LoadLibraryExW(L"mpr.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!l) return TRUE;
        m.open = (decltype(m.open))GetProcAddress(l, "WNetOpenEnumW");
        m.next = (decltype(m.next))GetProcAddress(l, "WNetEnumResourceW");
        m.close = (decltype(m.close))GetProcAddress(l, "WNetCloseEnum");
        m.remote = (decltype(m.remote))GetProcAddress(l, "WNetGetConnectionW");
        m.add = (decltype(m.add))GetProcAddress(l, "WNetAddConnection2W");
        m.cancel = (decltype(m.cancel))GetProcAddress(l, "WNetCancelConnection2W");
        m.restore = (decltype(m.restore))GetProcAddress(l, "WNetRestoreSingleConnectionW");
        ok = m.open && m.next && m.close && m.remote && m.add && m.cancel;
        return TRUE;
    }, nullptr, nullptr);
    return ok ? &m : nullptr;
}

// ----------------------------------------------------------------- questions
bool IsNet(const wchar_t* p) { return p[0] == '\\' && p[1] == '\\' && !wcschr(p + 2, '\\'); }
static bool Letter(const wchar_t* p) { return FoldCase(p[0]) >= 'a' && FoldCase(p[0]) <= 'z' && p[1] == ':'; }
static volatile char s_remote[26];      // kept until a drive comes or goes: 0 unknown, 1 no, 2 yes
void ForgetNetwork() { for (volatile char& c : s_remote) c = 0; }
bool OnNetwork(const wchar_t* p) {
    if (!wcsncmp(p, L"\\\\?\\", 4)) { p += 4; if (!Nicmp(p, L"UNC\\", 4)) return true; }
    if (p[0] == '\\' && p[1] == '\\') return true;
    if (!Letter(p)) return false;
    volatile char& known = s_remote[FoldCase(p[0]) - 'a'];
    if (known) return known == 2;
    wchar_t root[] = {p[0], ':', '\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type > DRIVE_NO_ROOT_DIR) known = type == DRIVE_REMOTE ? 2 : 1;
    return type == DRIVE_REMOTE;
}
NetWhy WhyNet(unsigned long err) {
    switch (err) {
    case ERROR_ACCESS_DENIED: case ERROR_NETWORK_ACCESS_DENIED: case ERROR_INVALID_PASSWORD: case ERROR_LOGON_FAILURE: case ERROR_ACCOUNT_RESTRICTION:
    case ERROR_INVALID_LOGON_HOURS: case ERROR_INVALID_WORKSTATION: case ERROR_PASSWORD_EXPIRED: case ERROR_ACCOUNT_DISABLED: case ERROR_LOGON_TYPE_NOT_GRANTED:
    case ERROR_PASSWORD_MUST_CHANGE: case ERROR_ACCOUNT_LOCKED_OUT: case ERROR_ACCOUNT_EXPIRED: case ERROR_BAD_USERNAME: case ERROR_NOT_AUTHENTICATED:
    case ERROR_NOT_LOGGED_ON: case ERROR_NO_SUCH_LOGON_SESSION: case ERROR_NO_SUCH_USER: case ERROR_NO_LOGON_SERVERS: case ERROR_SMB_GUEST_LOGON_BLOCKED: case ERROR_LOGIN_WKSTA_RESTRICTION:
    case ERROR_MUTUAL_AUTH_FAILED: case ERROR_DOWNGRADE_DETECTED: case ERROR_TRUSTED_RELATIONSHIP_FAILURE:
        return NetWhy::SignIn;
    case ERROR_SESSION_CREDENTIAL_CONFLICT: return NetWhy::Conflict;
    case ERROR_BAD_NET_NAME: return NetWhy::NoShare;
    case ERROR_NO_NETWORK: case ERROR_NETWORK_UNREACHABLE: return NetWhy::NoNetwork;
    case ERROR_REM_NOT_LIST: case ERROR_BAD_NETPATH: case ERROR_NETWORK_BUSY: case ERROR_DEV_NOT_EXIST: case ERROR_BAD_NET_RESP: case ERROR_UNEXP_NET_ERR:
    case ERROR_NETNAME_DELETED: case ERROR_SEM_TIMEOUT: case ERROR_NO_NET_OR_BAD_PATH: case ERROR_CONNECTION_UNAVAIL:
    case ERROR_CONNECTION_REFUSED: case ERROR_GRACEFUL_DISCONNECT: case ERROR_HOST_UNREACHABLE: case ERROR_PROTOCOL_UNREACHABLE: case ERROR_PORT_UNREACHABLE:
    case ERROR_CONNECTION_ABORTED: case ERROR_BAD_DEVICE: case ERROR_BAD_PROVIDER: case ERROR_NOT_CONNECTED: case ERROR_INVALID_NETNAME: case ERROR_HOST_DOWN: case ERROR_NO_SUCH_DOMAIN:
        return NetWhy::NoAnswer;
    }
    return NetWhy::None;
}

// -------------------------------------------------------- drives with a letter
// The share behind a drive, and whether Windows only remembers it: no is connected, yes is not at the moment.
static bool Behind(wchar_t letter, wchar_t (&share)[MAX_PATH], bool& off) {
    const Mpr* m = Net();
    wchar_t name[] = {letter, ':', 0};
    DWORD n = MAX_PATH, err = m ? m->remote(name, share, &n) : ERROR_NOT_CONNECTED;
    off = err == ERROR_CONNECTION_UNAVAIL;
    if (err != NO_ERROR && !off) share[0] = 0;
    return share[0];
}
bool NetDrive(wchar_t letter, bool there, DriveInfo& d) {
    wchar_t root[] = {letter, ':', '\\', 0};
    if (there && GetDriveTypeW(root) != DRIVE_REMOTE) return false;
    d = {};
    d.letter = letter;
    d.net = true;
    if (!Behind(letter, d.share, d.off) && !there) return false;
    d.off = !there;
    return true;
}
// One that Windows remembers is connected once it is needed, as in Explorer. What went wrong, or 0.
unsigned long Reconnect(const wchar_t* path) {
    wchar_t share[MAX_PATH], root[] = {path[0], ':', '\\', 0}, name[] = {path[0], ':', 0};
    bool off;
    if (!Letter(path) || GetDriveTypeW(root) != DRIVE_NO_ROOT_DIR) return 0;
    const Mpr* m = Net();
    if (!m || !Behind(path[0], share, off) || !off) return 0;
    if (m->restore) return m->restore(nullptr, name, FALSE);
    NETRESOURCEW r{};
    r.dwType = RESOURCETYPE_DISK;
    r.lpLocalName = name;
    r.lpRemoteName = share;
    return m->add(&r, nullptr, nullptr, 0);
}

// ------------------------------------------------------- shares and computers
static void AddItem(Listing* l, const wchar_t* name) {
    size_t n = wcslen(name);
    if (!n || n > 1000) return;
    for (const Entry& e : l->items) if (e.len == n && !Nicmp(l->Name(e).data(), name, n)) return;
    Entry e{};
    e.name = (u32)l->names.n;
    e.len = e.ext = (u16)n;
    e.dir = true;
    memcpy(l->names.Grow((int)n), name, n * sizeof(wchar_t));
    l->items.Push(e);
}

static void ListShares(Listing* l) {
    const Mpr* m = Net();
    NETRESOURCEW r{};
    r.dwScope = RESOURCE_GLOBALNET;
    r.dwType = RESOURCETYPE_DISK;
    r.dwUsage = RESOURCEUSAGE_CONTAINER;
    r.lpRemoteName = l->path;
    HANDLE h = nullptr;
    DWORD err = m ? m->open(RESOURCE_GLOBALNET, RESOURCETYPE_DISK, 0, &r, &h) : ERROR_NO_NETWORK;
    if (err == NO_ERROR) {
        DWORD size = 16 << 10;
        void* b = malloc(size);
        for (;;) {
            DWORD count = MAXDWORD, bytes = size;
            if (!b) abort();
            err = m->next(h, &count, b, &bytes);
            if (err == ERROR_MORE_DATA && bytes > size) { free(b); b = malloc(size = bytes); continue; }
            if (err != NO_ERROR || !count) break;
            for (DWORD i = 0; i < count; i++) {
                const wchar_t *s = ((NETRESOURCEW*)b)[i].lpRemoteName, *leaf = s ? wcsrchr(s, L'\\') : nullptr;
                if (leaf && leaf - s > 2) AddItem(l, leaf + 1);
            }
        }
        free(b);
        m->close(h);
    }
    if (err != NO_ERROR && err != ERROR_NO_MORE_ITEMS && !l->items.n) l->error = err;
}

// Servers that something here leads to, or did.
static SRWLOCK s_known_lock = SRWLOCK_INIT;
static Arr<wchar_t*> s_known;
void KnowServer(const wchar_t* p) {
    if (p[0] != '\\' || p[1] != '\\' || !p[2] || p[2] == '?' || p[2] == '.') return;
    size_t n = wcscspn(p + 2, L"\\");
    AcquireSRWLockExclusive(&s_known_lock);
    bool there = false;
    for (wchar_t* k : s_known) there |= wcslen(k) == n && !Nicmp(k, p + 2, n);
    if (!there && s_known.n < 500) {
        wchar_t* k = (wchar_t*)calloc(n + 1, sizeof(wchar_t));
        if (!k) abort();
        memcpy(k, p + 2, n * sizeof(wchar_t));
        s_known.Push(k);
    }
    ReleaseSRWLockExclusive(&s_known_lock);
}

// Computers that show themselves. That takes a while, and Windows only looks for them where the user has allowed it, which is
// not the usual case on networks of companies.
static void FindComputers(Listing* l) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IShellItem* net = nullptr;
    IEnumShellItems* all = nullptr;
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_NetworkFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&net))) && SUCCEEDED(net->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&all)))) {
        IShellItem* i;
        while (l->items.n < 5000 && all->Next(1, &i, nullptr) == S_OK) {
            wchar_t* p = nullptr;
            if (SUCCEEDED(i->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &p)) && IsNet(p)) AddItem(l, p + 2);       // and not printers, routers and televisions
            CoTaskMemFree(p);
            i->Release();
        }
    }
    if (all) all->Release();
    if (net) net->Release();
    if (SUCCEEDED(co)) CoUninitialize();
}

// Those that are known come at once, and the rest in a second list.
void ListNet(Listing* l, void (*post)(Listing*)) {
    l->net = l->path[2] ? NetList::Shares : NetList::Computers;
    if (l->net == NetList::Shares) { ListShares(l); post(l); return; }
    AcquireSRWLockShared(&s_known_lock);
    for (wchar_t* k : s_known) AddItem(l, k);
    ReleaseSRWLockShared(&s_known_lock);
    Listing* next = (Listing*)calloc(1, sizeof(Listing));
    if (!next) abort();
    next->kind = l->kind;
    next->tab = l->tab;
    next->gen = l->gen;
    next->net = l->net;
    wcscpy_s(next->path, l->path);
    for (const Entry& e : l->items) {
        wchar_t b[1001];
        swprintf_s(b, L"%.*s", (int)e.len, l->Name(e).data());
        AddItem(next, b);
    }
    l->more = true;
    post(l);
    FindComputers(next);
    post(next);
}

// ---------------------------------------------------------------- signing in
struct SignJob { SignedMsg* m; bool keep; wchar_t user[256], word[256]; };

static DWORD Connect(const Mpr& m, const wchar_t* local, wchar_t* share, const SignJob& j) {
    NETRESOURCEW r{};
    r.dwType = local ? RESOURCETYPE_DISK : RESOURCETYPE_ANY;
    r.lpLocalName = (wchar_t*)local;
    r.lpRemoteName = share;
    return m.add(&r, j.word, j.user, local ? 0 : CONNECT_TEMPORARY);
}
static void CALLBACK SignWork(PTP_CALLBACK_INSTANCE inst, void* ctx) {
    CallbackMayRunLong(inst);
    SignJob* j = (SignJob*)ctx;
    SignedMsg* m = j->m;
    const Mpr* mpr = Net();
    wchar_t share[MAX_PATH + 8] = L"", hidden[MAX_PATH + 8], name[] = {m->path[0], ':', 0};
    bool off = false;
    if (Letter(m->path)) { wchar_t s[MAX_PATH]; if (Behind(m->path[0], s, off)) wcscpy_s(share, s); }
    else {
        size_t n = 2 + wcscspn(m->path + 2, L"\\");       // the server, and the share if there is one
        if (m->path[n] && m->path[n + 1]) n += 1 + wcscspn(m->path + n + 1, L"\\");
        _snwprintf_s(share, _TRUNCATE, L"%.*s", (int)n, m->path);
    }
    size_t server = share[0] ? 2 + wcscspn(share + 2, L"\\") : 0;
    _snwprintf_s(hidden, _TRUNCATE, L"%.*s\\IPC$", (int)server, share);
    m->error = ERROR_NO_NETWORK;
    if (mpr && server) {
        wchar_t* to = share[server] ? share : hidden;
        m->error = Connect(*mpr, off ? name : nullptr, to, *j);
        if (m->error == ERROR_SESSION_CREDENTIAL_CONFLICT) {
            // Windows keeps one name for each server, and holds on to the one that was not let in. If nothing is open there it lets
            // go. The password has not been looked at yet, so this is not a second try with it.
            mpr->cancel(to, 0, FALSE);
            mpr->cancel(hidden, 0, FALSE);
            m->error = Connect(*mpr, off ? name : nullptr, to, *j);
        }
    }
    if (m->error == NO_ERROR && j->keep) {
        wchar_t target[MAX_PATH];
        _snwprintf_s(target, _TRUNCATE, L"%.*s", (int)server - 2, share + 2);
        CREDENTIALW c{};
        c.Type = CRED_TYPE_DOMAIN_PASSWORD;
        c.TargetName = target;
        c.UserName = j->user;
        c.CredentialBlob = (BYTE*)j->word;
        c.CredentialBlobSize = (DWORD)(wcslen(j->word) * sizeof(wchar_t));
        c.Persist = CRED_PERSIST_ENTERPRISE;        // as Explorer does
        m->forgot = !CredWriteW(&c, 0);
    }
    SecureZeroMemory(j, sizeof *j);
    free(j);
    PostMsg(m);
}
void SignIn(const wchar_t* path, const wchar_t* user, const wchar_t* word, bool keep) {
    SignJob* j = (SignJob*)calloc(1, sizeof(SignJob));
    SignedMsg* m = (SignedMsg*)calloc(1, sizeof(SignedMsg));
    if (!j || !m) abort();
    m->kind = MsgKind::Signed;
    wcscpy_s(m->path, path);
    j->m = m;
    j->keep = keep;
    wcsncpy_s(j->user, user, _TRUNCATE);
    wcsncpy_s(j->word, word, _TRUNCATE);
    if (TrySubmitThreadpoolCallback(SignWork, j, nullptr)) return;
    SecureZeroMemory(j, sizeof *j);
    free(j);
    m->error = ERROR_NOT_ENOUGH_MEMORY;
    PostMsg(m);
}
