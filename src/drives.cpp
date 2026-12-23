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
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &free_all) || !total.QuadPart) return false;     // an empty card reader, for one
    d = {letter, IsLoose(root), {}, total.QuadPart, avail.QuadPart, 1 - (float)((double)free_all.QuadPart / total.QuadPart)};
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

static volatile LONG s_reading;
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
        DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; i++) if (mask >> i & 1 && ReadDrive(wchar_t('A' + i), m->drives[m->n])) m->n++;
        PostMsg(m);
    } while (InterlockedCompareExchange(&s_reading, 0, round) != round);     // asked again meanwhile
    SetThreadErrorMode(was, nullptr);
}
void ReadDrives(bool changed) {
    if (changed) for (volatile char& c : s_loose) c = 0;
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
bool IsBin(const wchar_t* path) { return !_wcsicmp(path, kBin); }

bool BinRecord(const wchar_t* real, wchar_t (&out)[kMaxPath]) {
    const wchar_t* leaf = wcsrchr(real, '\\');
    if (!leaf || _wcsnicmp(leaf, L"\\$R", 3) || _wcsnicmp(real + 1, L":\\$Recycle.Bin\\", 15) || wcslen(real) >= kMaxPath) return false;
    wcscpy_s(out, real);
    out[leaf - real + 2] = 'I';
    return true;
}

static const wchar_t* UserSid();
// Windows takes some ten milliseconds for each file, so ordinary ones are put there here. Its settings are respected: a drive
// can be set to delete at once, and has a limit.
bool BinFile(const wchar_t* path, wchar_t (&bin)[kMaxPath], BinRun& run) {
    static const wchar_t kKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\";
    size_t len = wcslen(path);
    wchar_t root[kMaxPath], vol[64], key[200], record[kMaxPath], name[7] = {};
    const wchar_t *leaf = wcsrchr(path, '\\'), *dot = leaf ? wcsrchr(leaf, '.') : nullptr;
    if (len >= kMaxPath || !leaf || path[0] == '\\') return false;
    size_t up = leaf - path;
    if (_wcsnicmp(run.folder, path, up) || run.folder[up]) {        // asking takes a while, so once for each folder
        if (!GetVolumePathNameW(path, root, kMaxPath) || wcslen(root) != 3 || GetDriveTypeW(root) != DRIVE_FIXED) return false;
        if (run.root != root[0]) { run.root = root[0]; run.room = 0; }
        wcsncpy_s(run.folder, path, up);
    } else swprintf_s(root, L"%c:\\", run.root);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a) || a.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) return false;
    u64 size = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    if (!run.room) {
        auto number = [&](HKEY at, const wchar_t* value, DWORD& n) { DWORD k = sizeof n; return !RegGetValueW(at, key, value, RRF_RT_REG_DWORD, nullptr, &n, &k); };
        DWORD n = 0, max = 0;
        swprintf_s(key, L"%sPolicies\\Explorer", kKey);
        for (HKEY at : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) if (number(at, L"NoRecycleFiles", n) && n) return false;
        if (!GetVolumeNameForVolumeMountPointW(root, vol, ARRAYSIZE(vol)) || wcslen(vol) < 48) return false;
        swprintf_s(key, L"%sExplorer\\BitBucket\\Volume\\%.38s", kKey, vol + 10);
        if (!number(HKEY_CURRENT_USER, L"NukeOnDelete", n) || n || !number(HKEY_CURRENT_USER, L"MaxCapacity", max) || !max) return false;
        run.room = (u64)max << 20;
    }
    if (size >= run.room) return false;
    for (int tries = 0; tries < 8; tries++) {
        u32 r[2];
        if (BCryptGenRandom(nullptr, (PUCHAR)r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
        u64 x = (u64)r[0] << 32 | r[1];
        for (int i = 0; i < 6; i++, x /= 36) name[i] = L"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[x % 36];
        if (_snwprintf_s(bin, _TRUNCATE, L"%s$Recycle.Bin\\%s\\$R%s%s", root, UserSid(), name, dot ? dot : L"") < 0 || !BinRecord(bin, record)) return false;
        HANDLE h = CreateFileW(record, GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) { if (GetLastError() == ERROR_FILE_EXISTS) continue; return false; }
        struct { u64 version, size; FILETIME when; u32 len; wchar_t path[kMaxPath]; } b;
        static_assert(offsetof(decltype(b), path) == 28);
        b.version = 2;
        b.size = size;
        GetSystemTimeAsFileTime(&b.when);
        b.len = (u32)len + 1;
        wcscpy_s(b.path, path);
        DWORD bytes = DWORD(28 + (len + 1) * sizeof(wchar_t)), did = 0;
        bool ok = WriteFile(h, &b, bytes, &did, nullptr) && did == bytes;
        CloseHandle(h);
        if (ok && MoveFileExW(path, bin, 0)) { run.room -= size; return true; }
        DWORD err = GetLastError();
        DeleteFileW(record);
        if (!ok || err != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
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
        Sort(items.data, items.n, [](const Item& a, const Item& b) { return _wcsicmp(a.name, b.name) < 0; });
        for (Item& r : records) {
            r.name[1] = 'R';
            int lo = 0, hi = items.n;
            while (lo < hi) { int m = (lo + hi) / 2; if (_wcsicmp(items[m].name, r.name) < 0) lo = m + 1; else hi = m; }
            if (lo == items.n || _wcsicmp(items[lo].name, r.name)) continue;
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
