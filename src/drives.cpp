// Drives that come and go, and the Recycle Bin.
#include "copy.h"
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <devpkey.h>
#include <cfgmgr32.h>
#include <sddl.h>
#include <shellapi.h>
#include <objbase.h>
#include <bcrypt.h>
#include <stddef.h>
#include <stdio.h>

using namespace haft;

// -------------------------------------------------------------------- drives
static HANDLE OpenVolume(wchar_t letter, DWORD access) {
    wchar_t p[] = {'\\', '\\', '.', '\\', letter, ':', 0};
    return CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}

static bool ReadBus(wchar_t letter, STORAGE_BUS_TYPE& bus) {
    HANDLE h = OpenVolume(letter, 0);
    if (h == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY q{StorageDeviceProperty, PropertyStandardQuery, {}};
    BYTE b[1024] = {};
    DWORD n;
    bool ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, b, sizeof b, &n, nullptr);
    bus = ((STORAGE_DEVICE_DESCRIPTOR*)b)->BusType;
    CloseHandle(h);
    return ok;
}

// Asking costs a little, so the answer is kept until something is plugged in or taken out: 0 unknown, 1 no, 2 yes.
static volatile char s_loose[26];
bool IsLoose(const wchar_t* path) {
    wchar_t c = FoldCase(path[0]);
    if (c < 'a' || c > 'z' || path[1] != ':') return false;
    volatile char& known = s_loose[c - 'a'];
    if (known) return known == 2;
    wchar_t root[] = {c, ':', '\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type < DRIVE_REMOVABLE) return false;      // not there now
    bool loose = type == DRIVE_REMOVABLE || type == DRIVE_CDROM;
    if (type == DRIVE_FIXED) {
        STORAGE_BUS_TYPE bus;
        if (ReadBus(c, bus)) loose = bus == BusTypeUsb || bus == BusType1394 || bus == BusTypeSd || bus == BusTypeMmc;
    }
    known = loose ? 2 : 1;
    return loose;
}

static bool ReadDrive(wchar_t letter, DriveInfo& d) {
    wchar_t root[] = {letter, ':', '\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM) return false;
    ULARGE_INTEGER avail, total, free_all;
    d = {};
    d.letter = letter;
    d.loose = IsLoose(root);
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &free_all)) return d.locked = GetLastError() == (DWORD)FVE_E_LOCKED_VOLUME;
    if (!total.QuadPart) return false;     // an empty card reader, for one
    d.total = total.QuadPart;
    d.free = avail.QuadPart;
    d.used = 1 - (float)((double)free_all.QuadPart / total.QuadPart);
    GetVolumeInformationW(root, d.label, ARRAYSIZE(d.label), nullptr, nullptr, nullptr, nullptr, 0);
    return true;
}

int FixedDrives(DriveInfo (&out)[26]) {
    int n = 0;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        wchar_t root[] = {wchar_t('A' + i), ':', '\\', 0};
        if (mask >> i & 1 && GetDriveTypeW(root) == DRIVE_FIXED && ReadDrive(root[0], out[n])) n++;
    }
    return n;
}

// A server that is off keeps whoever asks waiting for half a minute, so each gets a thread of its own, and nobody waits for that.
static volatile LONG s_asking_net[26];
static ULONGLONG s_asked_net[26];
static void AskSpace(wchar_t letter, bool now) {
    int i = letter - 'A';
    if ((!now && s_asked_net[i] && GetTickCount64() - s_asked_net[i] < 30000) || InterlockedExchange(&s_asking_net[i], 1)) return;
    s_asked_net[i] = GetTickCount64();
    if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE inst, void* ctx) {
        CallbackMayRunLong(inst);
        int i = (int)(INT_PTR)ctx;
        wchar_t root[] = {wchar_t('A' + i), ':', '\\', 0};
        ULARGE_INTEGER avail, total, all;
        bool ok = GetDiskFreeSpaceExW(root, &avail, &total, &all) && total.QuadPart;
        InterlockedExchange(&s_asking_net[i], 0);
        DriveSpaceMsg* m = ok ? (DriveSpaceMsg*)calloc(1, sizeof(DriveSpaceMsg)) : nullptr;
        if (!m) return;
        m->kind = MsgKind::DriveSpace;
        m->letter = root[0];
        m->total = total.QuadPart;
        m->free = avail.QuadPart;
        m->used = 1 - (float)((double)all.QuadPart / total.QuadPart);
        PostMsg(m);
    }, (void*)(INT_PTR)i, nullptr)) s_asking_net[i] = 0;
}

static volatile LONG s_reading, s_changed;
static void CALLBACK DrivesWork(PTP_CALLBACK_INSTANCE inst, void*) {
    CallbackMayRunLong(inst);       // a disk may have to spin up first
    DWORD was;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &was);
    LONG round;
    do {
        round = s_reading;
        DrivesMsg* m = (DrivesMsg*)calloc(1, sizeof(DrivesMsg));
        if (!m) abort();
        m->kind = MsgKind::Drives;
        DWORD mask = GetLogicalDrives(), ask = 0;
        bool changed = InterlockedExchange(&s_changed, 0);
        for (int i = 0; i < 26; i++) {
            DriveInfo& d = m->drives[m->n];
            bool there = mask >> i & 1;
            if (NetDrive(wchar_t('A' + i), there, d)) { m->n++; if (!d.off) ask |= 1u << i; }
            else if (there && ReadDrive(wchar_t('A' + i), d)) m->n++;
        }
        m->clouds = CloudFolders(m->cloud);
        PostMsg(m);
        for (int i = 0; i < 26; i++) if (ask >> i & 1) AskSpace(wchar_t('A' + i), changed);
    } while (InterlockedCompareExchange(&s_reading, 0, round) != round);     // asked again meanwhile
    SetThreadErrorMode(was, nullptr);
}
void ReadDrives(bool changed) {
    if (changed) {
        for (volatile char& c : s_loose) c = 0;
        ForgetNetwork();
        s_changed = 1;
    }
    if (InterlockedIncrement(&s_reading) == 1 && !TrySubmitThreadpoolCallback(DrivesWork, nullptr, nullptr)) s_reading = 0;
}

static bool Control(HANDLE h, DWORD code) { DWORD n; return DeviceIoControl(h, code, nullptr, 0, nullptr, 0, &n, nullptr); }

// The device a volume lives on, as Windows' device tree knows it.
static bool FindDevice(DWORD type, DWORD number, DEVINST& dev) {
    GUID disk = GUID_DEVINTERFACE_DISK;
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, &disk, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) || !len) return false;
    wchar_t* list = (wchar_t*)calloc(len, sizeof(wchar_t));
    bool found = false;
    if (list && !CM_Get_Device_Interface_ListW(&disk, nullptr, list, len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT)) for (wchar_t* p = list; *p && !found; p += wcslen(p) + 1) {
        HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        STORAGE_DEVICE_NUMBER s;
        DWORD n;
        bool same = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &s, sizeof s, &n, nullptr) && s.DeviceType == type && s.DeviceNumber == number;
        CloseHandle(h);
        wchar_t id[MAX_DEVICE_ID_LEN];
        ULONG size = sizeof id;
        DEVPROPTYPE kind;
        found = same && !CM_Get_Device_Interface_PropertyW(p, &DEVPKEY_Device_InstanceId, &kind, (BYTE*)id, &size, 0) && !CM_Locate_DevNodeW(&dev, id, CM_LOCATE_DEVNODE_NORMAL);
    }
    free(list);
    return found;
}

static bool EjectNow(wchar_t letter, bool& busy) {
    wchar_t root[] = {letter, ':', '\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type != DRIVE_CDROM) {
        HANDLE h = OpenVolume(letter, 0);
        STORAGE_DEVICE_NUMBER s{};
        DWORD n;
        bool known = h != INVALID_HANDLE_VALUE && DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &s, sizeof s, &n, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        DEVINST dev, parent;
        if (known && FindDevice(s.DeviceType, s.DeviceNumber, dev) && !CM_Get_Parent(&parent, dev, 0)) {
            // Handles that are just being closed, such as a virus scanner's, go away by themselves.
            for (int i = 0; i < 4; i++) {
                PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
                wchar_t name[MAX_PATH] = {};
                CONFIGRET r = CM_Request_Device_EjectW(parent, &veto, name, ARRAYSIZE(name), 0);
                if (!r && veto == PNP_VetoTypeUnknown) return true;
                busy = veto == PNP_VetoOutstandingOpen || veto == PNP_VetoPendingClose || veto == PNP_VetoWindowsApp || veto == PNP_VetoWindowsService || veto == PNP_VetoDevice;
                if (!busy) break;
                Sleep(250);
            }
            if (type == DRIVE_FIXED || busy) return false;
        }
    }
    STORAGE_BUS_TYPE bus;
    if (type == DRIVE_CDROM && ReadBus(letter, bus) && (bus == BusTypeVirtual || bus == BusTypeFileBackedVirtual)) {
        // A mounted image: Windows lets go of the file as well, which is all that matters here.
        SHELLEXECUTEINFOW x{sizeof x};
        x.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        x.lpVerb = L"eject";
        x.lpFile = root;
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        bool ok = ShellExecuteExW(&x);
        if (SUCCEEDED(co)) CoUninitialize();
        for (int i = 0; ok && i < 30 && GetDriveTypeW(root) != DRIVE_NO_ROOT_DIR; i++) Sleep(100);
        return ok && GetDriveTypeW(root) == DRIVE_NO_ROOT_DIR;
    }
    // A disc, or a card in a reader that stays where it is.
    HANDLE h = OpenVolume(letter, type == DRIVE_CDROM ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool locked = false;
    for (int i = 0; i < 4 && !(locked = Control(h, FSCTL_LOCK_VOLUME)); i++) Sleep(250);
    busy = !locked;
    bool ok = locked && Control(h, FSCTL_DISMOUNT_VOLUME) && Control(h, IOCTL_STORAGE_EJECT_MEDIA);
    CloseHandle(h);
    return ok;
}
static void CALLBACK EjectWork(PTP_CALLBACK_INSTANCE inst, void* ctx) {
    CallbackMayRunLong(inst);
    EjectMsg* m = (EjectMsg*)ctx;
    m->ok = EjectNow(m->letter, m->busy);
    PostMsg(m);
}
void EjectDrive(wchar_t letter) {
    EjectMsg* m = (EjectMsg*)calloc(1, sizeof(EjectMsg));
    if (!m) abort();
    m->kind = MsgKind::Eject;
    m->letter = letter;
    if (!TrySubmitThreadpoolCallback(EjectWork, m, nullptr)) PostMsg(m);
}

// --------------------------------------------------------------- Recycle Bin
// Every drive has a folder per user in \$Recycle.Bin. Something deleted is "$R" and six random characters there, and "$I"
// with the same characters says what it was: a version, the size, the time, and the path.
bool IsBin(const wchar_t* path) { return !Icmp(path, kBin); }

bool BinRecord(const wchar_t* real, wchar_t (&out)[kMaxPath]) {
    const wchar_t* leaf = wcsrchr(real, '\\');
    if (!leaf || Nicmp(leaf, L"\\$R", 3) || Nicmp(real + 1, L":\\$Recycle.Bin\\", 15) || wcslen(real) >= kMaxPath) return false;
    wcscpy_s(out, real);
    out[leaf - real + 2] = 'I';
    return true;
}

static const wchar_t* UserSid();
// What is in the bin of each drive, plus one, or 0 if not known. Finding out takes a while, so that happens afterwards, and
// until then there is thought to be room. Once a bin is full, Windows gets the job, since it makes room by its own rules.
static volatile LONG64 s_used[26];
static ULONGLONG s_asked[26];
void AskBin(wchar_t drive) {
    int i = FoldCase(drive) - 'a';
    ULONGLONG now = GetTickCount64();
    if (i < 0 || i > 25 || (s_asked[i] && now - s_asked[i] < 5 * 60 * 1000)) return;
    s_asked[i] = now;
    TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE inst, void* ctx) {
        CallbackMayRunLong(inst);
        int i = (int)(INT_PTR)ctx;
        wchar_t root[] = {wchar_t('A' + i), ':', '\\', 0};
        SHQUERYRBINFO q{sizeof q};
        if (SUCCEEDED(SHQueryRecycleBinW(root, &q))) InterlockedExchange64(&s_used[i], q.i64Size + 1);
    }, (void*)(INT_PTR)i, nullptr);
}
void* CloudCall(const char* name) {
    static HMODULE dll;
    if (!dll) dll = LoadLibraryExW(L"cldapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return dll ? (void*)GetProcAddress(dll, name) : nullptr;
}
long long CloudRoot(const wchar_t* path) {
    using Ask = HRESULT(WINAPI*)(LPCWSTR, int, void*, DWORD, DWORD*);
    static Ask ask;
    if (!ask) ask = (Ask)CloudCall("CfGetSyncRootInfoByPath");
    LONG64 id = 0;
    DWORD got;
    return ask && SUCCEEDED(ask(path, 0, &id, sizeof id, &got)) ? id : 0;
}
// Windows has a list of them, but not every PC lets everyone read it, and some apps are not in it. So what these apps say
// themselves counts as well, and the marks on what is in the user's own folder, which is where most of them are.
int CloudFolders(wchar_t (&out)[kClouds][260]) {
    int n = 0;
    auto add = [&](const wchar_t* p) {
        size_t len = wcslen(p);
        while (len > 3 && p[len - 1] == '\\') len--;
        if (n >= kClouds || len < 4 || len >= 260 || p[1] != ':') return;
        for (int i = 0; i < n; i++) if (size_t k = wcslen(out[i]); len >= k && !Nicmp(out[i], p, k) && (len == k || p[k] == '\\')) return;       // this one, or within it
        wcsncpy_s(out[n], p, len);
        DWORD a = GetFileAttributesW(out[n]);
        if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) n++;
    };
    auto keys = [&](HKEY at, const wchar_t* path, const wchar_t* sub, const wchar_t* value) {
        HKEY k;
        if (RegOpenKeyExW(at, path, 0, KEY_READ | KEY_WOW64_64KEY, &k)) return;
        wchar_t name[256], p[320], folder[MAX_PATH];
        for (DWORD i = 0, c; c = ARRAYSIZE(name), !RegEnumKeyExW(k, i, name, &c, nullptr, nullptr, nullptr, nullptr); i++) {
            DWORD size = sizeof folder;
            swprintf_s(p, L"%s%s", name, sub);
            if (!RegGetValueW(k, p, value, RRF_RT_REG_SZ, nullptr, folder, &size)) add(folder);
        }
        RegCloseKey(k);
    };
    wchar_t home[MAX_PATH], p[MAX_PATH + 260];
    HKEY google = nullptr;
    RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Google\\DriveFS", 0, KEY_READ, &google);
    DWORD hn = GetEnvironmentVariableW(L"USERPROFILE", home, ARRAYSIZE(home));
    if (hn && hn < ARRAYSIZE(home)) {
        WIN32_FIND_DATAW d;
        swprintf_s(p, L"%s\\*", home);
        HANDLE h = FindFirstFileExW(p, FindExInfoBasic, &d, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                bool synced = d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && (d.dwReserved0 & ~IO_REPARSE_TAG_CLOUD_MASK) == IO_REPARSE_TAG_CLOUD;
                if (!synced && !(google && !wcsncmp(d.cFileName, L"My Drive", 8) && (!d.cFileName[8] || d.cFileName[8] == ' '))) continue;      // Google keeps a full copy in there, or has a drive of its own
                swprintf_s(p, L"%s\\%s", home, d.cFileName);
                add(p);
            } while (FindNextFileW(h, &d));
            FindClose(h);
        }
    }
    if (google) RegCloseKey(google);
    keys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SyncRootManager", L"\\UserSyncRoots", UserSid());
    // Dropbox writes down where its folders are: {"personal": {"path": "C:\\Users\\...", ...}, "business": {...}}
    for (const wchar_t* var : {L"LOCALAPPDATA", L"APPDATA"}) {
        DWORD k = GetEnvironmentVariableW(var, p, MAX_PATH), got = 0;
        if (!k || k >= MAX_PATH) continue;
        wcscat_s(p, L"\\Dropbox\\info.json");
        HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        char text[4096];
        if (!ReadFile(h, text, sizeof text - 1, &got, nullptr)) got = 0;
        CloseHandle(h);
        text[got] = 0;
        for (const char* s = text; (s = strstr(s, "\"path\"")) != nullptr;) {
            s += 6;
            while (*s == ' ' || *s == ':') s++;
            if (*s != '"') continue;
            s++;
            char folder[1024];
            int len = 0;
            for (; *s && *s != '"' && len < 1000; s++) {
                if (*s != '\\') { folder[len++] = *s; continue; }
                if (*++s != 'u') { folder[len++] = *s; if (!*s) break; continue; }
                wchar_t c = 0;
                for (int i = 0; i < 4 && s[1]; i++) { int x = *++s; c = wchar_t(c << 4 | (x <= '9' ? x - '0' : (x | 32) - 'a' + 10)); }
                len += WideCharToMultiByte(CP_UTF8, 0, &c, 1, folder + len, 4, nullptr, nullptr);
            }
            folder[len] = 0;
            if (MultiByteToWideChar(CP_UTF8, 0, folder, -1, p, MAX_PATH)) add(p);
        }
    }
    return n;
}
// Drives that are not this PC's own have no Recycle Bin, and there Windows would delete for good. The exception is a folder of
// the user's that was moved to a server: it gets a bin inside.
static bool BinAbove(const wchar_t* dir) {
    wchar_t p[kMaxPath + 16];
    size_t n = wcslen(dir), least = 2;
    if (dir[0] == '\\') {        // not above \\server\share
        const wchar_t* s = wcschr(dir + 2, '\\');
        s = s ? wcschr(s + 1, '\\') : nullptr;
        least = s ? s - dir : n;
    }
    for (;;) {
        swprintf_s(p, L"%.*s\\$RECYCLE.BIN", (int)n, dir);
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return true;
        if (n <= least) return false;
        while (--n > least && dir[n] != '\\') {}
    }
}
// Windows takes a tenth of a second or more for this. Its settings are respected: a drive can be set to delete at once, and
// has a limit. A folder goes there first and is counted then, so that it is out of the way at once.
BinEnd BinFile(const wchar_t* path, wchar_t (&bin)[kMaxPath], BinRun& run) {
    static const wchar_t kKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\";
    size_t len = wcslen(path);
    wchar_t root[kMaxPath], vol[64], key[200], record[kMaxPath], name[7] = {}, deep[kMaxPath + 8];
    const wchar_t *leaf = wcsrchr(path, '\\'), *dot = leaf ? wcsrchr(leaf, '.') : nullptr;
    if (len >= kMaxPath || !leaf || !leaf[1]) return BinEnd::Windows;
    swprintf_s(deep, L"\\\\?\\%s", path);
    size_t up = leaf - path;
    if (Nicmp(run.folder, path, up) || run.folder[up]) {        // asking takes a while, so once for each folder
        UINT type = path[0] == '\\' ? DRIVE_REMOTE : GetVolumePathNameW(path, root, kMaxPath) ? GetDriveTypeW(root) : DRIVE_UNKNOWN;
        wcsncpy_s(run.folder, path, up);
        if (type != DRIVE_FIXED || wcslen(root) != 3) {
            run.root = 0;
            run.none = (type == DRIVE_REMOTE || type == DRIVE_REMOVABLE) && !BinAbove(run.folder);
        } else {
            if (run.root != root[0]) { run.root = root[0]; run.most = 0; }
            wchar_t dir[kMaxPath];
            swprintf_s(dir, up == 2 ? L"%s\\" : L"%s", run.folder);
            run.cloud = CloudRoot(dir);
        }
    } else if (run.root) swprintf_s(root, L"%c:\\", run.root);
    if (!run.root) return run.none ? BinEnd::Never : BinEnd::Windows;
    WIN32_FIND_DATAW a;
    HANDLE f = FindFirstFileExW(deep, FindExInfoBasic, &a, FindExSearchNameMatch, nullptr, 0);
    if (f == INVALID_HANDLE_VALUE) return BinEnd::Failed;
    FindClose(f);
    bool folder = a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, link = a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && IsReparseTagNameSurrogate(a.dwReserved0);
    if (a.dwFileAttributes & kAway || (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && !link) || (folder && run.cloud)) return BinEnd::Windows;
    if (folder && link) {       // another drive, shown as a folder
        wchar_t at[kMaxPath + 8];
        swprintf_s(at, L"%s\\", path);
        if (GetVolumeNameForVolumeMountPointW(at, vol, ARRAYSIZE(vol))) return BinEnd::Windows;
    }
    if (!run.most) {
        auto number = [&](HKEY at, const wchar_t* value, DWORD& n) { DWORD k = sizeof n; return !RegGetValueW(at, key, value, RRF_RT_REG_DWORD, nullptr, &n, &k); };
        DWORD n = 0, max = 0;
        swprintf_s(key, L"%sPolicies\\Explorer", kKey);
        for (HKEY at : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) if (number(at, L"NoRecycleFiles", n) && n) return BinEnd::Never;
        if (!GetVolumeNameForVolumeMountPointW(root, vol, ARRAYSIZE(vol)) || wcslen(vol) < 48) return BinEnd::Windows;
        swprintf_s(key, L"%sExplorer\\BitBucket\\Volume\\%.38s", kKey, vol + 10);
        if (!number(HKEY_CURRENT_USER, L"NukeOnDelete", n) || !number(HKEY_CURRENT_USER, L"MaxCapacity", max)) return BinEnd::Windows;
        if (n || !max) return BinEnd::Never;
        run.most = (u64)max << 20;
    }
    u64 size = folder || link ? 0 : (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    if (size >= run.most) return BinEnd::Never;
    volatile LONG64& used = s_used[FoldCase(root[0]) - 'a'];
    if (used && used + size >= run.most) return BinEnd::Windows;
    if (folder) dot = nullptr;
    for (int tries = 0; tries < 8; tries++) {
        u32 r[2];
        if (BCryptGenRandom(nullptr, (PUCHAR)r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return BinEnd::Windows;
        u64 x = (u64)r[0] << 32 | r[1];
        for (int i = 0; i < 6; i++, x /= 36) name[i] = L"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[x % 36];
        if (_snwprintf_s(bin, _TRUNCATE, L"%s$Recycle.Bin\\%s\\$R%s%s", root, UserSid(), name, dot ? dot : L"") < 0 || !BinRecord(bin, record)) return BinEnd::Windows;
        HANDLE h = CreateFileW(record, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) { if (GetLastError() == ERROR_FILE_EXISTS) continue; return BinEnd::Windows; }
        struct { u64 version, size; FILETIME when; u32 len; wchar_t path[kMaxPath]; } b;
        static_assert(offsetof(decltype(b), path) == 28);
        b.version = 2;
        b.size = size;
        GetSystemTimeAsFileTime(&b.when);
        b.len = (u32)len + 1;
        wcscpy_s(b.path, path);
        DWORD bytes = DWORD(28 + (len + 1) * sizeof(wchar_t)), did = 0;
        bool ok = WriteFile(h, &b, bytes, &did, nullptr) && did == bytes;
        bool count = folder && !link;       // the size is written once it is known
        if (!count) CloseHandle(h);         // moving something in is faster without an open file there
        DWORD err = 0;
        BinEnd end = ok ? BinEnd::Done : BinEnd::Windows;
        if (ok && !Slide(run.to, deep, bin)) { err = GetLastError(); end = BinEnd::Failed; }
        else if (ok && count) {
            volatile long long total = 0;
            wchar_t there[kMaxPath + 8];
            swprintf_s(there, L"\\\\?\\%s", bin);
            WalkTree(there, {false, nullptr, nullptr, &total});
            size = (u64)total;
            LARGE_INTEGER at{};
            at.QuadPart = 8;
            // Too much after all: back again, unless it can't.
            if ((size >= run.most || (used && used + size >= run.most)) && MoveFileExW(bin, deep, 0)) end = size >= run.most ? BinEnd::Never : BinEnd::Windows;
            else if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN)) WriteFile(h, &size, sizeof size, &did, nullptr);
        }
        if (count) CloseHandle(h);
        if (end == BinEnd::Done) { if (used) InterlockedAdd64(&used, (LONG64)size); return end; }
        DeleteFileW(record);
        SetLastError(err);
        if (err != ERROR_ALREADY_EXISTS) return end;
    }
    return BinEnd::Windows;
}

static const wchar_t* UserSid() {
    static wchar_t sid[128];
    HANDLE t;
    if (!sid[0] && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        BYTE b[256];
        DWORD n;
        LPWSTR s;
        if (GetTokenInformation(t, TokenUser, b, sizeof b, &n) && ConvertSidToStringSidW(((TOKEN_USER*)b)->User.Sid, &s)) { wcscpy_s(sid, s); LocalFree(s); }
        CloseHandle(t);
    }
    return sid;
}

void ListBin(Listing* l) {
    l->bin = l->flat = true;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        wchar_t dir[200], p[300];
        swprintf_s(dir, L"%c:\\", 'A' + i);
        if (!(mask >> i & 1) || GetDriveTypeW(dir) != DRIVE_FIXED) continue;
        swprintf_s(dir, L"%c:\\$Recycle.Bin\\%s\\", 'A' + i, UserSid());
        if (!l->watch && !IsLoose(dir)) {
            HANDLE w = FindFirstChangeNotificationW(dir, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
            l->watch = w == INVALID_HANDLE_VALUE ? nullptr : w;
        }
        // What is there, sorted by name, so that each record finds its file without another look at the disk.
        swprintf_s(p, L"%s$?*", dir);
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileExW(p, FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        struct Item { wchar_t name[64]; DWORD attr, tag; };
        Arr<Item> items, records;
        do {
            Item x{{}, d.dwFileAttributes, d.dwReserved0};
            if (wcslen(d.cFileName) >= ARRAYSIZE(x.name)) continue;
            wcscpy_s(x.name, d.cFileName);
            if (x.name[1] == 'R') items.Push(x);
            if (x.name[1] == 'I') records.Push(x);
        } while (FindNextFileW(h, &d));
        FindClose(h);
        Sort(items.data, items.n, [](const Item& a, const Item& b) { return Icmp(a.name, b.name) < 0; });
        for (Item& r : records) {
            r.name[1] = 'R';
            int lo = 0, hi = items.n;
            while (lo < hi) { int m = (lo + hi) / 2; if (Icmp(items[m].name, r.name) < 0) lo = m + 1; else hi = m; }
            if (lo == items.n || Icmp(items[lo].name, r.name)) continue;
            swprintf_s(p, L"%s%s", dir, r.name);
            p[wcslen(dir) + 1] = 'I';
            struct { u64 version, size, time; union { struct { u32 len; wchar_t text[kMaxPath]; } now; wchar_t old[MAX_PATH]; }; } rec{};
            HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f == INVALID_HANDLE_VALUE) continue;
            DWORD got = 0;
            bool ok = ReadFile(f, &rec, sizeof rec - sizeof(wchar_t), &got, nullptr);      // the last character stays 0
            CloseHandle(f);
            const wchar_t* path = rec.version == 1 ? rec.old : rec.now.text;
            size_t n = rec.version == 1 ? wcsnlen(rec.old, MAX_PATH - 1) : wcsnlen(rec.now.text, kMaxPath - 1);
            if (!ok || got < 28 || (rec.version != 1 && rec.version != 2) || n < 4 || path[1] != ':') continue;
            memset(&d, 0, sizeof d);
            const wchar_t* leaf = path + n;
            while (leaf > path && leaf[-1] != '\\') leaf--;
            int pre = int(leaf - path), len = int(n) - pre;
            if (!len || len >= MAX_PATH) continue;
            memcpy(d.cFileName, leaf, len * sizeof(wchar_t));
            d.dwFileAttributes = items[lo].attr & ~(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
            d.dwReserved0 = items[lo].tag;
            Entry e = MakeEntry(d, pre, len);
            e.size = rec.size;
            e.time = rec.time;
            e.special = false;
            if (e.dir) e.sized = Entry::Sized;
            e.name = (u32)l->names.n;
            memcpy(l->names.Grow((int)n), path, n * sizeof(wchar_t));
            l->real.Push((u32)l->names.n);
            size_t dn = wcslen(dir), rn = wcslen(r.name) + 1;
            memcpy(l->names.Grow((int)dn), dir, dn * sizeof(wchar_t));
            memcpy(l->names.Grow((int)rn), r.name, rn * sizeof(wchar_t));
            l->items.Push(e);
        }
        items.Free();
        records.Free();
    }
}
