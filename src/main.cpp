// Dirk: a split-pane, keyboard-first file manager. Also hosts a million-row table and a component gallery.
#include "archive.h"
#include "copy.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <psapi.h>
#include <share.h>
#include <math.h>
#include <stdio.h>

using namespace haft;

enum class Kind : u8 { Files, Million, Gallery };

struct Group { int first; u64 key; };         // the row it starts at
struct Tab {
    u32 id, gen;
    Kind kind;
    int arc;                        // how much of path names an archive that this is in, or 0
    bool net;                       // path is a server, or the network: the list has its shares, or computers
    bool went;                      // the user has just come here, and is waiting for the list
    wchar_t path[kMaxPath];
    wchar_t title[128];
    Listing* list;
    Arr<int> view;                  // sorted and filtered indices into list->items
    Scroll scroll;
    int cursor, anchor;             // rows in view. The cursor is separate from the marks, as in Norton Commander.
    SortColumn sort;
    bool grouped;                   // under headings, by what it is sorted by
    Arr<Group> groups;              // empty when there are no headings
    bool asc, loading, flat, editing_path;
    int zoom;                       // 0-2 rows, 3+ thumbnails
    int cols;                       // columns in the thumbnail grid, for the arrow keys
    int renaming;                   // row, or -1
    double load_started, changed_at;
    wchar_t filter_text[128];
    TextBuf filter;
    wchar_t reselect[260];          // put the cursor here after loading
    bool rename_new;                // and start renaming it
    Arr<wchar_t*> back, fwd;
    int marked;                     // of those in view
    int unseen;                     // marked, and hidden by the filter
    u64 marked_size;
    HANDLE wait, watch;
    SizeBatch* batch;               // folder sizes being added up, or null
    u32 batch_id;
    wchar_t* size_root;             // the folder they were asked for in
    float sizes_ms;
    wchar_t* trail;                 // the deepest path visited below here, for stepping back into it
    bool search;                    // the filter covers subfolders too
    SearchJob* job;                 // running search, or null
    Query base;                     // what the running or finished search looked for
    u64 scanned;
    bool dupes;                     // the list shows files with equal content below here
    int percent, sets;              // read so far while looking for them; how many sets were found
    u64 waste;                      // what the extra copies take
    bool unsorted;                  // matches have arrived that are not in view yet
    double next_sort;
    Vec2 lasso;                     // marquee start, in content coordinates
    u32 press;                      // the keys that were held when an item was pressed, or kOpened
    bool unmark;                    // and it was marked already, so letting go takes the mark off
};

// How a folder is shown. Changing that in a folder is remembered for it.
struct FolderView { wchar_t* path; int zoom, sort; bool asc, grouped, below; };     // below: subfolders without a view of their own use it too
static Arr<FolderView> g_views;
static FolderView g_normal{nullptr, 0, SortName, true, false, false};               // all other folders
static bool g_views_known;          // the settings come from a version that remembers them

struct Pane { u32 id; Arr<Tab*> tabs; int active; Rect rect; };
struct Place { wchar_t name[64]; wchar_t path[MAX_PATH]; wchar_t icon; float used; u64 free_bytes, total; bool drive, loose, locked, net, off, cloud; wchar_t share[MAX_PATH]; };      // the flags as in DriveInfo. cloud: a folder of OneDrive or the like

static Arr<Pane*> g_panes;          // one, or two side by side
static Pane* g_focus;               // the active one
static float g_split = 0.5f;        // how much of the width the left one gets
static u32 g_next_id = 1;
static Arr<Place> g_places;
static Arr<wchar_t*> g_bookmarks, g_recent, g_closed;
static float g_side_w = 196, g_info_w = 300;
static bool g_side = true, g_info, g_hidden, g_ignored, g_fbar = true, g_perf;     // g_ignored: show what git ignores
static bool g_open_marks = true, g_open_drives = true, g_open_places = true;
static float g_col_w[] = {0, 122, 80, 68};      // the columns after the name, by SortColumn
static bool g_side_keys, g_side_reveal;     // the keyboard is in the sidebar, on this row of it:
static int g_side_at, g_side_sec;
static wchar_t g_side_path[MAX_PATH];
static u64 g_million = 1000000;

static Ui* g_ui;
static wchar_t g_settings[MAX_PATH];     // another file to use, for testing
static bool g_settings_on;
static void SaveSettings(int tries = 1);        // tries: how often if another program has the file, ten milliseconds each
static bool g_txt;                  // a new file: the .txt that was suggested is still there
static wchar_t g_edit_text[kMaxPath];       // shared by path editing, renaming and dialogs: only one is active at a time
static TextBuf g_edit{g_edit_text, kMaxPath};
static PaletteState g_pal;
static Op g_op;
static Arr<wchar_t> g_op_paths;
static int g_op_count;
static int g_ops_running;
static Arr<OpJob*> g_jobs;              // the same operations
static struct {                         // the one being asked about
    OpJob* job; Op op; Turn turn; int n;
    Snag snag;                          // None: names that are taken
    bool erase; long why;
    wchar_t what[90], who[80];
} g_clash;
static Arr<DoneMsg*> g_clashes;         // waiting to be asked about
static Arr<UndoSet*> g_undo, g_redo;    // newest last
static const wchar_t kClipBusy[] = L"Another program is using the clipboard. Try again";
static void PushUndo(Arr<UndoSet*>& to, UndoSet* s);
static void ClearUndo(Arr<UndoSet*>& a);
static wchar_t g_op_title[160], g_op_detail[kMaxPath + 32];

static struct { Pane* from; int index; bool drop; } g_tabdrag;
static struct { Tab* from; wchar_t target[kMaxPath]; Rect hl; bool run; } g_drag;     // from: where files dragged by us come from, or null. run: target is a program
enum class Tool : u8 { None, Rename, Sync, Space };
static Tool g_tool;                 // covers the panes while it is open
static bool g_dropping;             // files are over the window, ours or another program's
static IdList g_skip;               // what to leave out of the Windows menu
static struct { bool folder; int x, y; } g_menu;       // for the Windows menu about to open
static Arr<MenuExt> g_exts;

// Benchmark: dirk.exe --bench results.txt
static wchar_t g_bench[MAX_PATH];
static Arr<float> g_samples;

constexpr Id kCmdPalette = 0xC0117A17E1, kGoTo = 0x601070E1, kContext = 0xC047E871, kConfirm = 0xD1A106E1, kNewFolder = 0xD1A106E3,
             kDropMenu = 0xD409E1, kApps = 0xD1A106FD, kSelectMask = 0xD1A106E5, kMenuExts = 0xD1A106E7, kClash = 0xD1A106E9, kPassword = 0xD1A106EF, kPack = 0xD1A106F1, kPackWord = 0xD1A106F3,
             kNewFile = 0xD1A106F5, kSignIn = 0xD1A106F7, kKeyList = 0xC0117A17F1, kKeyForm = 0xD1A107E1, kOwnForm = 0xD1A107E3, kKeysReset = 0xD1A107E5, kOwnDelete = 0xD1A107E7;
static Id FilterId(const Tab& t) { return 0xF117E40000000ull + t.id * 64; }
static Id RenameId(const Tab& t) { return 0x4E4A3E0000000ull + t.id * 64; }
static Id PathId(const Tab& t) { return 0x9A7400000000ull + t.id * 64; }

template <int N, class... A> static Str Fmt(wchar_t (&buf)[N], const wchar_t* f, A... args) {
    int n = _snwprintf_s(buf, _TRUNCATE, f, args...);
    return {buf, (size_t)(n < 0 ? N - 1 : n)};
}

template <class... A> static void Put(Arr<wchar_t>& out, const wchar_t* f, A... args) {
    wchar_t b[kMaxPath + 64];
    Str s = Fmt(b, f, args...);
    memcpy(out.Grow((int)s.size()), s.data(), s.size() * sizeof(wchar_t));
}

// ------------------------------------------------------------------ commands
enum Cmd : u8 {
    cNone, cPalette, cUndo, cRedo, cRename, cView, cEdit, cCopyRight, cCopyLeft, cMoveRight, cMoveLeft, cCopyTo, cMoveTo, cNewFolder, cNewFile, cDelete, cContext, cWinMenu, cQuit,
    cOtherPane, cSplit, cClosePane, cSwap, cMirror, cOpenOther, cCompare,
    cNewTab, cCloseTab, cReopen, cNextTab, cPrevTab,
    cGoTo, cGoMarks, cGoDrives, cGoPlaces, cPath, cBack, cForward, cUp, cRefresh, cBookmark, cFilter, cSearch,
    cMark, cMarkAll, cInvert, cSameType, cCopy, cCut, cPaste, cCopyPath,
    cOpen, cOpenTab, cExplorer, cTerminal, cProperties,
    cFlat, cSizes, cHidden, cIgnored, cGrid, cBigger, cSmaller, cGroup, cGroupDate, cGroupType, cGroupSize, cSortName, cSortDate, cSortType, cSortSize, cViewBelow, cViewNormal, cViewForget, cSidebar, cFBar, cPerf, cAnim,
    cUiBigger, cUiSmaller, cUiReset, cThemeSystem, cThemeLight, cThemeDark, cThemeMidnight, cThemeEmber, cWinAccent, cMenuExts, cNewWindow, cTabWindow, cWinE, cNotWinE, cNotStandard,
    cBin, cRestore, cEmptyBin, cEject,
    cRenameAll, cSync, cDupes, cMarkExtras, cSpace, cChanged,
    cOpenWith, cChooseApp, cUnpack, cPack,
    cNetwork, cSignIn, cCustomize, cNewOwn,
    cMillion, cGallery, cCount
};
enum : u8 { Always = 0, NotTyping = 1, FilesOnly = 2, InBin = 4, BinOnly = 8, NeedsGit = 16, InArc = 32, InNet = 64 };     // InBin: a FilesOnly command that also works in the Recycle Bin. InArc: in an archive. InNet: in a list of computers or shares
struct CmdInfo { Cmd id; wchar_t icon; const wchar_t* name; const wchar_t* keys; int vk; u32 mods; u8 when; int vk2 = 0; };
static const CmdInfo kCmds[] = {
    {cPalette, icon::Bolt, L"Show all commands", L"F1|Ctrl+Shift+P", VK_F1, 0, Always},
    {cRename, icon::Rename, L"Rename", L"F2", VK_F2, 0, FilesOnly},
    {cView, icon::Eye, L"Toggle inspector", L"Alt+P", 'P', ModAlt, Always},
    {cEdit, icon::Code, L"Edit file", L"Ctrl+E", 'E', ModCtrl, FilesOnly},
    {cCopyRight, icon::Copy, L"Copy to the right pane", L"Ctrl+Right", VK_RIGHT, ModCtrl, NotTyping | FilesOnly | InArc},
    {cCopyLeft, icon::Copy, L"Copy to the left pane", L"Ctrl+Left", VK_LEFT, ModCtrl, NotTyping | FilesOnly | InArc},
    {cMoveRight, icon::Forward, L"Move to the right pane", L"Ctrl+Shift+Right", VK_RIGHT, ModCtrl | ModShift, NotTyping | FilesOnly},
    {cMoveLeft, icon::Back, L"Move to the left pane", L"Ctrl+Shift+Left", VK_LEFT, ModCtrl | ModShift, NotTyping | FilesOnly},
    {cCopyTo, icon::Copy, L"Copy to a folder\u2026", nullptr, 0, 0, FilesOnly | InArc},
    {cMoveTo, icon::Forward, L"Move to a folder\u2026", nullptr, 0, 0, FilesOnly},
    {cNewFolder, icon::NewFolder, L"New folder", L"Ctrl+Shift+N", 'N', ModCtrl | ModShift, FilesOnly},
    {cNewFile, icon::Page, L"New file", L"Ctrl+N", 'N', ModCtrl, FilesOnly},
    {cDelete, icon::Delete, L"Delete to Recycle Bin", L"Del", VK_DELETE, 0, NotTyping | FilesOnly | InBin},
    {cUndo, icon::Undo, L"Undo", L"Ctrl+Z", 'Z', ModCtrl, NotTyping},
    {cRedo, icon::Refresh, L"Redo", L"Ctrl+Y|Ctrl+Shift+Z", 'Y', ModCtrl, NotTyping},
    {cContext, icon::More, L"Item menu", L"F10", VK_F10, 0, FilesOnly | InArc | InBin | InNet, VK_APPS},
    {cWinMenu, icon::More, L"Windows menu", L"Shift+F10", VK_F10, ModShift, FilesOnly, VK_APPS},
    {cQuit, icon::Close, L"Quit", L"Ctrl+Q", 'Q', ModCtrl, Always},
    {cOtherPane, icon::SplitRight, L"Switch pane", L"Tab|F6", VK_TAB, 0, Always},
    {cSplit, icon::SplitRight, L"Open a second pane", L"Ctrl+\\", VK_OEM_5, ModCtrl, Always, VK_OEM_102},
    {cClosePane, icon::Close, L"Close pane", L"Ctrl+Shift+W", 'W', ModCtrl | ModShift, Always},
    {cSwap, icon::Refresh, L"Swap panes", L"Ctrl+U", 'U', ModCtrl, Always},
    {cMirror, icon::Copy, L"Show this folder in other pane", L"Ctrl+Shift+E", 'E', ModCtrl | ModShift, FilesOnly | InArc | InNet},
    {cOpenOther, icon::OpenNew, L"Open folder in other pane", L"Ctrl+Enter", VK_RETURN, ModCtrl, FilesOnly | InArc | InNet},
    {cCompare, icon::Check, L"Compare panes: mark new and changed files", L"Ctrl+M", 'M', ModCtrl, FilesOnly | InArc},
    {cNewTab, icon::Add, L"New tab", L"Ctrl+T", 'T', ModCtrl, Always},
    {cCloseTab, icon::Close, L"Close tab", L"Ctrl+W", 'W', ModCtrl, Always},
    {cReopen, icon::Undo, L"Reopen closed tab", L"Ctrl+Shift+T", 'T', ModCtrl | ModShift, Always},
    {cNextTab, icon::Forward, L"Next tab", L"Ctrl+Tab", VK_TAB, ModCtrl, Always},
    {cPrevTab, icon::Back, L"Previous tab", L"Ctrl+Shift+Tab", VK_TAB, ModCtrl | ModShift, Always},
    {cGoTo, icon::Search, L"Go to folder", L"Ctrl+P", 'P', ModCtrl, Always},
    {cGoMarks, icon::Star, L"Go to the bookmarks", L"Alt+1", '1', ModAlt, Always},
    {cGoDrives, icon::Drive, L"Go to the drives", L"Alt+2", '2', ModAlt, Always},
    {cGoPlaces, icon::Home, L"Go to the places", L"Alt+3", '3', ModAlt, Always},
    {cPath, icon::Rename, L"Edit path", L"Ctrl+L|F4", 'L', ModCtrl, FilesOnly | InArc | InBin | InNet},
    {cBack, icon::Back, L"Back", L"Alt+Left", VK_LEFT, ModAlt, FilesOnly | InArc | InBin | InNet},
    {cForward, icon::Forward, L"Forward", L"Alt+Right", VK_RIGHT, ModAlt, FilesOnly | InArc | InBin | InNet},
    {cUp, icon::Up, L"Up one folder", L"Left|Backspace", VK_UP, ModAlt, FilesOnly | InArc | InNet},
    {cRefresh, icon::Refresh, L"Refresh", L"F5|Ctrl+R", VK_F5, 0, FilesOnly | InArc | InBin | InNet},
    {cBookmark, icon::Star, L"Bookmark this folder", L"Ctrl+D", 'D', ModCtrl, FilesOnly | InArc | InBin | InNet},
    {cFilter, icon::Filter, L"Filter; press again to include subfolders", L"Ctrl+F|F3", 'F', ModCtrl, FilesOnly | InArc | InBin | InNet},
    {cSearch, icon::Search, L"Search subfolders", L"Ctrl+Shift+F", 'F', ModCtrl | ModShift, FilesOnly | InArc},
    {cMark, icon::Check, L"Mark and move down", L"Ins|Space", VK_INSERT, 0, FilesOnly | InArc | InBin | InNet},
    {cMarkAll, icon::Check, L"Mark all", L"Ctrl+A", 'A', ModCtrl, NotTyping | FilesOnly | InArc | InBin | InNet},
    {cInvert, icon::Check, L"Invert marks", L"Ctrl+Shift+A", 'A', ModCtrl | ModShift, NotTyping | FilesOnly | InArc | InBin | InNet, 0},
    {cSameType, icon::Check, L"Mark by pattern", L"Num +", VK_ADD, 0, NotTyping | FilesOnly | InArc | InBin | InNet},
    {cCopy, icon::Copy, L"Copy", L"Ctrl+C", 'C', ModCtrl, NotTyping | FilesOnly | InArc},
    {cCut, icon::Cut, L"Cut", L"Ctrl+X", 'X', ModCtrl, NotTyping | FilesOnly},
    {cPaste, icon::Paste, L"Paste", L"Ctrl+V", 'V', ModCtrl, NotTyping | FilesOnly},
    {cCopyPath, icon::Copy, L"Copy path", L"Ctrl+Shift+C", 'C', ModCtrl | ModShift, FilesOnly | InArc | InBin | InNet},
    {cOpen, icon::Folder, L"Open", L"Enter", 0, 0, FilesOnly | InArc | InNet},
    {cOpenTab, icon::OpenNew, L"Open folder in new tab", L"Ctrl+O", 'O', ModCtrl, FilesOnly | InArc | InNet},
    {cChooseApp, icon::App, L"Open with another app\u2026", nullptr, 0, 0, FilesOnly},
    {cOpenWith, icon::App, L"Open with its app, also what Dirk can show itself", L"Shift+Enter", VK_RETURN, ModShift, NotTyping | FilesOnly | InArc},
    {cUnpack, icon::Zip, L"Unpack into a folder next to it", L"Alt+E", 'E', ModAlt, FilesOnly | InArc},
    {cPack, icon::Zip, L"Pack into a zip file\u2026", L"Alt+C", 'C', ModAlt, FilesOnly},
    {cExplorer, icon::Folder, L"Show in File Explorer", nullptr, 0, 0, FilesOnly},
    {cTerminal, icon::Terminal, L"Open terminal here", L"Alt+T", 'T', ModAlt, FilesOnly},
    {cProperties, icon::Info, L"Properties", L"Alt+Enter", VK_RETURN, ModAlt, FilesOnly},
    {cFlat, icon::Layers, L"Flatten subfolders", L"Ctrl+G", 'G', ModCtrl, FilesOnly | InArc},
    {cSizes, icon::Speed, L"Calculate folder sizes", L"Ctrl+Shift+S", 'S', ModCtrl | ModShift, FilesOnly},
    {cHidden, icon::Eye, L"Show hidden files", L"Ctrl+H", 'H', ModCtrl, Always},
    {cIgnored, icon::Eye, L"Show files ignored by git", L"Ctrl+I", 'I', ModCtrl, NeedsGit},
    {cGrid, icon::Grid, L"Toggle thumbnails", L"Alt+G", 'G', ModAlt, FilesOnly | InArc | InBin | InNet},
    {cBigger, icon::ZoomIn, L"Larger items", L"Ctrl+Up", VK_UP, ModCtrl, FilesOnly | InArc | InBin | InNet},
    {cSmaller, icon::ZoomOut, L"Smaller items", L"Ctrl+Down", VK_DOWN, ModCtrl, FilesOnly | InArc | InBin | InNet},
    {cGroup, icon::Layers, L"Toggle groups, by what the list is sorted by", L"Ctrl+Shift+G", 'G', ModCtrl | ModShift, FilesOnly | InArc | InBin | InNet},
    {cGroupDate, icon::Layers, L"Group by date", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cGroupType, icon::Layers, L"Group by type", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cGroupSize, icon::Layers, L"Group by size", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cSortName, icon::List, L"Sort by name", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cSortDate, icon::List, L"Sort by date", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cSortType, icon::List, L"Sort by type", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cSortSize, icon::List, L"Sort by size", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cViewBelow, icon::Folder, L"Use this view in subfolders too", nullptr, 0, 0, FilesOnly},
    {cViewNormal, icon::Folder, L"Use this view for all other folders", nullptr, 0, 0, FilesOnly},
    {cViewForget, icon::Undo, L"Back to the normal view", nullptr, 0, 0, FilesOnly | InArc | InBin | InNet},
    {cSidebar, icon::Sidebar, L"Toggle sidebar", L"Ctrl+B", 'B', ModCtrl, Always},
    {cFBar, icon::List, L"Toggle shortcut bar", nullptr, 0, 0, Always},
    {cPerf, icon::Speed, L"Toggle performance readout", L"Ctrl+Shift+I", 'I', ModCtrl | ModShift, Always},
    {cAnim, icon::Bolt, L"Toggle animations", nullptr, 0, 0, Always},
    {cUiBigger, icon::FontSize, L"Larger interface", L"Ctrl +", VK_OEM_PLUS, ModCtrl, Always, VK_ADD},
    {cUiSmaller, icon::FontSize, L"Smaller interface", L"Ctrl -", VK_OEM_MINUS, ModCtrl, Always, VK_SUBTRACT},
    {cUiReset, icon::FontSize, L"Reset interface size", L"Ctrl+0", '0', ModCtrl, Always},
    {cThemeSystem, icon::Palette, L"Theme: follow Windows", nullptr, 0, 0, Always},
    {cThemeLight, icon::Palette, L"Theme: Light", nullptr, 0, 0, Always},
    {cThemeDark, icon::Palette, L"Theme: Dark", nullptr, 0, 0, Always},
    {cThemeMidnight, icon::Palette, L"Theme: Midnight", nullptr, 0, 0, Always},
    {cThemeEmber, icon::Palette, L"Theme: Ember", nullptr, 0, 0, Always},
    {cWinAccent, icon::Palette, L"Toggle Windows accent colour", nullptr, 0, 0, Always},
    {cMenuExts, icon::Check, L"Choose what the Windows menu shows", nullptr, 0, 0, FilesOnly},
    {cNewWindow, icon::OpenNew, L"New window", L"Alt+N", 'N', ModAlt, Always},
    {cTabWindow, icon::OpenNew, L"Move this tab to a new window", L"Alt+Shift+N", 'N', ModAlt | ModShift, Always},
    {cWinE, icon::Folder, L"Open Dirk with Win+E", nullptr, 0, 0, Always},
    {cNotWinE, icon::Undo, L"Stop opening Dirk with Win+E", nullptr, 0, 0, Always},
    {cNotStandard, icon::Undo, L"Stop being the default: open folders in File Explorer again", nullptr, 0, 0, Always},
    {cRenameAll, icon::Rename, L"Rename several items", L"Ctrl+Shift+R", 'R', ModCtrl | ModShift, FilesOnly},
    {cSync, icon::Refresh, L"Sync the two panes", L"Ctrl+Shift+M", 'M', ModCtrl | ModShift, FilesOnly},
    {cDupes, icon::Copy, L"Find duplicates in this folder and below", L"Ctrl+Shift+D", 'D', ModCtrl | ModShift, FilesOnly},
    {cSpace, icon::Drive, L"Show what takes up space here", L"Ctrl+Shift+U", 'U', ModCtrl | ModShift, FilesOnly},
    {cChanged, icon::Filter, L"Show only what git sees as changed", nullptr, 0, 0, FilesOnly | NeedsGit},
    {cMarkExtras, icon::Check, L"Mark all duplicates but the oldest", nullptr, 0, 0, FilesOnly},
    {cBin, icon::Delete, L"Open the Recycle Bin", nullptr, 0, 0, Always},
    {cRestore, icon::Undo, L"Restore from the Recycle Bin", L"Enter", 0, 0, BinOnly},
    {cEmptyBin, icon::Delete, L"Empty the Recycle Bin", nullptr, 0, 0, BinOnly},
    {cEject, icon::Eject, L"Eject this drive", nullptr, 0, 0, FilesOnly | InArc},
    {cNetwork, icon::Network, L"Open the network: computers and what they share", nullptr, 0, 0, Always},
    {cSignIn, icon::Lock, L"Sign in to this server\u2026", nullptr, 0, 0, FilesOnly | InNet},
    {cCustomize, icon::Settings, L"Customize hotkeys and commands\u2026", nullptr, 0, 0, Always},
    {cNewOwn, icon::Add, L"New command of your own\u2026", nullptr, 0, 0, Always},
    {cMillion, icon::Speed, L"Open million-row table", nullptr, 0, 0, Always},
    {cGallery, icon::Palette, L"Open component gallery", nullptr, 0, 0, Always},
};
// Other keys for the same.
static const struct { Cmd c; int vk; u32 mods; } kMoreKeys[] = {
    {cPalette, 'P', ModCtrl | ModShift}, {cRedo, 'Z', ModCtrl | ModShift}, {cOtherPane, VK_F6, 0}, {cPath, VK_F4, 0}, {cPath, 'D', ModAlt},
    {cRefresh, 'R', ModCtrl}, {cFilter, VK_F3, 0}, {cInvert, VK_MULTIPLY, 0}};
static void OnRun(Ui& ui, RunMsg* m);
static const CmdInfo* FindCmd(Cmd c) { for (auto& i : kCmds) if (i.id == c) return &i; return kCmds; }
static void Exec(Ui& ui, Cmd c);

// ---------------------------------------------------------------------- keys
// The user can give any command other keys, and add commands. "who" is either: a Cmd, or one of the user's from kOwn on.
constexpr int kMostKeys = 3, kOwn = 1000;
using Keys = Hotkey[kMostKeys];
struct KeySet { Keys k; wchar_t text[112]; };           // text: as shown, with | between them
struct OwnCmd { wchar_t name[kRunName], line[kRunLine]; KeySet keys; RunHow how; bool menu; };
static KeySet* g_keys[cCount];                          // null: the usual ones
static Arr<OwnCmd*> g_own;
static Arr<wchar_t*> g_unknown;                         // keys in the settings for commands that only a newer version has

static bool HasKey(const Keys& k, Hotkey x) { for (Hotkey y : k) if (x.vk && x == y) return true; return false; }
// Those without a line in the table can't be changed: they are what the arrows and so on do in a list.
static void UsualKeys(const CmdInfo& c, Keys& k) {
    int n = 0;
    for (Hotkey& x : k) x = {};
    if (c.vk) k[n++] = {c.vk, c.mods};
    if (c.vk2) k[n++] = {c.vk2, c.mods};
    for (auto& m : kMoreKeys) if (m.c == c.id && n < kMostKeys) k[n++] = {m.vk, m.mods};
}
static void KeysNow(const CmdInfo& c, Keys& k) { if (KeySet* s = g_keys[c.id]) memcpy(k, s->k, sizeof k); else UsualKeys(c, k); }
static void KeysNow(int who, Keys& k) { if (who >= kOwn) memcpy(k, g_own[who - kOwn]->keys.k, sizeof k); else KeysNow(*FindCmd((Cmd)who), k); }
static const wchar_t* NameOf(int who) { return who >= kOwn ? g_own[who - kOwn]->name : FindCmd((Cmd)who)->name; }
static Str KeysOf(const CmdInfo& c) { return g_keys[c.id] ? Str{g_keys[c.id]->text} : c.keys ? Str{c.keys} : Str{}; }
static Str KeysOf(Cmd c) { return KeysOf(*FindCmd(c)); }
static Str FirstKey(Cmd c) { Str s = KeysOf(c); return s.substr(0, Min(s.find(L'|'), s.size())); }

static void SetKeys(int who, const Keys& from) {
    Keys k{}, usual{};
    int n = 0, same = 0;
    for (Hotkey x : from) if (x.vk && !HasKey(k, x)) k[n++] = x;
    KeySet* s;
    if (who >= kOwn) s = &g_own[who - kOwn]->keys;
    else {
        UsualKeys(*FindCmd((Cmd)who), usual);
        for (Hotkey x : usual) if (x.vk) same += HasKey(k, x) ? 1 : 100;
        if (same == n) { free(g_keys[who]); g_keys[who] = nullptr; return; }
        s = g_keys[who] ? g_keys[who] : (KeySet*)malloc(sizeof(KeySet));
        if (!s) abort();
        g_keys[who] = s;
    }
    memcpy(s->k, k, sizeof k);
    s->text[0] = 0;
    auto put = [&](const wchar_t* t) { if (s->text[0]) wcscat_s(s->text, L"|"); wcscat_s(s->text, t); };
    wchar_t b[48];
    for (int i = 0; i < n; i++) put(KeyText(k[i], b).data());
    if (n < 2 && who == cUp) put(L"Left|Backspace");
    if (n < 3 && who == cMark) put(L"Space");
    if (n < 3 && (who == cOpen || who == cRestore)) put(L"Enter");
}
// The first other one that has this key, or cNone.
static int KeyOwner(Hotkey x, int but) {
    Keys k;
    for (const CmdInfo& c : kCmds) if (c.id != but) { KeysNow(c, k); if (HasKey(k, x)) return c.id; }
    for (int i = kOwn; i < kOwn + g_own.n; i++) if (i != but && HasKey(g_own[i - kOwn]->keys.k, x)) return i;
    return cNone;
}
static void DropKey(int who, Hotkey x) {
    Keys k;
    KeysNow(who, k);
    for (Hotkey& y : k) if (y == x) y = {};
    SetKeys(who, k);
}
// Keys that who no longer wants go back to the command that usually has them, if it only lost some.
static void GiveBack(const Keys& free_ones, int who) {
    for (Hotkey x : free_ones) {
        if (!x.vk || KeyOwner(x, -1)) continue;
        for (const CmdInfo& c : kCmds) {
            Keys usual, k;
            UsualKeys(c, usual);
            if (!g_keys[c.id] || c.id == who || !HasKey(usual, x)) continue;
            KeysNow(c, k);
            bool lost = true;
            for (Hotkey y : k) lost &= !y.vk || HasKey(usual, y);
            for (Hotkey& y : k) if (lost && !y.vk) { y = x; break; }
            if (lost) SetKeys(c.id, k);
        }
    }
}
// Each key does one thing, so others lose the ones given here.
static void TakeKeys(int who, const Keys& k) {
    for (Hotkey x : k) if (x.vk) while (int o = KeyOwner(x, who)) DropKey(o, x);
    SetKeys(who, k);
}
static void GiveKeys(int who, const Keys& k) {
    Keys old, gone{};
    KeysNow(who, old);
    TakeKeys(who, k);
    for (int i = 0; i < kMostKeys; i++) if (!HasKey(k, old[i])) gone[i] = old[i];
    GiveBack(gone, who);
}

// Texts say what the usual key is. This puts in the one that the command has now, or its name if it has none.
static const wchar_t* Say(const wchar_t* text) {
    bool any = false;
    for (KeySet* s : g_keys) any |= s != nullptr;
    if (!any) return text;
    static wchar_t ring[4][400];
    static int turn;
    wchar_t* out = ring[turn++ & 3];
    int n = 0;
    auto put = [&](Str s) { for (wchar_t c : s) if (n < (int)ARRAYSIZE(ring[0]) - 1) out[n++] = c; };
    auto part = [](wchar_t c) { return c == '+' || IsCharAlphaNumericW(c); };
    for (const wchar_t* p = text; *p;) {
        const CmdInfo* hit = nullptr;
        size_t len = 0;
        if (p == text || !part(p[-1])) for (const CmdInfo& c : kCmds) {
            if (!g_keys[c.id] || !c.keys || !c.vk || c.id == cUp) continue;
            size_t k = wcscspn(c.keys, L"|");
            if (!wcsncmp(p, c.keys, k) && !part(p[k])) { hit = &c; len = k; }
        }
        if (!hit) { put({p++, 1}); continue; }
        Str key = FirstKey(hit->id);
        bool aside = key.empty() && n > 1 && out[n - 1] == '(' && p[len] == ')';        // "Refresh (F5)" is just "Refresh"
        p += len + aside;
        if (aside) n -= 2;
        else if (key.empty()) { put(L"\u201C"); put(hit->name); put(L"\u201D"); }
        else put(key);
    }
    out[n] = 0;
    return out;
}

// ---------------------------------------------------------------------- tabs
static Tab& Cur(Pane* p = nullptr) { if (!p) p = g_focus; return *p->tabs[p->active]; }
static bool InBinTab(const Tab& t) { return t.kind == Kind::Files && IsBin(t.path); }
static bool IsList(Pane* p) { return p && p->tabs.n && Cur(p).kind == Kind::Files && !InBinTab(Cur(p)); }
static bool IsFiles(Pane* p) { return IsList(p) && !Cur(p).arc && !Cur(p).net; }      // a real folder, which things can be put in
static bool NotHere(const CmdInfo& c, const Tab& t) { return t.kind == Kind::Files && c.when & FilesOnly && ((t.arc && !(c.when & InArc)) || (t.net && !(c.when & InNet))); }
static bool ServerOf(const wchar_t* path, wchar_t (&out)[80]);
static bool g_standard;                 // as last read
static WinE g_win_e;
static bool Allowed(const CmdInfo& c, const Tab& t) {
    if (c.id == cNotStandard) return g_standard;
    if (c.id == cWinE) return g_win_e != WinE::On && g_settings_on;
    if (c.id == cNotWinE) return g_win_e != WinE::Off && g_settings_on;
    bool bin = InBinTab(t);
    if (c.when & BinOnly) return bin;
    if (NotHere(c, t)) return false;
    if (wchar_t server[80]; c.id == cSignIn && !(t.kind == Kind::Files && ServerOf(t.path, server))) return false;
    if (c.when & NeedsGit && !HasGit()) return false;
    if (c.id == cMarkExtras && !t.dupes) return false;
    if (c.id == cEject && !IsLoose(t.path)) return false;
    return !(c.when & FilesOnly) || (t.kind == Kind::Files && (!bin || c.when & InBin));
}
// The list is still that of the folder before, while a slow one is being read. Nothing may act on it: the names would be
// looked for in the new folder, where others may have them.
static bool Stale(const Tab& t) { return t.list && wcscmp(t.list->path, t.path) != 0; }
static Entry* At(Tab& t, int row) { return t.list && row >= 0 && row < t.view.n ? &t.list->items[t.view[row]] : nullptr; }

static Pane* Other() { return g_panes.n < 2 ? nullptr : g_panes[g_panes[0] == g_focus]; }
// Copying and moving to the other pane, whichever side that is on, or to a folder to be asked for.
static Cmd Across(bool move) {
    if (!Other()) return move ? cMoveTo : cCopyTo;
    bool right = g_focus == g_panes[0];
    return move ? right ? cMoveRight : cMoveLeft : right ? cCopyRight : cCopyLeft;
}
static void FollowMoves(const UndoSet& set);
static void SetFocus(Ui& ui, Pane* p) {
    if (!p || p == g_focus) return;
    g_focus = p;
    ui.Focus(0);
}

// What a path is called where there is no room for all of it.
static const wchar_t* LeafOf(const wchar_t* path) {
    const wchar_t* s = wcsrchr(path, L'\\');
    return s && s[1] ? s + 1 : wcscmp(path, kNet) ? path : L"Network";
}
static void SetTitle(Tab& t) {
    if (t.kind == Kind::Million) { wcscpy_s(t.title, L"1,000,000 rows"); return; }
    if (t.kind == Kind::Gallery) { wcscpy_s(t.title, L"Components"); return; }
    wcsncpy_s(t.title, LeafOf(t.path), _TRUNCATE);
}

static void Unwatch(Tab& t) {
    if (t.wait) UnregisterWaitEx(t.wait, nullptr);
    if (t.watch) FindCloseChangeNotification(t.watch);
    t.wait = t.watch = nullptr;
}

// Marks on what the filter hides are kept, but nothing acts on what can't be seen.
static void CountMarks(Tab& t) {
    int all = 0;
    t.marked = 0;
    t.marked_size = 0;
    if (t.list) for (Entry& e : t.list->items) all += e.marked;
    if (all) for (int i : t.view) if (Entry& e = t.list->items[i]; e.marked) { t.marked++; t.marked_size += e.size; }
    t.unseen = all - t.marked;
}

static void ClearMarksOf(Tab& t) { if (t.list) for (Entry& e : t.list->items) e.marked = false; CountMarks(t); }

// Files that are gone leave the list of duplicates, and so does a file whose copies are all gone.
static void CountDupes(Tab& t, bool prune) {
    Listing& l = *t.list;
    u32 top = 0;
    for (Entry& e : l.items) top = Max(top, e.group);
    Arr<int> left;
    memset(left.Grow(top + 1), 0, (top + 1) * sizeof(int));
    int keep = 0;
    for (Entry& e : l.items) {
        wchar_t p[kMaxPath];
        size_t n = wcslen(l.path);
        if (prune && _snwprintf_s(p, _TRUNCATE, L"%s%s%.*s", l.path, n && l.path[n - 1] == '\\' ? L"" : L"\\", (int)e.len, l.names.data + e.name) > 0 &&
            FileAttr(p) == INVALID_FILE_ATTRIBUTES) continue;
        left[e.group]++;
        l.items[keep++] = e;
    }
    l.items.n = keep;
    keep = t.sets = 0;
    t.waste = 0;
    for (Entry& e : l.items) if (left[e.group] > 1) { t.waste += e.size; l.items[keep++] = e; }
    l.items.n = keep;
    for (int i = 0; i < left.n; i++) if (left[i] > 1) t.sets++;
    // One of each stays.
    for (Entry& e : l.items) if (left[e.group] > 1) { t.waste -= e.size; left[e.group] = 0; }
    left.Free();
}

static void EndBatch(Tab& t) { if (t.batch) EndSizes(t.batch); t.batch = nullptr; }

static bool Inside(const wchar_t* root, const wchar_t* path) {
    size_t n = wcslen(root);
    if (n && root[n - 1] == '\\') n--;
    return !Nicmp(root, path, n) && (!path[n] || path[n] == '\\');
}

// Only ever runs on request: the marked folders, or all of them if nothing is marked. Totals of everything below
// are kept, so subfolders show their sizes when opened.
static void SizeFolders(Ui& ui, Tab& t) {
    if (!t.list || (t.list->flat && !t.list->search) || t.loading || t.job) return;
    EndBatch(t);
    FillSizes(*t.list, false);
    Arr<int> items;
    bool marks = false;
    for (int i : t.view) marks |= t.list->items[i].dir && t.list->items[i].marked;
    for (int i : t.view) {
        Entry& e = t.list->items[i];
        if (!e.dir || e.link || (marks && !e.marked)) continue;
        e.sized = Entry::Sizing;
        e.size = 0;
        items.Push(i);
    }
    if (items.n) {
        static u32 id;
        free(t.size_root);
        t.size_root = _wcsdup(t.path);
        t.sizes_ms = 0;
        t.batch_id = ++id;
        t.batch = StartSizes(*t.list, items, id);
    }
    items.Free();
    CountMarks(t);
    ui.Redraw();
}

static void EndJob(Tab& t) { if (t.job) EndSearch(t.job); t.job = nullptr; t.unsorted = false; }

static void Load(Ui& ui, Tab& t) {
    EndJob(t);
    if (t.batch && !Inside(t.size_root, t.path)) EndBatch(t);     // keeps going while you look around below
    t.loading = true;
    t.load_started = ui.time;
    t.changed_at = 0;
    Query q = ParseQuery(t.filter.View());
    if (t.dupes) {
        t.loading = false;
        t.scanned = 0;
        t.percent = 0;
        t.job = StartDupes(t.id, ++t.gen, t.path, g_hidden, g_ignored);
        return;
    }
    if (t.search && !q.Empty() && t.arc) {      // no need to search: the whole list comes at once
        t.scanned = 0;
        LoadListing(t.id, ++t.gen, t.path, true);
        return;
    }
    if (t.search && !q.Empty()) {
        t.loading = false;
        t.scanned = 0;
        t.base = q;
        t.job = StartSearch(t.id, ++t.gen, t.path, q, g_hidden, g_ignored);
        return;
    }
    LoadListing(t.id, ++t.gen, t.path, t.flat, !g_ignored);
}

static float RowH(const Tab& t) { return t.zoom == 0 ? 22.0f : t.zoom == 1 ? 26.0f : 32.0f; }
static constexpr float kTiles[] = {72, 104, 144, 196, 256};
static constexpr int kMaxZoom = 7;
static float TileH(const Tab& t) { return kTiles[t.zoom - 3] + 57; }     // two lines of name and one of size

// Where items are, in content coordinates: rows of one or more, with a heading above each group.
static constexpr float kHead = 30;
static int Cols(const Tab& t) { return t.zoom < 3 ? 1 : Max(1, t.cols); }
static float LineH(const Tab& t) { return t.zoom < 3 ? RowH(t) : TileH(t); }
static int GroupEnd(const Tab& t, int g) { return g + 1 < t.groups.n ? t.groups[g + 1].first : t.view.n; }
static int GroupOf(const Tab& t, int i) {
    int lo = 0, hi = t.groups.n;
    while (hi - lo > 1) { int mid = (lo + hi) / 2; if (t.groups[mid].first <= i) lo = mid; else hi = mid; }
    return lo;
}
static double ItemTop(const Tab& t, int i) {
    int cols = Cols(t);
    double h = LineH(t), y = 0;
    if (!t.groups.n) return i / cols * h;
    int at = GroupOf(t, i);
    for (int g = 0; g < at; g++) y += kHead + (GroupEnd(t, g) - t.groups[g].first + cols - 1) / cols * h;
    return y + kHead + (i - t.groups[at].first) / cols * h;
}
static double ContentH(const Tab& t) { return t.view.n ? ItemTop(t, t.view.n - 1) + LineH(t) : 0; }
// Calls head(group, y) and item(row, column, y) for what is between two heights. y counts from top.
template <class H, class I> static void EachItem(const Tab& t, double top, double bottom, H head, I item) {
    int cols = Cols(t);
    double h = LineH(t), y = 0;
    for (int g = 0; g < Max(1, t.groups.n) && y < bottom; g++) {
        int first = t.groups.n ? t.groups[g].first : 0, end = GroupEnd(t, g);
        if (t.groups.n) {
            if (y + kHead > top) head(g, (float)(y - top));
            y += kHead;
        }
        int rows = (end - first + cols - 1) / cols;
        int from = (int)Clamp((top - y) / h, 0.0, (double)rows), to = (int)Clamp((bottom - y) / h + 1, 0.0, (double)rows);
        for (int i = first + from * cols; i < Min(end, first + to * cols); i++)
            item(i, (i - first) % cols, (float)(y + (i - first) / cols * h - top));
        y += rows * h;
    }
}
// Up or down in the grid, keeping to the column. The rows at the end of a group may be short.
static int StepRows(const Tab& t, int i, int by) {
    int cols = Cols(t);
    if (!t.groups.n) return i + by * cols;
    int g = GroupOf(t, i), row = (i - t.groups[g].first) / cols, col = (i - t.groups[g].first) % cols;
    for (; by; by += by < 0 ? 1 : -1) {
        int last = (GroupEnd(t, g) - t.groups[g].first - 1) / cols;
        if (by > 0) {
            if (row < last) row++;
            else if (g + 1 < t.groups.n) { g++; row = 0; }
            else return t.view.n - 1;
        } else if (row) row--;
        else if (g) { g--; row = (GroupEnd(t, g) - t.groups[g].first - 1) / cols; }
        else return 0;
    }
    return Min(t.groups[g].first + row * cols + col, GroupEnd(t, g) - 1);
}

// The headings. The list is sorted by the same thing, so what belongs together already is.
enum : u64 { gLater, gToday, gYesterday, gWeek, gLastWeek, gMonth, gLastMonth, gYear, gNoDate, gFolders = ~0ull };
static constexpr u64 kSizes[] = {1ull << 30, 100 << 20, 10 << 20, 1 << 20, 100 << 10, 1};
static void MakeGroups(Tab& t, bool filtered) {
    t.groups.Clear();
    if (!t.grouped || t.list->dupes || (filtered && t.sort == SortName)) return;       // then the best matches come first
    constexpr u64 day = 864000000000ull;
    auto num = [](FILETIME f) { return (u64)f.dwHighDateTime << 32 | f.dwLowDateTime; };
    FILETIME utc, local, f;
    SYSTEMTIME s;
    GetSystemTimeAsFileTime(&utc);
    u64 now = num(utc) + LocalShift(num(utc)), today = now / day * day;
    local = {(DWORD)now, DWORD(now >> 32)};
    FileTimeToSystemTime(&local, &s);
    DWORD monday = 0;                   // the first day of the week here, 0 being Monday
    GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK | LOCALE_RETURN_NUMBER, (LPWSTR)&monday, sizeof monday / sizeof(wchar_t));
    u64 week = today - (s.wDayOfWeek + 13 - monday) % 7 * day, month = today - (s.wDay - 1) * day;
    int year = s.wYear;
    FILETIME before{(DWORD)(month - day), (DWORD)((month - day) >> 32)};
    FileTimeToSystemTime(&before, &s);
    u64 from[] = {today + day, today, today - day, week, week - 7 * day, month, month - s.wDay * day};
    for (int i = 0; i < t.view.n; i++) {
        const Entry& e = t.list->items[t.view[i]];
        u64 key = 0;
        if (e.dir) key = gFolders;
        else if (t.sort == SortDate) {
            u64 at = e.time + LocalShift(e.time);
            while (key < ARRAYSIZE(from) && at < from[key]) key++;
            if (!e.time) key = gNoDate;
            else if (key == ARRAYSIZE(from)) {
                f = {(DWORD)at, (DWORD)(at >> 32)};
                if (FileTimeToSystemTime(&f, &s) && s.wYear != year) key = s.wYear;
            }
        } else if (t.sort == SortSize) {
            if (e.vague) key = 100;
            else while (key < ARRAYSIZE(kSizes) && e.size < kSizes[key]) key++;
        } else if (t.sort == SortType) for (wchar_t c : t.list->Ext(e)) key = (key + FoldCase(c) + 1) * 0x9E3779B97F4A7C15ull;
        else {
            Str n = t.list->Name(e).substr(e.tail);
            wchar_t c = n.empty() ? 0 : SortLetter(n[0]);
            key = c >= '0' && c <= '9' ? '0' : IsCharAlphaW(c) ? c : '#';
        }
        if (!t.groups.n || t.groups[t.groups.n - 1].key != key) t.groups.Push({i, key});
    }
}

static void Reveal(Ui& ui, Tab& t) {
    float h = g_focus->rect.H() - 32 - 30 - 25 - (t.zoom < 3 ? 25 : 0);
    if (t.cursor < 0) return;
    double top = ItemTop(t, t.cursor), end = top + LineH(t) + (t.zoom < 3 ? 4 : 12);
    if (t.groups.n && t.cursor - t.groups[GroupOf(t, t.cursor)].first < Cols(t)) top -= kHead;      // with its heading
    ui.ScrollTo(t.scroll, top, end, h);
}

// After the filter changed: decides whether what is there can be narrowed down, or the disk has to be read again.
static void SyncSearch(Ui& ui, Tab& t) {
    bool results = t.list && t.list->search;
    Query q = ParseQuery(t.filter.View());
    if (t.dupes) {                      // here the filter only narrows the list
        if (t.search && !q.Empty()) { t.dupes = false; Load(ui, t); }
        return;
    }
    if (!t.search || q.Empty()) {
        if (t.job || results) Load(ui, t);
        return;
    }
    if (t.arc && results) return;
    if (t.job ? Narrows(q, t.base) : results && !t.list->truncated && Narrows(q, t.base)) return;
    Load(ui, t);
}

// Keeps the cursor on the same item when the order or the filter changes. While a search is adding matches (stay),
// also keeps it in the same place on screen. After typing in the filter it goes to the best match instead.
static void Rebuild(Tab& t, bool stay = false, bool typed = false) {
    if (!t.list) return;
    int item = t.cursor >= 0 && t.cursor < t.view.n ? t.view[t.cursor] : -1;
    int row = t.cursor;
    double top = stay && row > 0 ? ItemTop(t, row) : 0;
    Query q = ParseQuery(t.filter.View());
    BuildView(*t.list, q, g_hidden, g_ignored, t.sort, t.asc, t.view);
    MakeGroups(t, !q.Empty());
    t.renaming = -1;
    t.cursor = t.view.n ? 0 : -1;
    if (stay ? row > 0 : !typed) for (int i = 0; i < t.view.n; i++) if (t.view[i] == item) t.cursor = i;
    if (stay && row > 0 && t.zoom < 3) {
        double by = (t.cursor < 0 ? 0 : ItemTop(t, t.cursor)) - top;
        t.scroll.pos += by;
        t.scroll.target += by;
    }
    t.anchor = t.cursor;
    CountMarks(t);
}

static void ClearHistory(Arr<wchar_t*>& h) { while (h.n) free(h[--h.n]); }
static void Remember(Arr<wchar_t*>& list, const wchar_t* path, int max) {
    for (int i = 0; i < list.n; i++) if (!Icmp(list[i], path)) { free(list[i]); list.Remove(i); break; }
    list.Insert(0, _wcsdup(path));
    if (list.n > max) free(list[--list.n]);
}

// Going up remembers the way down, over any number of levels: each folder gets its old cursor position back, so
// Left, Left, Right, Right ends where it began. Entering any other folder starts a new trail there.
static void FollowTrail(Tab& t, const wchar_t* to) {
    Entry* e = At(t, t.cursor);
    if (e && !t.flat && !t.loading && Inside(to, t.path) && !Inside(t.path, to)) {
        wchar_t item[kMaxPath];
        Str n = t.list->Name(*e);
        size_t len = wcslen(t.path);
        if (len + n.size() + 2 < kMaxPath) {
            Fmt(item, t.path[len - 1] == '\\' ? L"%s%.*s" : L"%s\\%.*s", t.path, (int)n.size(), n.data());
            if (!t.trail || !Inside(item, t.trail)) { free(t.trail); t.trail = _wcsdup(item); }
        }
    }
    if (!t.trail || !Inside(to, t.trail)) { free(t.trail); t.trail = _wcsdup(to); }
}

static bool SameView(const FolderView& a, const FolderView& b) { return a.zoom == b.zoom && a.sort == b.sort && a.asc == b.asc && a.grouped == b.grouped; }
static int FindView(const wchar_t* path) {
    for (int i = 0; i < g_views.n; i++) if (!Icmp(g_views[i].path, path)) return i;
    return -1;
}
// What a folder gets without a view of its own: that of the closest one above it that is meant for subfolders too.
static FolderView ViewAbove(const wchar_t* path) {
    FolderView v = g_normal;
    if (IsBin(path)) { v.sort = SortDate; v.asc = false; }      // what was deleted last comes first
    size_t best = 0;
    for (FolderView& a : g_views) if (a.below && wcslen(a.path) > best && Inside(a.path, path) && Icmp(a.path, path)) { v = a; best = wcslen(a.path); }
    v.below = false;
    return v;
}
static void ForgetView(int i) {
    if (i < 0) return;
    free(g_views[i].path);
    g_views.Remove(i);
}
static void UseView(Tab& t, const FolderView& v) {
    t.zoom = v.zoom;
    t.sort = (SortColumn)v.sort;
    t.asc = v.asc;
    t.grouped = v.grouped;
}
static void UseView(Tab& t) { int i = FindView(t.path); UseView(t, i < 0 ? ViewAbove(t.path) : g_views[i]); }
static bool OwnList(const Tab& t) { return t.kind == Kind::Files && !t.flat && !t.search && !t.dupes; }     // not one of search results and the like
// Tabs that are open follow when what others inherit has changed.
static void ShowViews() { for (Pane* p : g_panes) for (Tab* t : p->tabs) if (OwnList(*t)) { UseView(*t); if (t->renaming < 0) Rebuild(*t); } }
static void RememberView(Tab& t) {
    if (!OwnList(t)) return;
    int i = FindView(t.path);
    FolderView v{nullptr, t.zoom, t.sort, t.asc, t.grouped, i >= 0 && g_views[i].below};
    if (!v.below && SameView(v, ViewAbove(t.path))) ForgetView(i);
    else {
        v.path = _wcsdup(t.path);
        ForgetView(i);
        g_views.Push(v);
        if (g_views.n > 1000) ForgetView(0);
    }

}

static void CloseTool();
static void KnowServers() {
    for (wchar_t* b : g_bookmarks) KnowServer(b);
    for (Place& p : g_places) KnowServer(p.share);
}
static void Go(Ui& ui, Tab& t, const wchar_t* path) {
    wchar_t p[kMaxPath];
    wcsncpy_s(p, path, _TRUNCATE);      // path may point into t
    FollowTrail(t, p);
    ClearMarksOf(t);
    wcscpy_s(t.path, p);
    UseView(t);
    t.net = IsNet(p);
    t.arc = IsBin(p) || t.net ? 0 : ArchiveAt(p, !OnNetwork(p));        // a server may not answer. If the name says so it is taken for one until the list is there
    t.went = true;
    if (t.net && !p[2]) KnowServers();
    t.kind = Kind::Files;
    t.scroll = {};
    t.cursor = t.anchor = -1;
    t.renaming = -1;
    t.flat = t.editing_path = t.search = t.dupes = false;
    CloseTool();
    t.filter.Set({});
    if (ui.IsFocused(FilterId(t))) ui.Focus(0);
    size_t n = wcslen(t.path);
    const wchar_t* next = t.trail + Min(n, wcslen(t.trail));
    if (*next == '\\') next++;
    wcsncpy_s(t.reselect, next, Min(wcscspn(next, L"\\"), ARRAYSIZE(t.reselect) - 1));
    SetTitle(t);
    Remember(g_recent, t.path, 60);
    Load(ui, t);
}
static void Navigate(Ui& ui, Tab& t, const wchar_t* path) {
    if (t.path[0]) t.back.Push(_wcsdup(t.path));
    ClearHistory(t.fwd);
    Go(ui, t, path);
}
static void History(Ui& ui, Tab& t, Arr<wchar_t*>& from, Arr<wchar_t*>& to) {
    if (!from.n) return;
    wchar_t* p = from[--from.n];
    to.Push(_wcsdup(t.path));
    Go(ui, t, p);
    t.went = false;
    free(p);
}
static bool ParentOf(const wchar_t* path, wchar_t (&out)[kMaxPath]) {
    if (IsNet(path)) { wcscpy_s(out, kNet); return path[2]; }        // all computers are above each server
    wcscpy_s(out, path);
    size_t n = wcslen(out);
    if (n <= 3) return false;
    if (out[n - 1] == '\\') out[--n] = 0;
    wchar_t* s = wcsrchr(out, L'\\');
    if (!s || s == out) return false;
    s[s == out + 2 ? 1 : 0] = 0;        // keep the slash in "C:\"
    return true;
}
static bool LeaveDupes(Ui& ui, Tab& t) {
    if (!t.dupes) return false;
    t.dupes = false;
    t.filter.Set({});
    ClearMarksOf(t);
    Load(ui, t);
    return true;
}
static void GoUp(Ui& ui, Tab& t) {
    if (LeaveDupes(ui, t)) return;
    if (t.search) {                     // out of the results first
        t.search = false;
        t.filter.Set({});
        SyncSearch(ui, t);
        return;
    }
    wchar_t up[kMaxPath];
    if (ParentOf(t.path, up)) Navigate(ui, t, up);
}

static Tab& NewTab(Ui& ui, Pane* pane, Kind kind, const wchar_t* path, int at = -1) {
    Tab* t = (Tab*)calloc(1, sizeof(Tab));
    if (!t) abort();
    t->id = g_next_id++;
    t->kind = kind;
    t->asc = true;
    t->cursor = t->anchor = t->renaming = -1;
    t->filter.data = t->filter_text;
    t->filter.cap = ARRAYSIZE(t->filter_text);
    if (at < 0) at = pane->tabs.n;
    pane->tabs.Insert(at, t);
    pane->active = at;
    if (kind == Kind::Files) Go(ui, *t, path);
    SetTitle(*t);
    ui.Redraw();
    return *t;
}

static void CloseTab(Ui& ui, Pane* p, int i) {
    Tab* t = p->tabs[i];
    if (t->kind == Kind::Files) Remember(g_closed, t->path, 20);
    Unwatch(*t);
    EndBatch(*t);
    EndJob(*t);
    free(t->size_root);
    free(t->trail);
    FreeMsg(t->list);
    t->view.Free();
    t->groups.Free();
    ClearHistory(t->back);
    ClearHistory(t->fwd);
    t->back.Free();
    t->fwd.Free();
    if (g_drag.from == t) g_drag = {};
    free(t);
    p->tabs.Remove(i);
    if (p->active > i || p->active == p->tabs.n) p->active = Max(0, p->active - 1);
    ui.Redraw();
}

// --------------------------------------------------------------------- panes
static Pane* NewPane(bool before = false) {
    Pane* p = (Pane*)calloc(1, sizeof(Pane));
    if (!p) abort();
    p->id = g_next_id++;
    g_panes.Insert(before ? 0 : g_panes.n, p);
    return p;
}
// Removes a pane whose last tab was closed; the other one takes over the space.
static void PrunePanes(Ui& ui) {
    for (int i = g_panes.n; i--;) {
        Pane* p = g_panes[i];
        if (p->tabs.n) continue;
        if (g_panes.n == 1) { ui.Quit(); return; }
        g_panes.Remove(i);
        if (g_focus == p) g_focus = g_panes[0];
        p->tabs.Free();
        free(p);
        g_split = 0.5f;
        ui.Redraw();
    }
}

// ------------------------------------------------------------------ messages
static void CALLBACK OnChange(void* ctx, BOOLEAN) {
    ChangedMsg* m = (ChangedMsg*)calloc(1, sizeof(ChangedMsg));
    if (!m) return;
    m->kind = MsgKind::Changed;
    m->tab = (u32)(ULONG_PTR)ctx;
    PostMsg(m);
}

static Tab* FindTab(u32 id) {
    for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->id == id) return t;
    return nullptr;
}

static u64 HashName(Str s) {
    u64 h = 0xcbf29ce484222325ull;
    for (wchar_t c : s) h = (h ^ FoldCase(c)) * 0x100000001b3ull;
    return h;
}

// Where an item really is: for something in the Recycle Bin, not the path it is shown with.
static void RealPath(const Listing& l, const Entry& e, wchar_t (&out)[kMaxPath]) {
    if (l.bin) wcscpy_s(out, l.names.data + l.real[int(&e - l.items.data)]);
    else {
        size_t n = wcslen(l.path);
        Str name = l.Name(e);
        _snwprintf_s(out, _TRUNCATE, L"%s%s%.*s", l.path, n && l.path[n - 1] == '\\' ? L"" : L"\\", (int)name.size(), name.data());
    }
}
// The same path may be in the bin several times.
static u64 HashItem(const Listing& l, const Entry& e) { return HashName(l.bin ? Str{l.names.data + l.real[int(&e - l.items.data)]} : l.Name(e)); }

static bool HasHash(const Arr<u64>& sorted, u64 h) {
    int lo = 0, hi = sorted.n;
    while (lo < hi) { int m = (lo + hi) / 2; if (sorted[m] < h) lo = m + 1; else hi = m; }
    return lo < sorted.n && sorted[lo] == h;
}

static Listing* g_go_list;          // folder being completed in the Go to palette
static wchar_t g_go_dir[kMaxPath];
static u32 g_go_gen;
static double g_go_since;           // when it was asked for
static PreviewMsg* g_preview;
static u32 g_preview_gen;
static u64 g_preview_key;
static Scroll g_preview_scroll;
static Listing* g_peek;             // folder shown in the inspector
static Arr<int> g_peek_view, g_go_view;

static Arr<GitMsg*> g_git;          // the latest answer for each repository, newest last
static const GitMsg* GitOf(const wchar_t* path) {
    const GitMsg* best = nullptr;   // the innermost
    for (GitMsg* m : g_git) if (Inside(m->root, path) && (!best || wcslen(m->root) > wcslen(best->root))) best = m;
    return best;
}
static void MarkGit(Listing& l, int from = 0) {
    const GitMsg* m = GitOf(l.path);
    size_t top = m ? wcslen(m->root) : 0;
    u64 base = 0;
    bool in_new = false;
    if (m) {
        // The way from the top of the repository to here. All of a new folder is new.
        const wchar_t* p = l.path + top;
        while (*p == '\\') p++;
        while (*p) {
            const wchar_t* e = p;
            while (*e && *e != '\\') e++;
            base = GitKey(base, {p, size_t(e - p)});
            in_new |= GitLookup(*m, base) == GitNew;
            base = GitKey(base, L"\\");
            for (p = e; *p == '\\';) p++;
        }
    }
    for (int i = from; i < l.items.n; i++) {
        Entry& e = l.items[i];
        e.git = GitNone;
        if (!m || !m->changes || e.ignored) continue;
        if (in_new) { e.git = GitNew; continue; }
        Str n = l.Name(e);
        u64 h = base;
        for (size_t a = 0; a < n.size();) {
            size_t b = a;
            while (b < n.size() && n[b] != '\\') b++;
            h = GitKey(h, n.substr(a, b - a));
            GitState g = GitLookup(*m, h);
            if (g == GitNew || b == n.size()) { e.git = g; break; }
            h = GitKey(h, L"\\");
            a = b + 1;
        }
    }
}
static void OnGit(Ui& ui, GitMsg* m) {
    for (int i = 0; i < g_git.n; i++) if (!Icmp(g_git[i]->root, m->root)) { FreeMsg(g_git[i]); g_git.Remove(i); break; }
    if (g_git.n > 7) { FreeMsg(g_git[0]); g_git.Remove(0); }
    g_git.Push(m);
    for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->list && t->kind == Kind::Files && !t->list->bin && Inside(m->root, t->path)) {
        MarkGit(*t->list);
        if (WantsGit(ParseQuery(t->filter.View())) && t->renaming < 0) Rebuild(*t);
    }
    ui.Redraw();
}
// Tells the backend which folders are open, whenever that changes.
static void WatchFolders(bool again = false) {
    static u64 seen, seen_all;
    const wchar_t *shown[2], *all[64];
    int n = 0, an = 0;
    u64 now = 1, now_all = 1;
    for (Pane* p : g_panes) for (Tab* t : p->tabs) {
        if (t->kind != Kind::Files || t->arc || t->net || IsBin(t->path)) continue;
        if (an < 64) { all[an++] = t->path; now_all = now_all * 31 + HashName(t->path); }
        if (t == &Cur(p) && n < 2) { shown[n++] = t->path; now = now * 31 + HashName(t->path); }
    }
    if (now_all != seen_all) KeepCaches(all, an);
    if (now != seen || again) GitShow(shown, n, again);
    seen = now;
    seen_all = now_all;
}

// Opens a file with its app. Where there is none, our own list asks for one instead of Windows.
static Arr<AppName> g_apps;
static wchar_t g_app_for[kMaxPath];
static void ChooseApp(Ui& ui, const wchar_t* path) {
    wcscpy_s(g_app_for, path);
    ListApps(path, g_apps);
    if (g_apps.n) ui.OpenPalette(kApps, g_pal);
    else ui.Toast(L"No app is set up to open this file", icon::Info);
}
// Programs of Windows by their full path: a bare name would be looked for in the folder that is shown first.
static const wchar_t* WindowsProgram(const wchar_t* name) {
    static wchar_t p[MAX_PATH];
    UINT n = GetSystemWindowsDirectoryW(p, MAX_PATH - 64);
    if (!n || n > MAX_PATH - 64) return name;
    wcscat_s(p, L"\\");
    wcscat_s(p, name);
    return p;
}
// Without Windows' own message if it fails.
static bool Start(Ui& ui, const wchar_t* verb, const wchar_t* file, const wchar_t* args, const wchar_t* dir) {
    SHELLEXECUTEINFOW x{sizeof x};
    x.fMask = SEE_MASK_FLAG_NO_UI;
    x.hwnd = ui.hwnd;
    x.lpVerb = verb;
    x.lpFile = file;
    x.lpParameters = args;
    x.lpDirectory = dir;
    x.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&x);
}
static bool Launch(Ui& ui, const wchar_t* file, const wchar_t* dir) {
    if (FileAttr(file) == INVALID_FILE_ATTRIBUTES) { ui.Toast(L"It is no longer there", icon::Info); return false; }
    if (!HasApp(file)) { ChooseApp(ui, file); return false; }
    if (Start(ui, nullptr, file, nullptr, dir)) return true;
    long err = (long)GetLastError();
    if (err == ERROR_NO_ASSOCIATION) { ChooseApp(ui, file); return false; }
    wchar_t b[200], why[200];
    Str r = Reason(err, why);
    if (err != ERROR_CANCELLED) ui.Toast(Fmt(b, L"Windows could not open it. %.*s", Min((int)r.size(), 140), r.data()), icon::Info);
    return false;
}

// Asks for the password of an archive, and then goes on with what needed it.
enum class After : u8 { Nothing, List, Op, Open };
static struct { bool wanted, open, wrong; After then; wchar_t archive[kMaxPath], path[kMaxPath]; OpJob* job; } g_word;
static wchar_t g_word_text[256];
static TextBuf g_word_buf{g_word_text, 256};
static u32 g_unlocked;              // counts passwords, so that pictures that could not be had are tried again
static void DropJob(OpJob* job) {
    g_ops_running--;
    for (int i = 0; i < g_jobs.n; i++) if (g_jobs[i] == job) { g_jobs.Remove(i); break; }
    EndOp(job);
}
static void AskWord(Ui& ui, const wchar_t* archive, bool wrong, After then, const wchar_t* path = nullptr, OpJob* job = nullptr) {
    if (g_word.wanted && g_word.job) DropJob(g_word.job);
    bool open = g_word.wanted && g_word.open;
    g_word = {};
    g_word.wanted = true;
    g_word.open = open;
    g_word.wrong = wrong;
    g_word.then = then;
    g_word.job = job;
    wcsncpy_s(g_word.archive, archive, _TRUNCATE);
    if (path) wcsncpy_s(g_word.path, path, _TRUNCATE);
    ui.Redraw();
}
static const wchar_t* ArcText(ArcError e) {
    switch (e) {
    case ArcError::Missing: return L"It is no longer there";
    case ArcError::NotOne: return L"This is not an archive that can be read here";
    case ArcError::Password: return L"It needs a password";
    case ArcError::Wrong: return L"The password doesn't fit";
    case ArcError::NoCrypt: return L"It has a password, which only works for zip and 7z here";
    case ArcError::Damaged: return L"The archive is damaged";
    case ArcError::Odd: return L"It is packed in a way that can't be read here";
    case ArcError::Full: return L"There isn't enough room for it";
    case ArcError::Write: return L"That folder can't be written to";
    case ArcError::Taken: return L"Something with that name already exists";
    case ArcError::Empty: return L"None of it could be read";
    default: return L"Stopped";
    }
}
// Files from an archive for another program, which waits for them.
constexpr u64 kMaxHanded = 1ull << 30;
static bool Fetch(Ui& ui, Arr<wchar_t>& paths) {
    wchar_t locked[kMaxPath];
    int files;
    u64 size = PackedSize(paths.data, locked, files);
    if (locked[0]) { AskWord(ui, locked, false, After::Nothing); return false; }
    if (size > kMaxHanded) { ui.Toast(L"That is a lot to hand over at once. Copy it to a folder first", icon::Info); return false; }
    Arr<wchar_t> outs;
    ArcError e = UnpackTemp(paths.data, outs, locked);
    if (e != ArcError::None) {
        if (e == ArcError::Password || e == ArcError::Wrong) AskWord(ui, locked, e == ArcError::Wrong, After::Nothing);
        else ui.Toast(ArcText(e), icon::Info);
        outs.Free();
        return false;
    }
    paths.Free();
    paths = outs;
    return true;
}

static void OnPacked(Ui& ui, PackedMsg* m) {
    ArcError e = (ArcError)m->arc;
    if (e == ArcError::Password || e == ArcError::Wrong) { AskWord(ui, m->locked, e == ArcError::Wrong, After::Open, m->path); return; }
    if (e != ArcError::None) { ui.Toast(ArcText(e), icon::Info); return; }
    SetFileAttributesW(m->file, FILE_ATTRIBUTE_READONLY);       // so that nobody saves to it and thinks that it is kept
    if (Launch(ui, m->file, nullptr)) ui.Toast(L"Opened a copy. Changes to it don't go back into the archive", icon::Info);
}

// The server that a path leads to, also through a drive with a letter. False if it isn't on the network.
static const Place* DriveOf(const wchar_t* path) {
    if (path[0] && path[1] == ':') for (Place& p : g_places) if (p.drive && FoldCase(p.path[0]) == FoldCase(path[0])) return &p;
    return nullptr;
}
static bool ServerOf(const wchar_t* path, wchar_t (&out)[80]) {
    if (const Place* p = DriveOf(path)) path = p->share;
    if (path[0] != '\\' || path[1] != '\\' || !path[2]) return false;
    Fmt(out, L"%.*s", (int)Min(wcscspn(path + 2, L"\\"), (size_t)79), path + 2);
    return true;
}
static bool SameServer(const wchar_t* a, const wchar_t* b) {
    wchar_t x[80], y[80];
    return ServerOf(a, x) && ServerOf(b, y) && !Icmp(x, y);
}
// Whether it is a server, one of its shares or a whole drive. There, not being let in means that a name is missing. Further
// down it is more likely that this folder is not for this user.
static bool AtTop(const wchar_t* path) { size_t n = wcslen(path); return IsNet(path) || TopLength(path, n) == n; }

// Signing in. The password is only ever tried once: servers lock accounts after a few wrong ones.
static struct { bool wanted, open, tried, busy; unsigned long why; wchar_t path[kMaxPath]; } g_sign;      // busy: waiting for the answer about path
static wchar_t g_user_text[256];
static TextBuf g_user{g_user_text, 256};
static bool g_sign_keep;
static void AskSign(Ui& ui, const wchar_t* path, unsigned long why, bool tried) {
    if (g_sign.busy || g_sign.open) return;
    g_sign.wanted = true;
    g_sign.tried = tried;
    g_sign.why = why;
    wcscpy_s(g_sign.path, path);
    ui.Redraw();
}
static void OnSigned(Ui& ui, SignedMsg* m) {
    wchar_t s[80], b[200], why[200];
    g_sign.busy = false;
    ServerOf(m->path, s);
    NetWhy w = WhyNet(m->error);
    if (!m->error) {
        ui.Toast(m->forgot ? L"Signed in, but Windows is not allowed to remember it here" : Fmt(b, L"Signed in to %s", s), m->forgot ? icon::Info : icon::Check);
        ReadDrives(true);
    }
    else if ((w == NetWhy::SignIn || w == NetWhy::Conflict) && SameServer(m->path, Cur().path)) AskSign(ui, m->path, m->error, true);
    else {
        Str r = Reason((long)m->error, why);
        ui.Toast(Fmt(b, L"Could not sign in to %s. %.*s", s, Min((int)r.size(), 100), r.data()), icon::Info);
    }
    for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->kind == Kind::Files && SameServer(m->path, t->path)) Load(ui, *t);
}
static Str SignText(const wchar_t* server, wchar_t (&b)[200]) {
    switch (g_sign.why) {
    case 0: return L"With a name that this server knows.";
    case ERROR_ACCESS_DENIED: case ERROR_NETWORK_ACCESS_DENIED: return g_sign.tried ? L"It knows that name, but gives it no access here. Another one may have it." : L"The name you use now has no access here. Type one that has.";
    case ERROR_SMB_GUEST_LOGON_BLOCKED: return L"It lets anyone in, which Windows doesn't allow any more. Type a name it knows.";
    case ERROR_LOGON_FAILURE: case ERROR_INVALID_PASSWORD: case ERROR_BAD_USERNAME: case ERROR_NO_SUCH_USER:
        return g_sign.tried ? Fmt(b, L"Wrong name or password. For an account of the server itself, type %.30s\\name.", server) : Str{L"It doesn't know your name or password. Type one that it does."};
    case ERROR_ACCOUNT_RESTRICTION: return L"Accounts without a password can't be used over a network.";
    case ERROR_PASSWORD_EXPIRED: case ERROR_PASSWORD_MUST_CHANGE: return L"The password of that account has expired. It has to be changed first.";
    case ERROR_ACCOUNT_DISABLED: case ERROR_ACCOUNT_EXPIRED: return L"That account is turned off.";
    case ERROR_ACCOUNT_LOCKED_OUT: return L"That account is locked for a while, after too many wrong passwords.";
    case ERROR_NO_LOGON_SERVERS: return L"Nobody could check that name. Is this PC on the network of your company?";
    case ERROR_SESSION_CREDENTIAL_CONFLICT: return L"Windows uses another name there now. Close what is open from it, then try again.";
    }
    Str r = Reason((long)g_sign.why, b);
    return r;
}

static void OnListing(Ui& ui, Listing* l) {
    if (!l->tab) {
        Listing*& slot = l->gen & 0x80000000 ? g_peek : g_go_list;
        u32 want = l->gen & 0x80000000 ? (g_preview_gen | 0x80000000) : g_go_gen;
        if (l->gen != want) { FreeMsg(l); return; }
        FreeMsg(slot);
        slot = l;
        BuildView(*l, ParseQuery({}), g_hidden, true, SortName, true, l == g_peek ? g_peek_view : g_go_view);
        return;
    }
    Tab* t = FindTab(l->tab);
    if (!t || t->gen != l->gen) { FreeMsg(l); return; }
    if (wchar_t up[kMaxPath]; l->file && ParentOf(l->path, up)) {       // someone typed the path of a file: show where it is
        for (int i = g_recent.n; i--;) if (!Icmp(g_recent[i], l->path)) { free(g_recent[i]); g_recent.Remove(i); }
        FreeMsg(l);
        Go(ui, *t, up);
        return;
    }
    // A reload of the same folder keeps the marks, the cursor and the scroll position.
    Arr<u64> marks;
    u64 at = 0;
    int row = t->cursor;
    bool same = t->list && !wcscmp(t->list->path, l->path) && t->list->flat == l->flat;
    if (same && l->more && t->list->items.n) {      // those found the last time stay until the new list is complete
        t->list->more = true;
        t->loading = false;
        FreeMsg(l);
        return;
    }
    if (same) {
        for (Entry& e : t->list->items) if (e.marked) marks.Push(HashItem(*t->list, e));
        if (Entry* e = At(*t, t->cursor)) at = HashItem(*t->list, *e);
    }
    Sort(marks.data, marks.n, [](auto a, auto b) { return a < b; });
    if (marks.n) for (Entry& e : l->items) e.marked = HasHash(marks, HashItem(*l, e)) && (g_ignored || !e.ignored);
    marks.Free();
    if (!l->flat) FillSizes(*l, t->batch != nullptr);
    if (!l->bin && !l->archive && l->net == NetList::No) MarkGit(*l);
    t->arc = l->at;
    if (!l->error) {
        KnowServer(l->path);
        if (const Place* p = DriveOf(l->path); p && p->off) ReadDrives(true);     // Windows has connected it for us
    }
    else if (t == &Cur() && t->went && WhyNet(l->error) == NetWhy::SignIn && AtTop(l->path)) AskSign(ui, l->path, l->error, false);
    t->went = false;
    if (l->archive && t->search) { l->search = true; t->scanned = l->items.n; }
    if (t == &Cur() && ((ArcError)l->arc == ArcError::Wrong || ((ArcError)l->arc == ArcError::Password && !same))) AskWord(ui, l->locked.data, (ArcError)l->arc == ArcError::Wrong, After::List);
    if (same) WatchFolders(true);
    FreeMsg(t->list);
    t->list = l;
    t->loading = false;
    t->cursor = -1;
    int renaming = t->renaming;
    Rebuild(*t);
    if (same) t->cursor = Clamp(row, t->view.n ? 0 : -1, t->view.n - 1);
    bool found = false;
    if (at || t->reselect[0]) for (int i = 0; i < t->view.n; i++) {
        Str n = l->Name(l->items[t->view[i]]);
        if (t->reselect[0] ? n.size() == wcslen(t->reselect) && !Nicmp(n.data(), t->reselect, n.size()) : HashItem(*l, l->items[t->view[i]]) == at) { t->cursor = i; found = true; break; }
    }
    if (same && renaming >= 0) t->renaming = t->cursor;
    t->anchor = t->cursor;
    if (t->reselect[0]) {
        if (t->cursor > 0) for (Pane* p : g_panes) if (&Cur(p) == t) { Pane* f = g_focus; g_focus = p; Reveal(ui, *t); g_focus = f; t->scroll.pos = t->scroll.target; }
        if (t->rename_new && found) Exec(ui, cRename);
        t->reselect[0] = 0;
    }
    t->rename_new = false;
    Unwatch(*t);
    if (l->watch) {
        t->watch = l->watch;
        l->watch = nullptr;
        RegisterWaitForSingleObject(&t->wait, t->watch, OnChange, (void*)(ULONG_PTR)t->id, INFINITE, WT_EXECUTEONLYONCE);
    }
}

static void OnSearch(Ui& ui, SearchMsg* m) {
    Tab* t = FindTab(m->tab);
    if (!t || !t->job || t->gen != m->gen) return;
    if (!t->list || t->list->gen != m->gen) {       // the first message replaces what was there
        Listing* l = (Listing*)calloc(1, sizeof(Listing));
        if (!l) abort();
        l->kind = MsgKind::Listing;
        l->tab = t->id;
        l->gen = m->gen;
        l->flat = true;
        l->dupes = t->dupes;
        l->search = !t->dupes;
        wcscpy_s(l->path, t->path);
        Unwatch(*t);
        FreeMsg(t->list);
        t->list = l;
        t->view.Clear();
        t->groups.Clear();
        t->cursor = t->anchor = t->renaming = -1;
        t->next_sort = 0;
        CountMarks(*t);
    }
    Listing& l = *t->list;
    if (m->items.n) {
        u32 base = (u32)l.names.n;
        for (Entry& e : m->items) e.name += base;
        memcpy(l.names.Grow(m->names.n), m->names.data, m->names.n * sizeof(wchar_t));
        memcpy(l.items.Grow(m->items.n), m->items.data, m->items.n * sizeof(Entry));
        MarkGit(l, l.items.n - m->items.n);
        t->unsorted = true;
    }
    t->scanned = m->scanned;
    t->percent = m->percent;
    l.ms = m->ms;
    if (!m->done) return;
    EndSearch(t->job);
    t->job = nullptr;
    l.truncated = m->truncated;
    l.skipped = m->skipped;
    if (l.dupes) CountDupes(*t, false);
    FillSizes(l, false);
    t->unsorted = true;
    t->next_sort = 0;
    // Too many matches for the first letters typed: look again with all of them.
    Query q = ParseQuery(t->filter.View());
    if (l.truncated && !Narrows(t->base, q)) SyncSearch(ui, *t);
}

static void SetDrives(const DriveInfo* d, int n);
static void SetClouds(const wchar_t (*paths)[260], int n);
static u32 DriveMask() { u32 m = 0; for (Place& p : g_places) if (p.drive && !p.off) m |= 1u << (FoldCase(p.path[0]) - 'a'); return m; }

static void OnSync(Ui& ui, SyncMsg* m);
static void OnSpace(Ui& ui, SpaceMsg* m);
static void CheckSpace(Ui& ui);
static void OnPost(Ui& ui, void* msg) {
    Msg* m = (Msg*)msg;
    switch (m->kind) {
    case MsgKind::Listing: OnListing(ui, (Listing*)m); return;
    case MsgKind::Changed:
        // Reload a moment later, so a burst of changes costs one reload.
        if (Tab* t = FindTab(((ChangedMsg*)m)->tab)) if (!t->changed_at) t->changed_at = ui.time;
        break;
    case MsgKind::Image: {
        ImageMsg* i = (ImageMsg*)m;
        if (i->dropped) ui.DropImage(i->key);
        else ui.SetImage(i->key, i->px, i->w, i->h);
        break;
    }
    case MsgKind::Size: {
        SizeMsg* s = (SizeMsg*)m;
        Tab* t = FindTab(s->tab);
        if (!t || !t->batch || t->batch_id != s->id) break;
        if (s->last) { t->sizes_ms = s->ms; EndBatch(*t); }
        if (!t->list || (t->list->flat && !t->list->search)) break;
        if (t->list->gen == s->gen) {
            Entry& e = t->list->items[s->index];
            e.size = s->size;
            e.sized = !s->done ? Entry::Sizing : s->partial ? Entry::Partial : Entry::Sized;
        } else FillSizes(*t->list, !s->last);       // reloaded, or looking at a subfolder
        CountMarks(*t);
        if (s->last && t->sort == SortSize && t->renaming < 0) Rebuild(*t);
        break;
    }
    case MsgKind::Preview:
        if (((PreviewMsg*)m)->gen == g_preview_gen) { FreeMsg(g_preview); g_preview = (PreviewMsg*)m; return; }
        break;
    case MsgKind::Search: OnSearch(ui, (SearchMsg*)m); break;
    case MsgKind::Sync: OnSync(ui, (SyncMsg*)m); return;
    case MsgKind::Space: OnSpace(ui, (SpaceMsg*)m); return;
    case MsgKind::Git: OnGit(ui, (GitMsg*)m); return;
    case MsgKind::Packed: OnPacked(ui, (PackedMsg*)m); break;
    case MsgKind::Drives: {
        u32 was = DriveMask();
        SetDrives(((DrivesMsg*)m)->drives, ((DrivesMsg*)m)->n);
        SetClouds(((DrivesMsg*)m)->cloud, ((DrivesMsg*)m)->clouds);
        // Tabs on a drive that came or went look again.
        u32 changed = was ^ DriveMask();
        for (Pane* p : g_panes) for (Tab* t : p->tabs)
            if (t->kind == Kind::Files && t->path[1] == ':' && changed >> ((FoldCase(t->path[0]) - 'a') & 31) & 1) { EndBatch(*t); t->changed_at = ui.time - 1; }
        break;
    }
    case MsgKind::DriveSpace: {
        DriveSpaceMsg* s = (DriveSpaceMsg*)m;
        for (Place& p : g_places) if (p.net && !p.off && p.path[0] == s->letter) { p.total = s->total; p.free_bytes = s->free; p.used = s->used; }
        break;
    }
    case MsgKind::Signed: OnSigned(ui, (SignedMsg*)m); break;
    case MsgKind::Run: OnRun(ui, (RunMsg*)m); return;
    case MsgKind::Eject: {
        EjectMsg* x = (EjectMsg*)m;
        wchar_t b[120];
        ui.Toast(Fmt(b, x->ok ? L"Drive %c: can be taken out now" : x->busy ? L"Drive %c: is still being used by a program, so it was not ejected" : L"Windows could not eject drive %c:", x->letter), x->ok ? icon::Eject : icon::Info);
        ReadDrives(true);
        break;
    }
    case MsgKind::Done: {
        DoneMsg* d = (DoneMsg*)m;
        static const wchar_t* done[] = {L"Copied", L"Moved", L"Recycled", L"Renamed", L"Created", L"Restored", L"Deleted", L"Renamed", L"Synced", L"Packed", L"Pasted"};
        static const wchar_t* fail[] = {L"copy", L"move", L"delete", L"rename", L"create", L"restore", L"delete", L"rename", L"sync", L"pack", L"paste"};
        static const wchar_t* doing[] = {L"copying", L"moving", L"deleting", L"renaming", L"creating", L"restoring", L"deleting", L"renaming", L"syncing", L"packing", L"pasting"};
        wchar_t b[200];
        if (d->clashes || d->stuck) { g_clashes.Push(d); return; }
        ArcError arc = (ArcError)d->arc;
        if (arc == ArcError::Password || arc == ArcError::Wrong) {
            AskWord(ui, d->locked, arc == ArcError::Wrong, After::Op, nullptr, d->job);
            break;
        }
        DropJob(d->job);
        ui.DropDone(d->token, SUCCEEDED(d->hr) && !d->aborted);
        wchar_t made[kMaxPath] = L"";
        bool pasted = d->op == Op::Paste && d->turn == Turn::First;
        if ((d->unpacked || pasted) && d->back->steps.n && d->back->steps[0].from) wcsncpy_s(made, d->back->steps[0].from, _TRUNCATE);
        int steps = d->back->steps.n, replaced = d->rest ? d->rest->replaced : d->back->replaced;
        if (d->turn == Turn::First && steps) ClearUndo(g_redo);
        FollowMoves(*d->back);
        PushUndo(d->turn == Turn::Undo ? g_redo : g_undo, d->back);
        d->back = nullptr;
        if (d->rest) PushUndo(d->turn == Turn::Undo ? g_undo : g_redo, d->rest);    // what is left can be tried again
        d->rest = nullptr;
        const wchar_t* noun = d->count == 1 ? L"item" : L"items";
        if (d->turn != Turn::First && d->op == Op::NewFolder && d->hr == HRESULT_FROM_WIN32(ERROR_DIR_NOT_EMPTY)) ui.Toast(L"The new folder is no longer empty, so it stays", icon::Info);
        else if (arc != ArcError::None) ui.Toast(Fmt(b, d->op == Op::Pack ? L"Nothing was packed. %s" : L"Nothing was copied. %s", ArcText(arc)), icon::Info);
        else if (FAILED(d->hr) && !d->aborted && d->hr != HRESULT_FROM_WIN32(ERROR_DISK_FULL)) {
            wchar_t why[200];
            Str r = Reason(d->hr, why);
            ui.Toast(Fmt(b, d->turn == Turn::Undo ? L"Could not undo %s %d %s. %.*s" : L"Could not %s %d %s. %.*s", d->turn == Turn::Undo ? doing[(int)d->op] : fail[(int)d->op], d->count, noun, Min((int)r.size(), 110), r.data()), icon::Info);
        }
        else if (d->hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL)) ui.Toast(Say(steps ? L"The drive is full, so not everything was copied. Ctrl+Z takes the copies back" : L"The drive is full, so nothing was changed"), icon::Info);
        else if (d->aborted) ui.Toast(Say(steps ? L"Stopped before finishing. Ctrl+Z undoes what was done" : L"Stopped, and nothing was changed"), icon::Info);
        else if (d->blocked) {
            wchar_t why[200];
            Str r = d->why ? Reason(d->why, why) : Str(L"Something else has the name now");
            ui.Toast(Fmt(b, L"%d %s could not be put back. %.*s", d->blocked, d->blocked == 1 ? L"item" : L"items", Min((int)r.size(), 110), r.data()), icon::Info);
        }
        else if (d->forever && d->op != Op::Erase) ui.Toast(Fmt(b, Say(steps ? L"Deleted %d %s for good. Ctrl+Z brings back the rest" : L"Deleted %d %s for good"), d->forever, d->forever == 1 ? L"item" : L"items"), icon::Check);
        else if (d->skipped) ui.Toast(Fmt(b, Say(steps ? L"Skipped %d %s. Ctrl+Z undoes the rest" : L"Skipped %d %s, so nothing was changed"), d->skipped, d->skipped == 1 ? L"item" : L"items"), icon::Info);
        else if (d->unsaved) ui.Toast(Fmt(b, L"Copied %d %s. %d could not be saved", d->count, noun, d->unsaved), icon::Info);
        else if (d->inside) ui.Toast(L"A folder can't go inside itself", icon::Info);
        else if (d->unread) ui.Toast(Fmt(b, L"%d %s could not be read, so %s not in the zip file", d->unread, d->unread == 1 ? L"item" : L"items", d->unread == 1 ? L"it is" : L"they are"), icon::Info);
        else if (d->bad) ui.Toast(Fmt(b, L"%d %s could not be unpacked. The rest was copied", d->bad, d->bad == 1 ? L"file" : L"files"), icon::Info);
        else if (d->odd) ui.Toast(Fmt(b, L"%d %s packed in a way that can't be read here. The rest was copied", d->odd, d->odd == 1 ? L"file is" : L"files are"), icon::Info);
        else if (d->lost) ui.Toast(Fmt(b, L"%s %d %s, but %d %s inside could not be kept", d->turn == Turn::First ? done[(int)d->op] : L"Finished", d->count, noun, d->lost, d->lost == 1 ? L"link" : L"links"), icon::Info);
        else if (d->kept) ui.Toast(Fmt(b, L"%d %s could not be %s", d->kept, d->kept == 1 ? L"item" : L"items", d->op == Op::Move ? L"moved completely, so the originals are still there" : d->op == Op::Erase || d->op == Op::Delete ? L"deleted" : d->op == Op::Restore ? L"restored" : d->op == Op::RenameAll ? L"renamed" : L"replaced"), icon::Info);
        else if (d->stale) ui.Toast(Fmt(b, L"%s %d %s, but some kept the permissions of the old folder", d->turn == Turn::First ? done[(int)d->op] : L"Put back", d->count, noun), icon::Info);
        else if (d->turn == Turn::First && d->gone) ui.Toast(Fmt(b, L"%d %s no longer there", d->gone, d->gone == 1 ? L"item was" : L"items were"), icon::Info);
        else if (d->here && !steps) ui.Toast(L"Already in that folder", icon::Info);
        else if (d->turn == Turn::First && !steps && !d->hr && (d->op == Op::Copy || d->op == Op::Move || d->op == Op::Sync) && !replaced) ui.Toast(L"Nothing was changed", icon::Info);
        else if (d->turn != Turn::First) {
            const wchar_t* verb = d->turn == Turn::Undo ? L"Undid" : L"Redid";
            if (!steps) ui.Toast(Fmt(b, L"Those files are no longer where they were, so there was nothing to %s", d->turn == Turn::Undo ? L"undo" : L"redo"), icon::Info);
            else if (d->missing) ui.Toast(Fmt(b, L"%s %s %d %s, except %d that could not be found", verb, doing[(int)d->op], d->count, noun, d->missing), icon::Undo);
            else if (replaced) ui.Toast(Fmt(b, L"%s %s %d %s. Files that were replaced for good can't be brought back", verb, doing[(int)d->op], d->count, noun), icon::Undo);
            else ui.Toast(Fmt(b, L"%s %s %d %s", verb, doing[(int)d->op], d->count, noun), icon::Undo);
        } else if (replaced) ui.Toast(Fmt(b, Say(steps ? L"%s %d %s. Ctrl+Z undoes it, except for %d %s replaced for good" : L"%s %d %s"), done[(int)d->op], d->count, noun, replaced, replaced == 1 ? L"file" : L"files"), icon::Check);
        else if (pasted && steps) {
            // Show it, and offer to change the name.
            wchar_t up[kMaxPath];
            const wchar_t* leaf = wcsrchr(made, L'\\') + 1;
            Tab& t = Cur();
            if (t.kind == Kind::Files && ParentOf(made, up) && !Icmp(up, t.path)) {
                wcsncpy_s(t.reselect, leaf, _TRUNCATE);
                t.rename_new = !t.marked && !ui.AnyOpen() && !ui.Typing();
                Load(ui, t);
            }
            ui.Toast(Fmt(b, L"Saved from the clipboard as \u201C%.80s\u201D", leaf), icon::Check);
        }
        else if (d->unpacked && steps) {
            const wchar_t* leaf = wcsrchr(made, L'\\');
            ui.Toast(Fmt(b, Say(L"Unpacked to \u201C%.80s\u201D. Ctrl+Z undoes it"), leaf ? leaf + 1 : made), icon::Check);
        }
        else ui.Toast(Fmt(b, Say(steps ? L"%s %d %s. Ctrl+Z undoes it" : L"%s %d %s"), done[(int)d->op], d->count, noun), icon::Check);
        for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->kind == Kind::Files) {
            t->changed_at = ui.time - 1;
            if (t->dupes && d->turn != Turn::First) { t->changed_at = 0; Load(ui, *t); }       // files may be back that the list no longer has
        }
        ReadDrives(false);      // for the free space
        CheckSpace(ui);
        break;
    }
    }
    FreeMsg(m);
}

// -------------------------------------------------------------------- places
static void AddPlace(const wchar_t* name, const KNOWNFOLDERID& id, wchar_t icon) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &p)) && wcslen(p) < MAX_PATH) {
        Place pl{};
        wcscpy_s(pl.name, name);
        wcscpy_s(pl.path, p);
        pl.icon = icon;
        g_places.Push(pl);
    }
    CoTaskMemFree(p);
}

static void SetDrives(const DriveInfo* d, int n) {
    int keep = 0;
    Arr<Place> was;
    for (Place& p : g_places) if (!p.drive) g_places[keep++] = p; else if (p.net) was.Push(p);
    g_places.n = keep;
    for (int i = 0; i < n; i++) {
        Place p{};
        const wchar_t* share = wcsrchr(d[i].share, L'\\');
        bool google = wcsstr(d[i].label, L"Google Drive");       // a drive of its own, unless told to keep a copy of everything
        if (d[i].net && share && share[1]) Fmt(p.name, L"%c: %.40s", d[i].letter, share + 1);
        else if (google) wcscpy_s(p.name, d[i].label);
        else if (d[i].loose && d[i].label[0]) Fmt(p.name, L"%c: %s", d[i].letter, d[i].label);       // the letter first: long names are cut off
        else Fmt(p.name, L"Drive %c:", d[i].letter);
        Fmt(p.path, L"%c:\\", d[i].letter);
        p.icon = google ? icon::Cloud : icon::Drive;
        p.used = d[i].used;
        p.free_bytes = d[i].free;
        p.total = d[i].total;
        p.drive = true;
        p.loose = d[i].loose;
        p.locked = d[i].locked;
        p.net = d[i].net;
        p.off = d[i].off;
        wcscpy_s(p.share, d[i].share);
        // How full it is follows once the server has said so. Until then it is as it was.
        for (Place& w : was) if (p.net && !p.off && w.path[0] == p.path[0] && !Icmp(w.share, p.share)) { p.total = w.total; p.free_bytes = w.free_bytes; p.used = w.used; }
        g_places.Push(p);
    }
    was.Free();
}

static void SetClouds(const wchar_t (*paths)[260], int n) {
    int had = 0, at = 0;
    bool same = true;
    for (Place& p : g_places) if (p.cloud) { same = same && had < n && !wcscmp(p.path, paths[had]); had++; }
    if (same && had == n) return;
    for (int i = g_places.n; i--;) if (g_places[i].cloud) g_places.Remove(i);
    while (at < g_places.n && wcscmp(g_places[at].path, kBin)) at++;
    for (int i = 0; i < n; i++) {
        Place p{};
        wcsncpy_s(p.name, wcsrchr(paths[i], L'\\') + 1, _TRUNCATE);
        wcscpy_s(p.path, paths[i]);
        p.icon = icon::Cloud;
        p.cloud = true;
        g_places.Insert(at + i, p);
    }
}

static void FindPlaces() {
    AddPlace(L"Home", FOLDERID_Profile, icon::Home);
    AddPlace(L"Desktop", FOLDERID_Desktop, icon::Desktop);
    AddPlace(L"Downloads", FOLDERID_Downloads, icon::Download);
    AddPlace(L"Documents", FOLDERID_Documents, icon::Document);
    AddPlace(L"Pictures", FOLDERID_Pictures, icon::Photo);
    AddPlace(L"Music", FOLDERID_Music, icon::Music);
    AddPlace(L"Videos", FOLDERID_Videos, icon::Video);
    Place bin{};
    wcscpy_s(bin.name, kBin);
    wcscpy_s(bin.path, kBin);
    bin.icon = icon::Delete;
    g_places.Push(bin);
    Place net{};
    wcscpy_s(net.name, L"Network");
    wcscpy_s(net.path, kNet);
    net.icon = icon::Network;
    g_places.Push(net);
    wchar_t clouds[kClouds][260];
    SetClouds(clouds, CloudFolders(clouds));
    DriveInfo d[26];
    SetDrives(d, FixedDrives(d));       // the others follow from another thread: they may take a while to answer
}

// --------------------------------------------------------------------- icons
struct Look { wchar_t icon; u32 color; };
static Look LookFor(const Listing& l, const Entry& e) {
    if (l.net == NetList::Computers) return {icon::Pc, 0x7F9BB8};
    if (e.dir) return {icon::Folder, 0xE5B454};
    static const struct { const wchar_t* exts; Look look; } table[] = {
        {L" png jpg jpeg gif bmp webp svg ico tif tiff heic psd ", {icon::Photo, 0x4FB6A8}},
        {L" mp3 wav flac ogg m4a aac wma ", {icon::Music, 0xD977A8}},
        {L" mp4 mkv mov avi webm wmv ", {icon::Video, 0xB07BE0}},
        {L" zip 7z rar gz tar xz zst cab iso ", {icon::Zip, 0xC9925A}},
        {L" c h cc cpp cxx hpp hlsl cs rs go py js ts tsx jsx java html css json xml yml yaml toml sh ps1 bat cmd cmake sql lua ", {icon::Code, 0x5B9BE6}},
        {L" exe msi dll sys lnk ", {icon::App, 0x7F9BB8}},
        {L" txt md log doc docx pdf rtf odt xls xlsx csv ppt pptx ", {icon::Document, 0x8FA3BF}},
        {L" ini cfg conf reg inf dat ", {icon::Settings, 0x9097A3}},
    };
    Str x = l.Ext(e);
    if (x.size() && x.size() < 8) {
        wchar_t key[12];
        int n = 0;
        key[n++] = ' ';
        for (wchar_t c : x) key[n++] = c >= 'A' && c <= 'Z' ? wchar_t(c + 32) : c;
        key[n++] = ' ';
        key[n] = 0;
        for (auto& t : table) if (wcsstr(t.exts, key)) return t.look;
    }
    return {icon::Page, 0x8D93A0};
}

static Str TypeName(const Listing& l, const Entry& e, wchar_t (&buf)[32]) {
    if (l.net != NetList::No) return l.net == NetList::Shares ? L"Share" : L"Computer";
    if (e.dir) return L"Folder";
    Str x = l.Ext(e);
    if (x.empty() || x.size() > 10) return L"File";
    int n = 0;
    for (wchar_t c : x) buf[n++] = c >= 'a' && c <= 'z' ? wchar_t(c - 32) : c;
    memcpy(buf + n, L" file", 5 * sizeof(wchar_t));
    return {buf, (size_t)n + 5};
}

static void JoinPath(const wchar_t* dir, Str name, wchar_t (&out)[kMaxPath]) {
    size_t n = wcslen(dir);
    _snwprintf_s(out, _TRUNCATE, L"%s%s%.*s", dir, n && dir[n - 1] == '\\' ? L"" : L"\\", (int)name.size(), name.data());
}

// Real shell icons, cached per type (or per item where each has its own). A glyph stands in until one loads.
static void FileIcon(Ui& ui, Rect r, const Listing& l, const Entry& e, int size, float alpha) {
    int px = (int)(size * ui.scale + 0.5f);
    Str x = l.Ext(e);
    u64 key;
    wchar_t low[4] = {};
    if (x.size() == 3) for (int i = 0; i < 3; i++) low[i] = FoldCase(x[i]);
    const wchar_t* kind = l.net == NetList::Computers ? L"?!p" : l.net == NetList::Shares ? L"?!s" : nullptr;
    bool own = !l.archive && !e.cloud && (e.special || (!e.dir && low[0] && wcsstr(L"exe lnk ico url msi", low)));
    if (kind) key = HashName(kind);
    else if (own) key = HashName(l.path) * 31 + HashName(l.Name(e)) + e.time;
    else key = e.dir ? 0xD12 : HashName(x) + 0xF11E;
    key = key * 1024 + px;
    Img s = ui.Image(r, key, 0, alpha);
    if (s == Img::Missing) {
        wchar_t p[kMaxPath];
        if (kind) wcscpy_s(p, kind);
        else if (!l.archive && !e.cloud) RealPath(l, e, p);         // for an icon, Windows would download it
        else if (e.dir) wcscpy_s(p, L"?");
        else Fmt(p, x.empty() ? L"?file%.*s" : L"?file.%.*s", (int)x.size(), x.data());
        RequestImage(key, p, px, false);
    }
    if (s != Img::Ready) {
        Look k = LookFor(l, e);
        Color c = Rgb(k.color);
        if (!ui.theme.dark) c = Mix(c, Rgb(0x000000), 0.18f);
        ui.Icon(r, k.icon, size * 0.9f, Fade(c, alpha));
    }
}

static bool HasThumb(const Listing& l, const Entry& e, bool only = false) {      // only: the one in the inspector
    if (e.dir || e.cloud) return false;
    if (l.archive && (e.vague || e.size > 64 << 20 || (!l.direct && !only))) return false;     // it has to be unpacked first
    Look k = LookFor(l, e);
    return k.icon == icon::Photo || k.icon == icon::Video || k.icon == icon::Music || (k.icon == icon::Document && !l.Ext(e).empty());
}
static bool Thumb(Ui& ui, Rect r, const Listing& l, const Entry& e, int size, float alpha) {
    int px = Min(512, (int)(size * ui.scale + 0.5f));
    u64 key = (HashName(l.path) * 31 + HashName(l.Name(e)) + e.time + e.size + (l.archive ? g_unlocked : 0)) * 1024 + px + 1;
    Img s = ui.Image(r, key, 2, alpha);
    if (s == Img::Missing) {
        wchar_t p[kMaxPath];
        RealPath(l, e, p);
        RequestImage(key, p, px, true);
    }
    return s == Img::Ready;
}

// For a folder on a server it is the usual one for its kind. Finding out its own would hold up all others if the server doesn't answer.
static const wchar_t* IconOf(const wchar_t* path) {
    if (const Place* p = DriveOf(path); p && p->off) return L"?!x";
    if (!OnNetwork(path)) return path;
    if (IsNet(path)) return path[2] ? L"?!p" : L"?!n";
    size_t n = wcslen(path);
    if (TopLength(path, n) == n) return path[1] == ':' ? L"?!d" : L"?!s";
    return ArchiveAt(path, false) == (int)n ? L"?file.zip" : L"?";
}
static u64 PathIcon(Ui& ui, const wchar_t* path) {    // key only; the caller draws it
    return (HashName(path) + 0x9A7) * 1024 + (int)(16 * ui.scale + 0.5f);
}
static bool DrawPathIcon(Ui& ui, Rect r, const wchar_t* path) {
    path = IconOf(path);
    u64 key = PathIcon(ui, path);
    Img s = ui.Image(r, key);
    if (s == Img::Missing) RequestImage(key, path, (int)(16 * ui.scale + 0.5f), false);
    return s == Img::Ready;
}

// -------------------------------------------------------------- file actions
static bool Enterable(const Listing& l, const Entry& e, bool any = false) { return e.dir || (!l.bin && IsArchive(l.Name(e), any)); }     // any: only if asked to
static void Open(Ui& ui, Tab& t, int row, bool app = false) {     // app: the one for its type, and not here
    Entry* e = At(t, row);
    if (t.list && !e && ((ArcError)t.list->arc == ArcError::Password || (ArcError)t.list->arc == ArcError::Wrong)) AskWord(ui, t.list->locked.data, false, After::List);
    if (wchar_t server[80]; t.list && !e && !Stale(t) && WhyNet(t.list->error) == NetWhy::SignIn && ServerOf(t.path, server)) AskSign(ui, t.path, t.list->error, false);
    if (!e || Stale(t)) return;
    if (t.list->bin) { Exec(ui, cRestore); return; }
    wchar_t p[kMaxPath];
    JoinPath(t.path, t.list->Name(*e), p);
    if (e->dir || (!app && Enterable(*t.list, *e))) Navigate(ui, t, p);
    else if (t.arc) FetchPacked(p);
    else Launch(ui, p, t.path);
}
// Several marked items open together if the cursor is on one of them. Folders get a tab each.
static void OpenMarked(Ui& ui, Tab& t) {
    Entry* at = At(t, t.cursor);
    if (!at || !at->marked || t.marked < 2 || t.list->bin || Stale(t)) { Open(ui, t, t.cursor); return; }
    constexpr int most = 15;
    wchar_t p[kMaxPath], ask[kMaxPath] = L"";
    if (t.marked > most) { ui.Toast(Fmt(p, L"That would open %d items at once. Up to %d are fine", t.marked, most), icon::Info); return; }
    Pane* pane = g_focus;
    int tab = pane->active;
    for (int i : t.view) {
        Entry& e = t.list->items[i];
        if (!e.marked) continue;
        JoinPath(t.path, t.list->Name(e), p);
        if (Enterable(*t.list, e)) NewTab(ui, pane, Kind::Files, p, ++tab);
        else if (t.arc) FetchPacked(p);
        else if (HasApp(p)) Launch(ui, p, t.path);
        else if (!ask[0]) wcscpy_s(ask, p);
    }
    if (&Cur(pane) != &t) for (int i = 0; i < pane->tabs.n; i++) if (pane->tabs[i] == &t) pane->active = i + 1;       // the first of them
    if (ask[0]) Launch(ui, ask, t.path);        // asks what to open it with
}
// A click opens something while the list is being drawn. It has to wait until that is done.
static struct { Tab* tab; int row; bool fresh; } g_open;        // fresh: in a tab of its own
static void OpenClicked(Ui& ui) {
    auto o = g_open;
    g_open = {};
    Entry* e = o.tab ? At(*o.tab, o.row) : nullptr;
    if (!e) return;
    if (o.fresh) {
        wchar_t p[kMaxPath];
        JoinPath(o.tab->path, o.tab->list->Name(*e), p);
        NewTab(ui, g_focus, Kind::Files, p, g_focus->active + 1);
    } else Open(ui, *o.tab, o.row);
    ui.Redraw();
}

static void ClearMarks(Tab& t) {
    if (t.marked || t.unseen) for (Entry& e : t.list->items) e.marked = false;
    t.marked = t.unseen = 0;
    t.marked_size = 0;
}
static void MoveCursor(Ui& ui, Tab& t, int row, u32 mods) {
    if (!t.view.n || Stale(t)) return;
    row = Clamp(row, 0, t.view.n - 1);
    if (mods & ModShift) {
        if (t.anchor < 0) t.anchor = Max(0, t.cursor);
        ClearMarks(t);
        for (int i = Min(t.anchor, row); i <= Max(t.anchor, row); i++) At(t, i)->marked = true;
        CountMarks(t);
    } else t.anchor = row;
    t.cursor = row;
    Reveal(ui, t);
}

// Calls f for the marked items in view, or the one under the cursor when none is marked.
template <class F> static void EachTarget(Tab& t, F f) {
    if (!t.list || Stale(t)) return;
    if (t.marked) { for (int i : t.view) if (t.list->items[i].marked) f(t.list->items[i]); }
    else if (Entry* e = At(t, t.cursor)) f(*e);
}
static int Targets(Tab& t, Arr<wchar_t>& out) {
    int n = 0;
    EachTarget(t, [&](Entry& e) {
        wchar_t p[kMaxPath];
        JoinPath(t.path, t.list->Name(e), p);
        int len = (int)wcslen(p) + 1;
        memcpy(out.Grow(len), p, len * sizeof(wchar_t));
        n++;
    });
    out.Push(0);
    return n;
}

// The same for the Recycle Bin, as pairs of the present and the original path.
static int BinTargets(Tab& t, Arr<wchar_t>& out, bool all) {
    int n = 0;
    auto add = [&](Entry& e) {
        wchar_t p[kMaxPath];
        RealPath(*t.list, e, p);
        int len = (int)wcslen(p) + 1;
        memcpy(out.Grow(len), p, len * sizeof(wchar_t));
        Str was = t.list->Name(e);
        memcpy(out.Grow((int)was.size()), was.data(), was.size() * sizeof(wchar_t));
        out.Push(0);
        n++;
    };
    if (!t.list || !t.list->bin || Stale(t)) return 0;
    if (all) { for (Entry& e : t.list->items) add(e); }
    else EachTarget(t, add);
    out.Push(0);
    return n;
}

static void Describe(const wchar_t* verb, int n, const wchar_t* paths) {
    const wchar_t* name = wcsrchr(paths, L'\\');
    if (n == 1) Fmt(g_op_title, L"%s \u201C%.90s\u201D", verb, name ? name + 1 : paths);
    else Fmt(g_op_title, L"%s %d items", verb, n);
}

static bool BesideArchive(const Tab& t, wchar_t (&out)[kMaxPath]) {      // the folder that the archive is in
    wchar_t a[kMaxPath];
    wcsncpy_s(a, t.path, t.arc);
    return ParentOf(a, out);
}
static void GiveOp(Ui& ui, Op op, const wchar_t* arg, void* token = nullptr);
static void AskOp(Ui& ui, Tab& t, Op op) {
    g_op_paths.Clear();
    g_op_count = Targets(t, g_op_paths);
    if (!g_op_count) return;
    g_op = op;
    if (op == Op::Delete) {         // at once: it can be undone. What the Recycle Bin can't take is asked about
        int whole = 0;
        if (t.dupes) {
            u32 top = 0;
            for (Entry& x : t.list->items) top = Max(top, x.group);
            Arr<int> left;
            memset(left.Grow(top + 1), 0, (top + 1) * sizeof(int));
            for (Entry& x : t.list->items) left[x.group]++;
            EachTarget(t, [&](Entry& x) { left[x.group] += (1 << 20) - 1; });
            for (int x : left) whole += x && !(x & 0xFFFFF);
            if (whole) Fmt(g_op_detail, whole == 1 ? L"This includes every copy of one file. It all goes to the Recycle Bin." : L"This includes every copy of %d files. It all goes to the Recycle Bin.", whole);
            left.Free();
        }
        if (whole) { Describe(L"Delete", g_op_count, g_op_paths.data); ui.OpenDialog(kConfirm); }
        else { GiveOp(ui, op, nullptr); ClearMarks(t); }
        return;
    }
    Pane* o = Other();
    Describe(op == Op::Copy ? L"Copy" : L"Move", g_op_count, g_op_paths.data);
    wcscpy_s(g_op_detail, L"To this folder:");
    if (IsFiles(o)) g_edit.Set(Cur(o).path);
    else if (wchar_t up[kMaxPath]; t.arc && BesideArchive(t, up)) g_edit.Set(up);
    else g_edit.Set(t.path);
    ui.OpenDialog(kConfirm, &g_edit);
}

static void AskErase(Ui& ui, Tab& t, bool all) {
    g_op_paths.Clear();
    g_op_count = BinTargets(t, g_op_paths, all);
    if (!g_op_count) { if (all) ui.Toast(L"The Recycle Bin is empty", icon::Info); return; }
    g_op = Op::Erase;
    if (all) Fmt(g_op_title, g_op_count == 1 ? L"Empty the Recycle Bin: %d item" : L"Empty the Recycle Bin: %d items", g_op_count);
    else Describe(L"Permanently delete", g_op_count, g_op_count == 1 ? g_op_paths.data + wcslen(g_op_paths.data) + 1 : g_op_paths.data);
    wcscpy_s(g_op_detail, L"This can't be undone.");
    ui.OpenDialog(kConfirm);
}

// A folder can't be moved while anything below it is being watched, and that includes what we watch ourselves. The list is
// read again when the operation is done.
static void LetGo(const wchar_t* path) {
    size_t n = wcslen(path);
    for (Pane* p : g_panes) for (Tab* t : p->tabs)
        if (t->kind == Kind::Files && (t->watch || t->job || t->batch) && !Nicmp(t->path, path, n) && t->path[n] == '\\') { EndBatch(*t); EndJob(*t); Unwatch(*t); }
}
// Everything that leads into a folder goes along when it is moved or renamed: tabs, bookmarks, how folders look, and the ways back.
static void FollowMoves(const UndoSet& set) {
    Arr<const UndoStep*> moves;
    for (const UndoStep& s : set.steps) if (s.kind == UndoStep::Move && s.dir) moves.Push(&s);
    if (!moves.n) return;
    wchar_t now[kMaxPath];
    auto moved = [&](const wchar_t* path) {
        if (!path) return false;
        bool any = false;
        for (const UndoStep* s : moves) {
            wchar_t next[kMaxPath];
            const wchar_t* p = any ? now : path;
            if (!Inside(s->to, p) || _snwprintf_s(next, _TRUNCATE, L"%s%s", s->from, p + wcslen(s->to)) < 0) continue;
            wcscpy_s(now, next);
            any = true;
        }
        return any;
    };
    auto follow = [&](wchar_t*& p) { if (moved(p)) { free(p); p = _wcsdup(now); } };
    for (Arr<wchar_t*>* list : {&g_bookmarks, &g_recent, &g_closed}) for (wchar_t*& p : *list) follow(p);
    for (int i = 0; i < g_views.n; i++) {
        if (!moved(g_views[i].path)) continue;
        for (int k = g_views.n; k--;) if (k != i && !Icmp(g_views[k].path, now)) { ForgetView(k); i -= k < i; }       // of a folder that was there before
        follow(g_views[i].path);
    }
    for (Pane* p : g_panes) for (Tab* t : p->tabs) {
        if (t->kind != Kind::Files) continue;
        for (Arr<wchar_t*>* list : {&t->back, &t->fwd}) for (wchar_t*& w : *list) follow(w);
        follow(t->trail);
        follow(t->size_root);
        if (!moved(t->path)) continue;
        if (t->list && !Stale(*t)) wcscpy_s(t->list->path, now);
        wcscpy_s(t->path, now);
        SetTitle(*t);
    }
    moves.Free();
}
static void GiveOp(Ui& ui, Op op, const wchar_t* arg, void* token) {     // hands g_op_paths to the worker
    if (op != Op::Copy) for (const wchar_t* p = g_op_paths.data; *p; p += wcslen(p) + 1) if (p[1]) LetGo(p);
    g_ops_running++;
    g_jobs.Push(StartOp(ui.hwnd, op, g_op_paths, g_op_count, arg, token));
    g_op_paths = {};
}

// The marked items go into a zip file here. First its name, and then maybe a password.
static wchar_t g_zip[kMaxPath];
static void AskPack(Ui& ui, Tab& t) {
    g_op_paths.Clear();
    if ((g_op_count = Targets(t, g_op_paths)) == 0) { ui.Toast(L"There is nothing to pack", icon::Info); return; }
    Describe(L"Pack", g_op_count, g_op_paths.data);
    wchar_t name[kMaxPath], p[kMaxPath], free_[kMaxPath];
    const wchar_t* leaf = wcsrchr(g_op_count == 1 ? g_op_paths.data : t.path, L'\\');
    wcscpy_s(name, leaf && leaf[1] ? leaf + 1 : L"Files");
    if (g_op_count == 1 && !(FileAttr(g_op_paths.data) & FILE_ATTRIBUTE_DIRECTORY)) if (wchar_t* dot = wcsrchr(name, L'.'); dot && dot > name) *dot = 0;
    wcscat_s(name, L".zip");
    JoinPath(t.path, name, p);
    if (FileAttr(p) != INVALID_FILE_ATTRIBUTES && UniqueName(p, false, free_)) if (const wchar_t* s = wcsrchr(free_, L'\\')) wcscpy_s(name, s + 1);
    g_edit.Set(name);
    ui.OpenDialog(kPack, &g_edit, (int)wcslen(name) - 4);
}
static void Pack(Ui& ui, Tab& t, const wchar_t* word) {
    SetPassword(g_zip, word);
    if (const wchar_t* s = wcsrchr(g_zip, L'\\')) wcsncpy_s(t.reselect, s + 1, _TRUNCATE);
    GiveOp(ui, Op::Pack, g_zip);
    ClearMarks(t);
}

static void PushUndo(Arr<UndoSet*>& to, UndoSet* s) {
    if (!s->steps.n) { FreeUndo(s); return; }
    to.Push(s);
    if (to.n > 50) { FreeUndo(to[0]); to.Remove(0); }
}
static void ClearUndo(Arr<UndoSet*>& a) { for (UndoSet* s : a) FreeUndo(s); a.Clear(); }

static void Undo(Ui& ui, bool redo) {
    Arr<UndoSet*>& from = redo ? g_redo : g_undo;
    if (g_ops_running) { ui.Toast(L"Wait until the current file operation is done", icon::Info); return; }
    if (!from.n) { ui.Toast(redo ? L"Nothing to redo" : L"Nothing to undo", icon::Info); return; }
    UndoSet* s = from[from.n - 1];
    from.Remove(from.n - 1);
    for (UndoStep& x : s->steps) if (x.dir) LetGo(x.from);
    g_ops_running++;
    g_jobs.Push(StartUndo(ui.hwnd, s, redo ? Turn::Redo : Turn::Undo));
}

static bool Listed(const Tab& t, Str name) {
    if (t.list && !t.list->flat && !t.list->bin && !Stale(t))
        for (const Entry& e : t.list->items) if (e.len == name.size() && !Nicmp(t.list->Name(e).data(), name.data(), e.len)) return true;
    return false;
}
// What is wrong with a name, or nothing. It is asked while typing, so without looking at the disk. in: the folder that it is for.
static Str NameProblem(Str s, const Tab* in = nullptr) {
    if (s.empty()) return L"Type a name";
    for (wchar_t c : s) if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) return L"A name can't contain \\ / : * ? \" < > |";
    if (wchar_t c = s[s.size() - 1]; c == '.' || c == ' ') return L"A name can't end with a full stop or a space";
    if (s.size() > 255) return L"That name is too long";
    Str stem = s.substr(0, s.find(L'.'));
    for (const wchar_t* w : {L"con", L"prn", L"aux", L"nul"}) if (stem.size() == 3 && !Nicmp(stem.data(), w, 3)) return L"Windows keeps that name for itself";
    if (stem.size() == 4 && (!Nicmp(stem.data(), L"com", 3) || !Nicmp(stem.data(), L"lpt", 3)) && stem[3] >= '1' && stem[3] <= '9') return L"Windows keeps that name for itself";
    if (in && Listed(*in, s)) return L"Something with that name already exists";
    return {};
}
static bool ValidName(Str s) { return NameProblem(s).empty(); }
static Str Trim(Str s) {
    while (!s.empty() && s[0] <= L' ') s = s.substr(1);
    while (!s.empty() && s[s.size() - 1] <= L' ') s = s.substr(0, s.size() - 1);
    return s;
}
// To start with: one that is still free here.
static void FreshName(const Tab& t, const wchar_t* stem, const wchar_t* ext) {
    wchar_t b[80];
    Str n = Fmt(b, L"%s%s", stem, ext);
    for (int i = 2; Listed(t, n); i++) n = Fmt(b, L"%s (%d)%s", stem, i, ext);
    g_edit.Set(n);
}

// A path as people type or paste it: perhaps in quotes, with / or with %NAMES% in it. One that doesn't start with a drive or a
// server starts at the folder shown.
static Str TidyPath(Str s, const wchar_t* from, wchar_t (&out)[kMaxPath]) {
    wchar_t raw[kMaxPath], p[kMaxPath + 1];
    s = Trim(s);
    if (!s.empty() && s[0] == '"') s = s.substr(1);
    if (!s.empty() && s[s.size() - 1] == '"') s = s.substr(0, s.size() - 1);
    s = Trim(s);
    out[0] = 0;
    if (s.empty() || s.size() >= kMaxPath) return {};
    Fmt(raw, L"%.*s", (int)s.size(), s.data());
    if (IsBin(raw)) { wcscpy_s(out, kBin); return out; }
    DWORD n = ExpandEnvironmentStringsW(raw, p, kMaxPath);
    if (!n || n > kMaxPath) return {};
    for (wchar_t* c = p; *c; c++) if (*c == '/') *c = '\\';
    const wchar_t* at = p;
    if (!Nicmp(p, L"\\\\?\\UNC\\", 8)) { at = p + 6; p[6] = '\\'; }
    else if (!wcsncmp(p, L"\\\\?\\", 4)) at = p + 4;
    if (!from || (from[1] != ':' && from[0] != '\\')) from = g_places[0].path;
    if (at[1] == ':' || (at[0] == '\\' && at[1] == '\\')) wcscpy_s(out, at);
    else if (at[0] == '\\') {        // at the top of the drive or the share
        size_t top = TopLength(from, wcslen(from));
        if (from[top - 1] == '\\') top--;
        _snwprintf_s(out, _TRUNCATE, L"%.*s%s", (int)top, from, at);
    }
    else JoinPath(from, at, out);
    if (out[1] == ':' && !out[2]) wcscat_s(out, L"\\");
    if (size_t many = wcsspn(out, L"\\"); many > 2) memmove(out + 2, out + many, (wcslen(out + many) + 1) * sizeof(wchar_t));       // \\server typed after the \\ of the network
    return out;
}
// The same, all of it: without ".." and without a slash at the end.
static bool TypedPath(Str s, const wchar_t* from, wchar_t (&out)[kMaxPath]) {
    wchar_t p[kMaxPath];
    if (TidyPath(s, from, p).empty()) return false;
    DWORD n = IsBin(p) ? 0 : GetFullPathNameW(p, kMaxPath, out, nullptr);
    if (!n || n >= kMaxPath || !wcsncmp(out, L"\\\\.\\", 4)) wcscpy_s(out, p);
    size_t len = wcslen(out);
    while (len > 3 && out[len - 1] == '\\') out[--len] = 0;
    if (len > 1 && wcsspn(out, L"\\") == len) wcscpy_s(out, kNet);
    return true;
}

// stay: if the name won't do, it can still be changed. Returns false then.
static bool FinishRename(Ui& ui, Tab& t, bool commit, bool stay = false) {
    Entry* e = At(t, t.renaming);
    int row = t.renaming;
    t.renaming = -1;
    if (!e || !commit || Stale(t)) return true;
    Str old = t.list->Name(*e), name = Trim(g_edit.View());
    size_t slash = old.rfind(L'\\');
    if (slash != Str::npos) old = old.substr(slash + 1);
    if (name == old) return true;
    wchar_t p[kMaxPath], up[kMaxPath], to[kMaxPath], leaf[kMaxPath];
    Fmt(leaf, L"%.*s", (int)name.size(), name.data());
    JoinPath(t.path, t.list->Name(*e), p);
    ParentOf(p, up);
    JoinPath(up, leaf, to);
    Str why = NameProblem(name);
    if (why.empty() && Icmp(p, to) && FileAttr(to) != INVALID_FILE_ATTRIBUTES) why = L"Something with that name already exists";
    if (!why.empty()) {
        ui.Toast(why, icon::Info);
        if (stay) t.renaming = row;
        return !stay;
    }
    wcsncpy_s(t.reselect, leaf, _TRUNCATE);
    g_op_paths.Clear();
    int len = (int)wcslen(p) + 1;
    memcpy(g_op_paths.Grow(len), p, len * sizeof(wchar_t));
    g_op_paths.Push(0);
    g_op_count = 1;
    GiveOp(ui, Op::Rename, leaf);
    return true;
}

static bool IsBookmark(const wchar_t* p) { for (wchar_t* b : g_bookmarks) if (!Icmp(b, p)) return true; return false; }

static void SetZoom(Ui& ui, Tab& t, int z) {
    t.zoom = Clamp(z, 0, kMaxZoom);
    if (t.zoom >= 3) t.cols = Max(1, (int)((g_focus->rect.W() - 16) / (kTiles[t.zoom - 3] + 20)));
    Reveal(ui, t);
    t.scroll.pos = t.scroll.target;
    RememberView(t);
}
static void SetSort(Ui& ui, Tab& t, SortColumn s, bool asc, bool grouped) {
    t.sort = s;
    t.asc = asc;
    t.grouped = grouped;
    Rebuild(t);
    Reveal(ui, t);
    RememberView(t);
}
static bool Upward(SortColumn s) { return s == SortName || s == SortType; }     // the usual direction; new and large come first
static void SortBy(Ui& ui, Tab& t, SortColumn s) { SetSort(ui, t, s, t.sort == s ? !t.asc : Upward(s), t.grouped); }
static void GroupBy(Ui& ui, Tab& t, SortColumn s) {
    if (t.sort == s) SetSort(ui, t, s, t.asc, !t.grouped);
    else SetSort(ui, t, s, Upward(s), true);
}

static Vec2 CursorPlace(const Tab& t) {      // where a menu for the item under the cursor belongs
    Vec2 at{g_focus->rect.x0 + 60, g_focus->rect.y0 + 110};
    if (t.zoom < 3 && t.cursor >= 0) at.y = g_focus->rect.y0 + 87 + (float)(ItemTop(t, t.cursor) + RowH(t) - t.scroll.pos);
    return at;
}

// Windows' menu for the marked items, or for the folder.
static void WindowsMenu(Ui& ui, bool folder, Vec2 at) {
    POINT p{(LONG)(at.x * ui.scale), (LONG)(at.y * ui.scale)};
    ClientToScreen(ui.hwnd, &p);
    g_menu = {folder, p.x, p.y};
    ui.Later([](Ui& ui) {
        if (!IsFiles(g_focus)) return;
        Tab& t = Cur();
        Arr<wchar_t> paths;
        if (g_menu.folder || !Targets(t, paths)) { paths.Clear(); paths.Push(0); }
        size_t dir = 0;
        for (const wchar_t* p = paths.data; *p; p += wcslen(p) + 1) {
            size_t n = wcsrchr(p, L'\\') - p;
            if (!dir) dir = n;
            if (n != dir || Nicmp(p, paths.data, n)) {
                ui.Toast(L"The Windows menu only works for items from one folder", icon::Info);
                paths.Free();
                return;
            }
        }
        MenuDo d = ShowShellMenu(ui.hwnd, t.path, paths.data, g_menu.x, g_menu.y, ui.theme.dark, g_skip);
        paths.Free();
        static const Cmd cmds[] = {cNone, cOpen, cRename, cDelete, cCopy, cCut, cPaste};
        if (d != MenuDo::Nothing) Exec(ui, cmds[(int)d]);
        ui.Redraw();
    });
}

static bool Skipped(const wchar_t* id) { for (wchar_t* s : g_skip) if (!Icmp(s, id)) return true; return false; }

static void Eject(Ui& ui, wchar_t letter) {
    if (g_ops_running) { ui.Toast(L"Wait until the current file operation is done", icon::Info); return; }
    // Nothing of ours may still be reading there.
    for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->kind == Kind::Files && FoldCase(t->path[0]) == FoldCase(letter) && t->path[1] == ':') { EndBatch(*t); EndJob(*t); Unwatch(*t); }
    wchar_t b[64];
    ui.Toast(Fmt(b, L"Ejecting drive %c:\u2026", letter), icon::Eject);
    EjectDrive(letter);
}

static void OpenRename(Ui& ui, Tab& t);
static void OpenSync(Ui& ui);
static void OpenSpace(Ui& ui, const wchar_t* path);
constexpr float kSideMin = 620;         // a narrower window has no sidebar
struct SideRow { const wchar_t* path; int sec; double y; float h; };
// What is listed in the sidebar, from top to bottom. Closed sections have no rows.
static Arr<SideRow>& SideRows() {
    static Arr<SideRow> rows;
    rows.Clear();
    double y = 26;
    if (g_open_marks) for (wchar_t* b : g_bookmarks) { rows.Push({b, 0, y, 24}); y += 24; }
    if (g_open_marks && !g_bookmarks.n) y += 24;
    y += 26;
    if (g_open_drives) for (Place& p : g_places) if (p.drive) { rows.Push({p.path, 1, y, 32}); y += 32; }
    y += 26;
    if (g_open_places) for (Place& p : g_places) if (!p.drive) { rows.Push({p.path, 2, y, 24}); y += 24; }
    return rows;
}
static void SideTo(Ui& ui, const SideRow& row, int at) {
    g_side_at = at;
    g_side_sec = row.sec;
    wcsncpy_s(g_side_path, row.path, _TRUNCATE);
    g_side_reveal = true;
    ui.Redraw();
}
static void EnterSidebar(Ui& ui, int sec) {
    if (ui.window.W() <= kSideMin) { ui.Toast(L"The window is too narrow for the sidebar", icon::Info); return; }
    if (sec == 0 && !g_bookmarks.n) { ui.Toast(Say(L"No bookmarks yet. Ctrl+D adds this folder"), icon::Star); return; }
    g_side = true;
    (sec == 0 ? g_open_marks : sec == 1 ? g_open_drives : g_open_places) = true;
    Arr<SideRow>& rows = SideRows();
    int at = -1;
    for (int i = 0; i < rows.n; i++) {
        if (rows[i].sec != sec) continue;
        if (!Icmp(rows[i].path, Cur().path)) { at = i; break; }        // start where we are, or at the top
        if (at < 0) at = i;
    }
    if (at < 0) return;
    ui.Focus(0);
    g_side_keys = true;
    SideTo(ui, rows[at], at);
}
static void OpenPlace(Ui& ui, const wchar_t* path) {
    Tab& t = Cur();
    if (t.kind != Kind::Files) NewTab(ui, g_focus, Kind::Files, path);
    else if (Icmp(t.path, path)) Navigate(ui, t, path);
}
static void SideKeys(Ui& ui) {
    Arr<SideRow>& rows = SideRows();
    if (!g_side || ui.window.W() <= kSideMin || !rows.n || ui.Typing() || ui.Pressed(ui.window)) { g_side_keys = false; ui.Redraw(); return; }
    // Drives come and go: stay on the same one, not on the same row.
    int at = -1;
    for (int i = 0; i < rows.n; i++) if (rows[i].sec == g_side_sec && !Icmp(rows[i].path, g_side_path)) { at = i; break; }
    if (at < 0) SideTo(ui, rows[at = Clamp(g_side_at, 0, rows.n - 1)], at);
    g_side_at = at;
    if (ui.Key(VK_DOWN)) at++;
    if (ui.Key(VK_UP)) at--;
    if (ui.Key(VK_NEXT)) at += 8;
    if (ui.Key(VK_PRIOR)) at -= 8;
    if (ui.Key(VK_HOME)) at = 0;
    if (ui.Key(VK_END)) at = rows.n - 1;
    at = Clamp(at, 0, rows.n - 1);
    if (at != g_side_at) SideTo(ui, rows[at], at);
    bool open = ui.Key(VK_RETURN), leave = ui.Key(VK_ESCAPE);
    leave |= ui.Key(VK_TAB);
    leave |= ui.Key(VK_TAB, ModShift);
    if (open || leave) { g_side_keys = false; ui.Redraw(); }
    if (open) OpenPlace(ui, rows[at].path);
}

// ------------------------------------------------------------- other windows
// Each window is a process of its own, so a tab goes from one to another as text: a line for each of these, then "b" and
// "f" lines for the folders to go back and forward to. The new window reads the folder again; marks stay behind.
static void TabText(Tab& t, Arr<wchar_t>& out) {
    Entry* e = At(t, t.cursor);
    Str at = e ? t.list->Name(*e) : Str{};
    auto line = [&](Str s) { memcpy(out.Grow((int)s.size()), s.data(), s.size() * sizeof(wchar_t)); out.Push(L'\n'); };
    wchar_t b[16];
    line(t.path);
    line(Fmt(b, L"%d", (int)t.flat | t.search << 1 | t.dupes << 2));
    line(t.filter.View());
    line(at.size() < 260 ? at : Str{});
    for (auto* list : {&t.back, &t.fwd}) for (int i = Max(0, list->n - 10); i < list->n; i++) { out.Push(list == &t.back ? L'b' : L'f'); line((*list)[i]); }
}
static bool AddTab(Ui& ui, Pane* pane, Str s) {
    auto next = [&](Str& l) {
        size_t n = s.find(L'\n');
        if (n == Str::npos) return false;
        l = s.substr(0, n);
        s = s.substr(n + 1);
        return true;
    };
    Str path, flags, filter, at, l;
    wchar_t p[kMaxPath];
    if (!next(path) || !next(flags) || !next(filter) || !next(at) || path.empty() || path.size() >= kMaxPath) return false;
    memcpy(p, path.data(), path.size() * sizeof(wchar_t));
    p[path.size()] = 0;
    Tab& t = NewTab(ui, pane, Kind::Files, p);
    int f = flags.empty() ? 0 : flags[0] - L'0';
    t.flat = f & 1;
    t.search = f & 2;
    t.dupes = f & 4;
    t.filter.Set(filter);
    if (at.size() < ARRAYSIZE(t.reselect)) { memcpy(t.reselect, at.data(), at.size() * sizeof(wchar_t)); t.reselect[at.size()] = 0; }
    while (next(l)) {
        if (l.size() < 2 || l.size() >= kMaxPath) continue;
        memcpy(p, l.data() + 1, (l.size() - 1) * sizeof(wchar_t));
        p[l.size() - 1] = 0;
        (l[0] == 'b' ? t.back : t.fwd).Push(_wcsdup(p));
    }
    if (f) Load(ui, t);
    return true;
}
static bool OpenWindow(Ui& ui, Tab& t, bool at_mouse) {
    if (t.kind != Kind::Files) { ui.Toast(L"Only tabs with folders can have a window of their own", icon::Info); return false; }
    wchar_t args[MAX_PATH + 40];
    Str a = Fmt(args, g_settings[0] ? L"--window%s --settings \"%s\"" : g_settings_on ? L"--window%s" : L"--window%s --plain", at_mouse ? L" --at-mouse" : L"", g_settings);
    Arr<wchar_t> text;
    TabText(t, text);
    bool ok = NewWindow(a.data(), {text.data, (size_t)text.n});
    text.Free();
    if (!ok) ui.Toast(L"Windows could not open another window", icon::Info);
    return ok;
}
struct GivenTab { wchar_t* text; int n; Vec2 at; };
static Arr<GivenTab> g_given;
static bool OnTab(Ui& ui, Str s, Vec2 at) {
    if (ui.AnyOpen() || s.empty() || !g_focus || !g_focus->tabs.n) return false;       // a question is open here
    GivenTab g{(wchar_t*)malloc(s.size() * sizeof(wchar_t)), (int)s.size(), at};
    if (!g.text) return false;
    memcpy(g.text, s.data(), s.size() * sizeof(wchar_t));
    g_given.Push(g);
    return true;
}

#include "custom.inl"

static void Exec(Ui& ui, Cmd c) {
    if (!g_focus->tabs.n) return;
    Tab& t = Cur();
    const CmdInfo& info = *FindCmd(c);
    if (!Allowed(info, t)) return;
    if (c != cPalette) CloseTool();
    g_side_keys = false;
    bool bin = InBinTab(t);
    if (bin && (!t.list || !t.list->bin) && c != cBack && c != cForward && info.when & (FilesOnly | BinOnly)) return;      // still loading
    if (Stale(t)) for (Cmd k : {cMarkAll, cInvert, cMarkExtras, cRenameAll, cSameType, cCompare, cSizes}) if (c == k) return;      // it is about to be replaced
    Entry* e = Stale(t) ? nullptr : At(t, t.cursor);
    Pane* other = Other();
    wchar_t p[kMaxPath];
    if (e && bin) Fmt(p, L"%.*s", (int)e->len, t.list->Name(*e).data());
    else if (e) JoinPath(t.path, t.list->Name(*e), p);
    const wchar_t* here = t.path[0] ? t.path : g_places[0].path;

    switch (c) {
    case cPalette: ui.OpenPalette(kCmdPalette, g_pal); break;
    case cCustomize: OpenKeyList(ui, true); break;
    case cNewOwn: OpenOwn(ui, kNewOwn, false); break;
    case cGoTo: ui.OpenPalette(kGoTo, g_pal); break;
    case cGoMarks: case cGoDrives: case cGoPlaces: EnterSidebar(ui, c - cGoMarks); break;
    case cRenameAll: OpenRename(ui, t); break;
    case cSync: OpenSync(ui); break;
    case cSpace: OpenSpace(ui, t.path); break;
    case cChanged: {        // files anywhere below, since a folder may hold many
        bool on = WantsGit(ParseQuery(t.filter.View()));
        t.flat = !on;
        t.search = t.dupes = false;
        t.scroll = {};
        t.filter.Set(on ? L"" : L":changed");
        Load(ui, t);
        break;
    }
    case cDupes:
        if (LeaveDupes(ui, t)) break;
        t.flat = t.search = false;
        t.dupes = true;
        t.scroll = {};
        t.filter.Set({});
        Load(ui, t);
        break;
    case cMarkExtras: {
        ClearMarks(t);
        for (int a = 0, b; a < t.view.n; a = b) {
            int keep = a;
            for (b = a; b < t.view.n && At(t, b)->group == At(t, a)->group; b++) {
                Entry *x = At(t, b), *k = At(t, keep);
                if (x->time < k->time || (x->time == k->time && x->len < k->len)) keep = b;
            }
            for (int i = a; i < b; i++) At(t, i)->marked = i != keep;
        }
        CountMarks(t);
        break;
    }
    case cRename:
        if (t.marked > 1) { OpenRename(ui, t); break; }
        if (!e) break;
        {
            Str n = t.list->Name(*e);
            size_t slash = n.rfind(L'\\');
            size_t skip = slash == Str::npos ? 0 : slash + 1;
            g_edit.Set(n.substr(skip));
            t.renaming = t.cursor;
            Reveal(ui, t);
            ui.Focus(RenameId(t), 0, e->ext < e->len ? int(e->ext - 1 - skip) : -1);      // leave the extension alone
        }
        break;
    case cView: g_info = !g_info; break;
    case cEdit:
        if (!e || e->dir) break;
        if (!Start(ui, L"edit", p, nullptr, t.path) && GetLastError() != ERROR_CANCELLED) {
            wchar_t q[kMaxPath + 4];
            Fmt(q, L"\"%s\"", p);
            if (!Start(ui, nullptr, WindowsProgram(L"notepad.exe"), q, t.path)) ChooseApp(ui, p);
        }
        break;
    case cCopyRight: case cCopyLeft: case cMoveRight: case cMoveLeft: {
        bool right = c == cCopyRight || c == cMoveRight, move = c == cMoveRight || c == cMoveLeft;
        if (!other) { AskOp(ui, t, move ? Op::Move : Op::Copy); break; }
        const wchar_t *side = right ? L"right" : L"left", *arrow = right ? L"Left" : L"Right";
        wchar_t b[120];
        if (c != Across(move)) { ui.Toast(Fmt(b, L"These are on the %s already. Use the %s key instead", side, arrow), icon::Info); break; }
        if (Cur(other).arc) { ui.Toast(Fmt(b, L"The %s pane shows an archive, and those can't be changed", side), icon::Info); break; }
        if (!IsFiles(other)) { ui.Toast(Fmt(b, L"Open a folder on the %s first", side), icon::Info); break; }
        if (!Icmp(t.path, Cur(other).path)) { ui.Toast(L"Both panes show the same folder", icon::Info); break; }
        g_op_paths.Clear();
        if ((g_op_count = Targets(t, g_op_paths)) == 0) break;
        GiveOp(ui, move ? Op::Move : Op::Copy, Cur(other).path);        // at once: it can be undone
        ClearMarks(t);
        break;
    }
    case cPack: AskPack(ui, t); break;
    case cCopyTo: AskOp(ui, t, Op::Copy); break;
    case cMoveTo: AskOp(ui, t, Op::Move); break;
    case cDelete: if (bin) AskErase(ui, t, false); else AskOp(ui, t, Op::Delete); break;
    case cBin: if (t.kind == Kind::Files) { if (!bin) Navigate(ui, t, kBin); } else NewTab(ui, g_focus, Kind::Files, kBin); break;
    case cNetwork: OpenPlace(ui, kNet); break;
    case cSignIn: AskSign(ui, t.path, 0, false); break;
    case cRestore:
        g_op_paths.Clear();
        if ((g_op_count = BinTargets(t, g_op_paths, false)) != 0) { GiveOp(ui, Op::Restore, nullptr); ClearMarks(t); }
        break;
    case cEmptyBin: AskErase(ui, t, true); break;
    case cEject: Eject(ui, t.path[0]); break;
    case cNewFolder: FreshName(t, L"New folder", L""); ui.OpenDialog(kNewFolder, &g_edit); break;
    case cNewFile: FreshName(t, L"New file", L".txt"); g_txt = true; ui.OpenDialog(kNewFile, &g_edit, g_edit.len - 4); break;      // leave the extension alone
    case cContext: {
        ui.OpenMenu(kContext, CursorPlace(t));
        if (!bin && !t.arc && !t.net) WarmShellMenu(t.path, g_skip);
        break;
    }
    case cWinMenu: WindowsMenu(ui, !e, CursorPlace(t)); break;
    case cMenuExts:
        ui.Later([](Ui& ui) {
            Tab& t = Cur();
            wchar_t p[kMaxPath] = L"";
            if (Entry* e = At(t, t.cursor)) JoinPath(t.path, t.list->Name(*e), p);
            ListMenuExts(t.path, p, g_exts);
            ui.OpenPalette(kMenuExts, g_pal);
            g_pal.stay = true;
        });
        break;
    case cNewWindow: OpenWindow(ui, t, false); break;
    case cTabWindow: {
        int all = 0;
        for (Pane* q : g_panes) all += q->tabs.n;
        if (all > 1 && OpenWindow(ui, t, false)) CloseTab(ui, g_focus, g_focus->active);
        break;
    }
    case cWinE: case cNotWinE: {
        g_win_e = SetWinE(c == cWinE);
        bool ok = c == cWinE ? g_win_e != WinE::Off : g_win_e == WinE::Off;
        ui.Toast(!ok ? L"Windows did not allow that" : c == cNotWinE ? L"Win+E opens File Explorer again" : g_win_e == WinE::On ? L"Win+E opens Dirk now, and after each sign-in. Keep dirk.exe where it is" : L"Win+E opens Dirk from the next sign-in on", ok ? info.icon : icon::Info);
        break;
    }
    case cNotStandard: {
        bool ok = DropStandard();
        g_standard = IsStandard();
        ui.Toast(ok ? L"Folders open as they did before" : L"Windows did not allow all of that", ok ? info.icon : icon::Info);
        break;
    }
    case cUndo: case cRedo: Undo(ui, c == cRedo); break;
    case cQuit: ui.Quit(); break;
    case cOtherPane: SetFocus(ui, other); break;
    case cSplit: {
        if (other) { ui.Toast(Say(L"There are two panes already. Ctrl+Shift+W closes this one"), icon::Info); break; }
        Pane* n = NewPane();
        NewTab(ui, n, Kind::Files, here);
        SetFocus(ui, n);
        break;
    }
    case cClosePane: if (g_panes.n > 1) while (g_focus->tabs.n) CloseTab(ui, g_focus, 0); break;
    case cSwap:
        if (other) {
            Arr<Tab*> tabs = g_focus->tabs;
            int active = g_focus->active;
            g_focus->tabs = other->tabs;
            g_focus->active = other->active;
            other->tabs = tabs;
            other->active = active;
            SetFocus(ui, other);
        }
        break;
    case cMirror: case cOpenOther: {
        const wchar_t* dir = c == cOpenOther && e && Enterable(*t.list, *e, true) ? p : t.path;
        if (!other) {
            other = NewPane();
            NewTab(ui, other, Kind::Files, dir);
        } else if (IsList(other)) Navigate(ui, Cur(other), dir);
        else NewTab(ui, other, Kind::Files, dir);
        if (c == cOpenOther) SetFocus(ui, other);       // opening goes there, showing stays here
        break;
    }
    case cCompare: {
        if (!IsList(other) || !t.list || !Cur(other).list) { ui.Toast(L"Open a folder in both panes to compare them", icon::Info); break; }
        Listing& o = *Cur(other).list;
        struct Item { u64 name; const Entry* e; };
        Arr<Item> idx;
        idx.Reserve(o.items.n);
        for (Entry& x : o.items) idx.Push({HashName(o.Name(x)), &x});
        Sort(idx.data, idx.n, [](const Item& a, const Item& b) { return a.name < b.name; });
        ClearMarks(t);
        for (int i : t.view) {
            Entry& x = t.list->items[i];
            u64 h = HashName(t.list->Name(x));
            int lo = 0, hi = idx.n;
            while (lo < hi) { int m = (lo + hi) / 2; if (idx[m].name < h) lo = m + 1; else hi = m; }
            Item* f = idx.begin() + lo;
            // Missing there, or newer here. Two seconds of slack for FAT timestamps.
            x.marked = f == idx.end() || f->name != h || (!x.dir && x.time > f->e->time + 20000000ull);
        }
        idx.Free();
        CountMarks(t);
        wchar_t b[96];
        if (t.marked) ui.Toast(Fmt(b, L"Marked %d new or newer %s", t.marked, t.marked == 1 ? L"item" : L"items"), icon::Check);
        else ui.Toast(L"Nothing here is missing from the other pane or newer", icon::Check);
        break;
    }
    case cNewTab: NewTab(ui, g_focus, Kind::Files, here, g_focus->active + 1); break;
    case cCloseTab: CloseTab(ui, g_focus, g_focus->active); break;
    case cReopen:
        if (g_closed.n) {
            wchar_t* s = g_closed[0];
            g_closed.Remove(0);
            NewTab(ui, g_focus, Kind::Files, s, g_focus->active + 1);
            free(s);
        }
        break;
    case cNextTab: g_focus->active = (g_focus->active + 1) % g_focus->tabs.n; ui.Focus(0); break;
    case cPrevTab: g_focus->active = (g_focus->active + g_focus->tabs.n - 1) % g_focus->tabs.n; ui.Focus(0); break;
    case cPath: g_edit.Set(t.path); t.editing_path = true; ui.Focus(PathId(t), t.net && !t.path[2] ? g_edit.len : 0, -1); break;       // in the network a name is typed after it
    case cBack: History(ui, t, t.back, t.fwd); break;
    case cForward: History(ui, t, t.fwd, t.back); break;
    case cUp: GoUp(ui, t); break;
    case cRefresh: Load(ui, t); break;
    case cSizes: SizeFolders(ui, t); break;
    case cBookmark:
        if (IsBookmark(t.path)) {
            for (int i = 0; i < g_bookmarks.n; i++) if (!Icmp(g_bookmarks[i], t.path)) { free(g_bookmarks[i]); g_bookmarks.Remove(i); break; }
            ui.Toast(L"Bookmark removed", icon::Star);
        } else {
            g_bookmarks.Push(_wcsdup(t.path));
            ui.Toast(L"Bookmarked", icon::StarFill);
        }
        break;
    case cFilter:
        if (!ui.IsFocused(FilterId(t)) || bin || t.net) { ui.Focus(FilterId(t)); break; }
        [[fallthrough]];
    case cSearch:
        t.search = !t.search || (c == cSearch && !ui.IsFocused(FilterId(t)));
        if (t.flat) { t.flat = false; Load(ui, t); }
        ui.Focus(FilterId(t), t.filter.len, -1);
        SyncSearch(ui, t);
        break;
    case cMark:
        if (!e) break;
        e->marked = !e->marked;
        CountMarks(t);
        if (t.cursor + 1 < t.view.n) MoveCursor(ui, t, t.cursor + 1, 0);
        break;
    case cMarkAll: for (int i : t.view) t.list->items[i].marked = true; CountMarks(t); break;
    case cInvert: for (int i : t.view) t.list->items[i].marked = !t.list->items[i].marked; CountMarks(t); break;
    case cSameType: {
        Str x = e ? t.list->Ext(*e) : Str{};
        wchar_t b[64];
        g_edit.Set(x.empty() || x.size() > 40 ? Str{L"*"} : Fmt(b, L"*.%.*s", (int)x.size(), x.data()));
        ui.OpenDialog(kSelectMask, &g_edit);
        break;
    }
    case cCopy: case cCut: {
        Arr<wchar_t> paths;
        if (int n = Targets(t, paths)) {
            wchar_t b[64];
            if (!(t.arc ? ClipboardPutPacked(ui.hwnd, paths) : ClipboardPutFiles(ui.hwnd, paths, c == cCut))) ui.Toast(kClipBusy, icon::Info);
            else ui.Toast(Fmt(b, L"%s %d %s, ready to paste", c == cCut ? L"Cut" : L"Copied", n, n == 1 ? L"item" : L"items"), info.icon);
        }
        paths.Free();
        break;
    }
    case cPaste: {
        bool cut;
        g_op_paths.Clear();
        if (!ClipboardOpen(ui.hwnd)) { ui.Toast(kClipBusy, icon::Info); break; }
        CloseClipboard();
        if (ClipboardGetFiles(ui.hwnd, g_op_paths, g_op_count, cut)) { GiveOp(ui, cut ? Op::Move : Op::Copy, t.path); if (cut) ClipboardClear(ui.hwnd); }
        else if (OpJob* j = StartPaste(ui.hwnd, t.path)) { g_ops_running++; g_jobs.Push(j); }
        else ui.Toast(L"There is nothing on the clipboard that can be pasted here", icon::Info);
        break;
    }
    case cCopyPath: {       // one on each line
        Arr<wchar_t> text;
        int n = 0;
        EachTarget(t, [&](Entry& x) {
            if (bin) Fmt(p, L"%.*s", (int)x.len, t.list->Name(x).data()); else JoinPath(t.path, t.list->Name(x), p);
            if (n++) memcpy(text.Grow(2), L"\r\n", 2 * sizeof(wchar_t));
            size_t len = wcslen(p);
            memcpy(text.Grow((int)len), p, len * sizeof(wchar_t));
        });
        if (!ui.SetClipboard(n ? Str{text.data, (size_t)text.n} : Str{t.path})) ui.Toast(kClipBusy, icon::Info);
        else ui.Toast(n > 1 ? Fmt(p, L"%d paths copied", n) : Str{L"Path copied"}, icon::Copy);
        text.Free();
        break;
    }
    case cOpen: OpenMarked(ui, t); break;
    case cOpenWith: Open(ui, t, t.cursor, true); break;
    case cUnpack: {
        // The marked archives, or the one under the cursor, or else the one that this is in.
        Arr<wchar_t> list;
        auto add = [&](const wchar_t* a) { int n = (int)wcslen(a) + 1; memcpy(list.Grow(n), a, n * sizeof(wchar_t)); };
        if (!t.arc) Targets(t, list);
        else { wcsncpy_s(p, t.path, t.arc); add(p); list.Push(0); }
        int done = 0;
        for (const wchar_t* a = list.data; a && *a; a += wcslen(a) + 1) {
            wchar_t to[kMaxPath];
            const wchar_t* leaf = wcsrchr(a, L'\\');
            if (!leaf || !IsArchive(leaf + 1, true) || !ParentOf(a, to)) continue;
            size_t n = wcslen(a);
            g_op_paths.Clear();
            memcpy(g_op_paths.Grow((int)n), a, n * sizeof(wchar_t));
            memcpy(g_op_paths.Grow(4), L"\\*\0", 4 * sizeof(wchar_t));
            g_op_count = 1;
            GiveOp(ui, Op::Copy, to);
            done++;
        }
        list.Free();
        if (!done) ui.Toast(L"Move the cursor to an archive first, such as a zip file", icon::Info);
        else ClearMarks(t);
        break;
    }
    case cChooseApp: if (e && !e->dir) ChooseApp(ui, p); break;
    case cOpenTab: if (e && Enterable(*t.list, *e, true)) NewTab(ui, g_focus, Kind::Files, p, g_focus->active + 1); break;
    case cExplorer: {
        if (!e) { Start(ui, L"open", t.path, nullptr, nullptr); break; }      // this verb stays with Explorer, also if Dirk is the default
        wchar_t arg[kMaxPath + 16];
        Fmt(arg, L"/select,\"%s\"", p);
        Start(ui, nullptr, WindowsProgram(L"explorer.exe"), arg, nullptr);
        break;
    }
    case cTerminal: {
        wchar_t arg[kMaxPath + 16], wt[kMaxPath];
        Fmt(arg, L"-d \"%s\\.\"", t.path);      // the trailing dot keeps "C:\" from escaping the quote
        if (!InPath(L"wt.exe", wt, false) || !Start(ui, nullptr, wt, arg, t.path)) Start(ui, nullptr, WindowsProgram(L"System32\\WindowsPowerShell\\v1.0\\powershell.exe"), nullptr, t.path);
        break;
    }
    case cProperties: {
        SHELLEXECUTEINFOW x{sizeof x};
        x.fMask = SEE_MASK_INVOKEIDLIST;
        x.hwnd = ui.hwnd;
        x.lpVerb = L"properties";
        x.lpFile = e ? p : t.path;
        ShellExecuteExW(&x);
        break;
    }
    case cFlat: t.flat = !t.flat; t.search = t.dupes = false; t.scroll = {}; t.cursor = -1; Load(ui, t); break;
    case cHidden: g_hidden = !g_hidden; for (Pane* q : g_panes) for (Tab* x : q->tabs) { if (x->dupes || (x->list && x->list->search)) Load(ui, *x); else Rebuild(*x); } break;
    case cIgnored:
        g_ignored = !g_ignored;
        for (Pane* q : g_panes) for (Tab* x : q->tabs) {
            if (!x->list) continue;
            if (!g_ignored) for (Entry& i : x->list->items) i.marked &= !i.ignored;     // never act on what is out of sight
            CountMarks(*x);
            if (x->list->flat) Load(ui, *x); else Rebuild(*x);
        }
        ui.Toast(g_ignored ? L"Showing files ignored by git" : L"Hiding files ignored by git", icon::Eye);
        break;
    case cGrid: SetZoom(ui, t, t.zoom < 3 ? 4 : 0); break;
    case cBigger: SetZoom(ui, t, t.zoom + 1); break;
    case cSmaller: SetZoom(ui, t, t.zoom - 1); break;
    case cGroup: GroupBy(ui, t, t.sort); break;
    case cGroupDate: GroupBy(ui, t, SortDate); break;
    case cGroupType: GroupBy(ui, t, SortType); break;
    case cGroupSize: GroupBy(ui, t, SortSize); break;
    case cSortName: SortBy(ui, t, SortName); break;
    case cSortDate: SortBy(ui, t, SortDate); break;
    case cSortType: SortBy(ui, t, SortType); break;
    case cSortSize: SortBy(ui, t, SortSize); break;
    case cViewBelow: {
        int i = FindView(t.path);
        bool on = i < 0 || !g_views[i].below;
        if (i >= 0) ForgetView(i);
        FolderView v{_wcsdup(t.path), t.zoom, t.sort, t.asc, t.grouped, on};
        if (on || !SameView(v, ViewAbove(t.path))) g_views.Push(v); else free(v.path);
        ui.Toast(on ? L"Subfolders without a view of their own now look like this one" : L"Only this folder looks like this now", icon::Folder);
        ShowViews();

        break;
    }
    case cViewNormal:
        g_normal = {nullptr, t.zoom, t.sort, t.asc, t.grouped, false};
        for (int i = g_views.n; i--;) if (!g_views[i].below && SameView(g_views[i], ViewAbove(g_views[i].path))) ForgetView(i);
        ui.Toast(L"Folders without a view of their own now look like this one", icon::Folder);
        ShowViews();

        break;
    case cViewForget:
        ForgetView(FindView(t.path));
        UseView(t);
        Rebuild(t);
        SetZoom(ui, t, t.zoom);
        break;
    case cSidebar: g_side = !g_side; break;
    case cFBar: g_fbar = !g_fbar; break;
    case cPerf: g_perf = !g_perf; break;
    case cAnim: ui.animations = !ui.animations; ui.Toast(ui.animations ? L"Animations on" : L"Animations off", icon::Bolt); break;
    case cUiBigger: ui.SetZoom(ui.GetZoom() + 0.1f); break;
    case cUiSmaller: ui.SetZoom(ui.GetZoom() - 0.1f); break;
    case cUiReset: ui.SetZoom(1); break;
    case cThemeSystem: case cThemeLight: case cThemeDark: case cThemeMidnight: case cThemeEmber: ui.SetTheme(ThemeMode(c - cThemeSystem)); break;
    case cWinAccent: { static bool on; on = !on; ui.SetAccent(on ? ui.SystemAccent() : Color{}); break; }
    case cMillion: NewTab(ui, g_focus, Kind::Million, nullptr); break;
    case cGallery: NewTab(ui, g_focus, Kind::Gallery, nullptr); break;
    default: break;
    }
    ui.Redraw();
}

// --------------------------------------------------------------------- views
static bool Caption(Ui& ui, Rect& bar) {        // whichever strip reaches the top right corner holds the window buttons
    if (bar.y0 > 0 || bar.x1 < ui.window.x1 - 0.5f) return false;
    ui.CaptionButtons(bar);
    return true;
}

static void NavBar(Ui& ui, Rect r, Tab& t) {
    const Theme& th = ui.theme;
    bool files = t.kind == Kind::Files;
    wchar_t up[kMaxPath];
    r = r.Inset(4, 3);
    if (!files) { ui.Text(r.Inset(8, 0), t.title, {}, th.muted); return; }
    if (ui.IconButton(r.CutLeft(26), icon::Back, Say(L"Back (Alt+Left)"), t.back.n, 12)) Exec(ui, cBack);
    if (ui.IconButton(r.CutLeft(26), icon::Forward, Say(L"Forward (Alt+Right)"), t.fwd.n, 12)) Exec(ui, cForward);
    if (ui.IconButton(r.CutLeft(26), icon::Up, L"Up (Backspace)", ParentOf(t.path, up), 12)) Exec(ui, cUp);
    bool star = IsBookmark(t.path);
    if (ui.IconButton(r.CutLeft(26), star ? icon::StarFill : icon::Star, star ? Say(L"Remove bookmark (Ctrl+D)") : Say(L"Bookmark this folder (Ctrl+D)"), true, 12)) Exec(ui, cBookmark);
    r.CutLeft(4);
    if (InBinTab(t)) {
        if (ui.IconButton(r.CutRight(26), icon::Delete, L"Empty the Recycle Bin", t.list && t.list->bin && t.list->items.n, 12)) Exec(ui, cEmptyBin);
        if (ui.IconButton(r.CutRight(26), icon::Undo, L"Restore (Enter)", t.cursor >= 0, 12)) Exec(ui, cRestore);
    }
    if (ui.IconButton(r.CutRight(26), icon::More, Say(L"Item menu (F10)"), true, 12)) ui.OpenMenu(kContext, {r.x1 + 26, r.y1 + 4});
    if (ui.IconButton(r.CutRight(26), t.zoom < 3 ? icon::Grid : icon::List, t.zoom < 3 ? Say(L"Thumbnails (Alt+G)") : Say(L"Details (Alt+G)"), true, 12)) Exec(ui, cGrid);
    r.CutRight(4);

    // The branch, how far it is from the one it follows, and how much has changed.
    const GitMsg* git = InBinTab(t) || t.arc || t.net || t.editing_path ? nullptr : GitOf(t.path);
    if (git && git->branch[0] && r.W() > 220) {
        wchar_t b[160], ahead[24] = {}, behind[24] = {}, tip[200];
        if (git->ahead) Fmt(ahead, L" \u2191%d", git->ahead);
        if (git->behind) Fmt(behind, L" \u2193%d", git->behind);
        TextStyle gs{Font::Text, 11.5f};
        Str s = Fmt(b, L"%s%s%s", git->branch, ahead, behind);
        float w = Min(ui.TextWidth(s, gs) + (git->changes ? 26 : 16), r.W() * 0.4f);
        Rect c = r.CutRight(w).Center(w, 18);
        r.CutRight(6);
        Signal sig = ui.Interact(PathId(t) + 9, c);
        bool on = WantsGit(ParseQuery(t.filter.View()));
        if (sig.hot || on) ui.Fill(c, on ? th.selection : th.hover, 3);
        ui.Box(c, {}, th.border, 3);
        Rect in = c.Inset(8, 0);
        if (git->changes) { Rect dot = in.CutRight(6).Center(6, 6); ui.Fill(dot, Rgb(th.dark ? 0xE0B050 : 0x9A6700), 3); in.CutRight(4); }
        ui.Text(in, s, gs, th.muted);
        ui.Tooltip(sig, PathId(t) + 9, git->unsafe ? Str{L"Changes are not shown: this repository's own settings could start programs"} : git->off ? Str{L"Git gave no answer, so changes are not shown"} :
                   !git->changes ? Str{L"Nothing has changed"} : git->deleted ? Fmt(tip, L"%d changed, %d deleted. Click to show the changed ones", git->changes - git->deleted, git->deleted) :
                   Fmt(tip, git->changes == 1 ? L"%d change. Click to show it" : L"%d changes. Click to show only those", git->changes));
        if (sig.clicked && (git->changes || on)) Exec(ui, cChanged);
    }

    if (t.editing_path) {
        ui.TextField(r, PathId(t), g_edit, L"Type a path");
        bool enter = ui.Key(VK_RETURN);
        if (enter) {
            wchar_t p[kMaxPath];
            if (TypedPath(g_edit.View(), t.path, p)) Navigate(ui, t, p);
            t.editing_path = false;
            ui.Focus(0);
        } else if (ui.Key(VK_ESCAPE) || !ui.IsFocused(PathId(t))) {
            t.editing_path = false;
            if (ui.IsFocused(PathId(t))) ui.Focus(0);
            ui.Redraw();
        }
        return;
    }

    // Breadcrumb
    ui.PushClip(r);
    struct Part { int start, end; };
    Part parts[64];
    int n = 0, len = (int)wcslen(t.path);
    if (t.path[0] == '\\' && t.path[1] == '\\') parts[n++] = {0, 2};
    auto text = [&](const Part& p) { return p.end == 2 && !p.start && n && t.path[0] == '\\' ? Str{L"Network"} : Str{t.path + p.start, size_t(p.end - p.start)}; };
    for (int i = 0; i < len && n < 64;) {
        while (i < len && t.path[i] == '\\') i++;
        int s = i;
        while (i < len && t.path[i] != '\\') i++;
        if (i > s) parts[n++] = {s, i};
    }
    TextStyle ts{Font::Text, 12};
    float need = 0;
    int first = n;
    while (first > 0) {     // drop leading parts until the rest fits
        float w = ui.TextWidth(text(parts[first - 1]), ts) + 25;
        if (need + w > r.W() && first < n) break;
        need += w;
        first--;
    }
    ui.PushId(0xB4EA);
    int go = -1;
    for (int i = first; i < n; i++) {
        Str s = text(parts[i]);
        Rect b = r.CutLeft(Min(ui.TextWidth(s, ts) + 13, r.W()));
        Signal sig = ui.Interact(ui.MakeId((u64)i), b);
        if (sig.hot) ui.Fill(b, sig.held ? th.press : th.hover, 3);
        ui.Text(b.Inset(6, 0), s, ts, i == n - 1 || sig.hot ? th.text : th.faint);
        if (sig.clicked) go = i;
        if (i < n - 1 && r.W() > 12) ui.Icon(r.CutLeft(12), icon::ChevronRight, 7, th.faint);
    }
    Signal rest = ui.Interact(ui.MakeId(999), r);
    ui.Tooltip(rest, 0, Say(L"Click to type a path (Ctrl+L)"));
    if (rest.hot) ui.SetCursor(Cursor::Text);
    ui.PopId();
    ui.PopClip();
    if (rest.clicked || (go >= 0 && go == n - 1)) Exec(ui, cPath);
    else if (go >= 0) {
        wchar_t p[kMaxPath];
        wcsncpy_s(p, t.path, parts[go].end);
        if (go == 0 && p[1] == ':') wcscat_s(p, L"\\");
        Navigate(ui, t, p);
    }
}

static void Eject(Ui& ui, wchar_t letter);
static void PlaceRow(Ui& ui, Rect row, u64 id, const wchar_t* name, const wchar_t* path, wchar_t glyph, const Place* drive, bool cursor) {
    const Theme& th = ui.theme;
    Tab& t = Cur();
    // The button lies on the row, so it has to ask for the mouse first.
    bool loose = drive && drive->loose, eject = false;
    Rect button = Rect{row.x1 - 28, row.y0, row.x1 - 4, row.y1}.Center(24, 24);
    if (loose) eject = ui.Interact(ui.MakeId(id + 0x10000), button).clicked;
    Signal s = ui.Interact(ui.MakeId(id), row);
    bool here = t.kind == Kind::Files && !Icmp(t.path, path);
    if (cursor) ui.Box(row, Fade(th.accent, th.dark ? 0.42f : 0.28f), th.accent, 0);     // like the cursor in a list
    else if (here) ui.Fill(row, th.selection);
    else if (s.hot) ui.Fill(row, s.held ? th.press : th.hover);
    if (g_dropping && row.Contains(ui.mouse) && !IsNet(path)) { wcscpy_s(g_drag.target, path); g_drag.hl = row; }
    if (drive && drive->net) ui.Tooltip(s, ui.MakeId(id), drive->share);
    if (loose) {
        bool over = button.Contains(ui.mouse);
        wchar_t tip[40];
        if (over) ui.Fill(button, th.press, 3);
        ui.Icon(button, icon::Eject, 12, over ? th.text : th.muted);
        Signal hint{};
        hint.hot = over;
        ui.Tooltip(hint, 0, Fmt(tip, L"Eject drive %c:", path[0]));
        if (eject) Eject(ui, path[0]);
    }
    Rect in = row;
    in.CutLeft(26);
    in.CutRight(loose ? 4.0f : 8.0f);
    if (loose) in.CutRight(28);
    Rect ic = in.CutLeft(16);
    in.CutLeft(8);
    if (!DrawPathIcon(ui, ic, path)) ui.Icon(ic, glyph, 13, th.muted);
    if (drive) {
        wchar_t sz[32], txt[48];
        bool full = loose && !drive->free_bytes;        // a disc: nothing is ever free, so that says little
        Str f = FormatSize(full ? drive->total : drive->free_bytes, sz);
        bool known = drive->total && !drive->off;
        Rect top{in.x0, row.y0 + (known ? 2 : 0), in.x1, row.y1 - (known ? 8 : 0)};
        Str space = drive->off ? L"not connected" : drive->locked ? L"locked" : !known ? Str{} : Fmt(txt, full ? L"%.*s" : L"%.*s free", (int)f.size(), f.data());
        ui.Text(top, space, {Font::Text, 11}, th.faint, Align::Right);
        top.CutRight(ui.TextWidth(space, {Font::Text, 11}) + 6);
        ui.Text(top, name, {Font::Text, 12}, drive->off ? th.muted : th.text);
        if (known) ui.Progress({in.x0, row.y1 - 8, in.x1, row.y1 - 5}, drive->used, full ? th.faint : drive->used > 0.9f ? th.danger : th.accent);
    } else ui.Text(in, name, {Font::Text, 12}, here || s.hot ? th.text : Mix(th.muted, th.text, 0.5f));
    if (s.clicked) OpenPlace(ui, path);
    if (s.middle_clicked) NewTab(ui, g_focus, Kind::Files, path);
}

static void SidebarView(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    ui.Fill(r, th.side);
    Rect top = r.CutTop(ux::Title);
    ui.Fill(top, th.window);
    ui.Fill({top.x0, top.y1 - 1, top.x1, top.y1}, th.border);
    ui.PushId(0x51DE);
    top = top.Inset(4, 3);
    if (ui.IconButton(top.CutLeft(28), icon::Sidebar, Say(L"Hide sidebar (Ctrl+B)"), true, 13)) Exec(ui, cSidebar);
    if (ui.IconButton(top.CutRight(28), icon::Bolt, Say(L"All commands (F1)"), true, 13)) Exec(ui, cPalette);
    if (ui.IconButton(top.CutRight(28), icon::Search, Say(L"Go to folder (Ctrl+P)"), true, 13)) Exec(ui, cGoTo);

    if (g_perf) {
        static double sampled = -10;
        static u64 mem;
        if (ui.time - sampled > 1) {
            PROCESS_MEMORY_COUNTERS_EX pm{};
            GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
            mem = pm.PrivateUsage;
            sampled = ui.time;
        }
        wchar_t b[64], z[32];
        Rect box = r.CutBottom(84);
        ui.Fill({box.x0, box.y0, box.x1, box.y0 + 1}, th.border);
        box = box.Inset(12, 8);
        TextStyle ts{Font::Mono, 11};
        ui.Text(box.CutTop(17), Fmt(b, L"frame   %.2f ms", ui.stats.cpu_ms), ts, th.muted);
        ui.Text(box.CutTop(17), Fmt(b, L"quads   %d, %d draw", ui.stats.quads, ui.stats.draw_calls), ts, th.muted);
        Str m = FormatSize(mem, z);
        ui.Text(box.CutTop(17), Fmt(b, L"memory  %.*s", (int)m.size(), m.data()), ts, th.muted);
        ui.Text(box.CutTop(17), Fmt(b, L"start   %.0f ms", ui.stats.startup_ms), ts, th.muted);
    }

    int drives = 0;
    for (Place& p : g_places) drives += p.drive;
    double content = 3 * 26 + 12 + (g_open_marks ? Max(1, g_bookmarks.n) * 24 : 0) + (g_open_drives ? drives * 32 : 0) +
                     (g_open_places ? (g_places.n - drives) * 24 : 0);
    static Scroll scroll;
    int row = 0, at = g_side_keys ? g_side_at : -1;
    if (g_side_reveal && at >= 0) {
        Arr<SideRow>& rows = SideRows();
        if (at < rows.n) {
            bool first = !at || rows[at - 1].sec != rows[at].sec;       // with the heading above it
            ui.ScrollTo(scroll, rows[at].y - (first ? 26 : 0), rows[at].y + rows[at].h + 8, r.H());
        }
    }
    g_side_reveal = false;
    ui.BeginScroll(r, ui.MakeId(1), content, scroll);
    Rect in = r.Offset(0, 4 - (float)scroll.pos);
    in.y1 = in.y0 + 10000;
    ui.Section(in.CutTop(26), L"Bookmarks", icon::Star, g_open_marks);
    if (g_open_marks) {
        if (!g_bookmarks.n) ui.Text(in.CutTop(24).Inset(30, 0), Say(L"Ctrl+D adds this folder"), {Font::Text, 11.5f}, th.faint);
        for (int i = 0; i < g_bookmarks.n; i++) {
            const wchar_t* p = g_bookmarks[i];
            PlaceRow(ui, in.CutTop(24), 5000 + i, LeafOf(p), p, IsNet(p) ? icon::Network : icon::Folder, nullptr, row++ == at);
        }
    }
    ui.Section(in.CutTop(26), L"Drives", icon::Drive, g_open_drives);
    if (g_open_drives) for (int i = 0; i < g_places.n; i++)
        if (g_places[i].drive) PlaceRow(ui, in.CutTop(32), 100 + i, g_places[i].name, g_places[i].path, g_places[i].icon, &g_places[i], row++ == at);
    ui.Section(in.CutTop(26), L"Places", icon::Home, g_open_places);
    if (g_open_places) for (int i = 0; i < g_places.n; i++)
        if (!g_places[i].drive) PlaceRow(ui, in.CutTop(24), 100 + i, g_places[i].name, g_places[i].path, g_places[i].icon, nullptr, row++ == at);
    ui.EndScroll(r, ui.MakeId(1), content, scroll);
    ui.PopId();
}

// Mouse behaviour shared by rows and tiles.
constexpr u32 kOpened = ~0u;        // that press opened something, so moving on with it drags nothing
static void ItemInput(Ui& ui, Tab& t, int i, const Signal& s, Rect r) {
    if (Stale(t)) return;
    Entry& e = *At(t, i);
    u32 mods = ui.ModsDown();
    if (s.pressed) {
        t.press = mods;
        if (mods & ModShift) MoveCursor(ui, t, i, ModShift);
        else if (mods & ModCtrl) {
            if (!t.marked && t.cursor != i) if (Entry* c = At(t, t.cursor)) c->marked = true;
            t.unmark = e.marked;        // but not yet: this may be the start of a drag
            e.marked = true;
            t.cursor = t.anchor = i;
            CountMarks(t);
        } else {
            if (!e.marked) ClearMarks(t);       // the same here
            t.cursor = t.anchor = i;
        }
        if (s.double_clicked && !mods) { ClearMarks(t); g_open = {&t, i, false}; t.press = kOpened; }
    }
    if (s.held && t.press != kOpened && !t.list->bin && !t.net && !g_drag.from && fabsf(ui.mouse.x - ui.DragStart().x) + fabsf(ui.mouse.y - ui.DragStart().y) > 8) {
        Arr<wchar_t> paths;
        if (Targets(t, paths)) { g_drag.from = &t; if (t.arc) ui.DragFiles(paths, Fetch); else ui.DragFiles(paths); }
        else paths.Free();
    }
    if (s.clicked && !t.press) ClearMarks(t);
    else if (s.clicked && t.press & ModCtrl && !(t.press & ModShift) && t.unmark) { e.marked = false; CountMarks(t); }
    if (s.right_clicked) {
        if (!e.marked) ClearMarks(t);
        t.cursor = t.anchor = i;
        if (mods & ModShift && !t.arc && !t.net) WindowsMenu(ui, false, ui.mouse);
        else { ui.OpenMenu(kContext, ui.mouse); if (!t.list->bin && !t.arc && !t.net) WarmShellMenu(t.path, g_skip); }
    }
    if (t.list->bin) return;
    if (s.middle_clicked && Enterable(*t.list, e)) g_open = {&t, i, true};
    if (g_dropping && !t.arc && t.list->net != NetList::Computers && !(g_drag.from == &t && (e.marked || t.cursor == i)) && r.Contains(ui.mouse)) {
        wchar_t p[kMaxPath];
        JoinPath(t.path, t.list->Name(e), p);
        if (e.dir || TakesFiles(p)) {
            wcscpy_s(g_drag.target, p);
            g_drag.hl = r;
            g_drag.run = !e.dir;
        }
    }
}

static Str SizeText(const Entry& e, wchar_t (&buf)[32]) {
    if (e.vague) return {};
    if (!e.dir || e.sized == Entry::Sized) return FormatSize(e.size, buf);
    if (e.sized == Entry::NoSize) return {};
    if (e.sized == Entry::Sizing && !e.size) return L"\u2026";
    wchar_t num[32];
    Str s = FormatSize(e.size, num);
    if (e.sized == Entry::Sizing) return Fmt(buf, L"%.*s\u2026", (int)s.size(), s.data());
    return Fmt(buf, L"> %.*s", (int)s.size(), s.data());      // parts of it were off limits
}

static void ItemBack(Ui& ui, Rect r, const Tab& t, int i, const Entry& e, bool hot, bool focused, float radius) {
    const Theme& th = ui.theme;
    if (e.marked) ui.Fill(r, Fade(th.accent, th.dark ? 0.24f : 0.18f), radius);
    if (i == t.cursor) {
        if (focused) ui.Box(r, Fade(th.accent, th.dark ? 0.42f : 0.28f), th.accent, radius);
        else ui.Box(r, {}, Mix(th.border, th.faint, 0.5f), radius);
    } else if (hot) ui.Fill(r, th.hover, radius);
}

static void RenameField(Ui& ui, Rect r, Tab& t) {
    ui.TextField(r, RenameId(t), g_edit, L"Name");
    if (ui.Key(VK_RETURN)) { if (FinishRename(ui, t, true, true)) ui.Focus(0); }
    else if (ui.Key(VK_ESCAPE)) { FinishRename(ui, t, false); ui.Focus(0); }
}

static bool GitMark(GitState g, const Theme& th, Str& text, Color& c) {
    static const wchar_t* letters[] = {L"", L"M", L"M", L"A", L"?", L"!", L"\u2022"};
    if (g == GitNone || g > GitWithin) return false;
    text = letters[g];
    bool dark = th.dark;
    c = g == GitConflict ? th.danger : g == GitStaged || g == GitAdded ? Rgb(dark ? 0x6CC58A : 0x1F8A4C) : g == GitNew ? Rgb(dark ? 0x6FB3E0 : 0x1F6FA8) : Rgb(dark ? 0xE0B050 : 0x9A6700);
    return true;
}
static Str GroupName(const Tab& t, const Group& g, wchar_t (&buf)[32]) {
    static const wchar_t* dates[] = {L"Later", L"Today", L"Yesterday", L"Earlier this week", L"Last week", L"Earlier this month", L"Last month", L"Earlier this year", L"No date"};
    static const wchar_t* sizes[] = {L"1 GB and more", L"100 MB to 1 GB", L"10 to 100 MB", L"1 to 10 MB", L"100 KB to 1 MB", L"Under 100 KB", L"Empty"};
    if (g.key == gFolders) return L"Folders";
    if (t.sort == SortDate) return g.key < ARRAYSIZE(dates) ? Str{dates[g.key]} : Fmt(buf, L"%d", (int)g.key);
    if (t.sort == SortSize) return g.key < ARRAYSIZE(sizes) ? sizes[g.key] : L"Unknown size";
    if (t.sort == SortType) return TypeName(*t.list, t.list->items[t.view[g.first]], buf);
    if (g.key == '0') return L"0\u20139";
    if (g.key == '#') return L"Symbols";
    buf[0] = (wchar_t)(UINT_PTR)CharUpperW((LPWSTR)(UINT_PTR)g.key);
    return {buf, 1};
}
// A click marks what is below it.
static void GroupHead(Ui& ui, Rect r, Tab& t, int g, Id id) {
    const Theme& th = ui.theme;
    int first = t.groups[g].first, end = GroupEnd(t, g);
    Signal s = ui.Interact(id, r);
    if (s.pressed && !Stale(t)) {
        if (!(ui.ModsDown() & ModCtrl)) ClearMarks(t);
        for (int i = first; i < end; i++) At(t, i)->marked = true;
        t.cursor = t.anchor = first;
        CountMarks(t);
    }
    wchar_t name[32], num[32];
    Str n = GroupName(t, t.groups[g], name), c = FormatCount(end - first, num);
    TextStyle bold{Font::Semibold, 12}, light{Font::Text, 11.5f};
    r = r.Inset(10, 0);
    r.y0 += 5;
    ui.Text(r, n, bold, s.hot ? th.text : th.muted);
    r.x0 += ui.TextWidth(n, bold) + 8;
    ui.Text(r, c, light, th.faint);
    r.x0 += ui.TextWidth(c, light) + 10;
    float y = r.y0 + (int)(r.H() / 2);
    if (r.W() > 0) ui.Fill({r.x0, y, r.x1, y + 1}, th.border);
}

// Splits a name over two lines, if possible where a word ends. What does not fit in the second is cut off when drawn.
static void TwoLines(Ui& ui, Str n, float w, TextStyle st, Str& a, Str& b) {
    a = n;
    b = {};
    if (ui.TextWidth(n, st) <= w) return;
    size_t fit = 1, over = n.size();
    while (over - fit > 1) { size_t mid = (fit + over) / 2; if (ui.TextWidth(n.substr(0, mid), st) <= w) fit = mid; else over = mid; }
    size_t cut = fit;
    for (size_t k = fit; k > fit / 3 && k; k--) if (wcschr(L" -_.,)+", n[k - 1]) || n[k] == ' ') { cut = k; break; }
    if (cut > 1 && IS_LOW_SURROGATE(n[cut])) cut--;
    a = n.substr(0, cut);
    b = n.substr(cut);
    while (b.size() > 1 && b[0] == ' ') b = b.substr(1);
}

static bool NetMessage(Ui& ui, Rect r, Tab& t);
static void FilesView(Ui& ui, Rect r, Tab& t, bool focused) {
    const Theme& th = ui.theme;
    Id id = ui.MakeId(L"files");
    // Going to a folder that takes long to read: what was there stays for a moment, so that nothing flashes for all others.
    bool late = Stale(t) && ui.time - t.load_started > 0.4;
    if (Stale(t) && !late) ui.WakeIn(0.41 - (ui.time - t.load_started));

    if (t.unsorted && t.renaming < 0) {
        // Large result lists take longer to sort, so do it less often: at most a tenth of the time.
        if (ui.time >= t.next_sort) {
            LARGE_INTEGER a, b, f;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            Rebuild(t, true);
            QueryPerformanceCounter(&b);
            t.unsorted = false;
            t.next_sort = ui.time + Max(0.05, 10.0 * (b.QuadPart - a.QuadPart) / f.QuadPart);
        } else ui.WakeIn(t.next_sort - ui.time);
    }
    if (t.changed_at && t.dupes) {      // looking again would take too long
        t.changed_at = 0;
        if (!t.job && t.list) {
            int row = t.cursor;
            t.view.Clear();             // it refers to items that may go
            t.groups.Clear();
            CountDupes(t, true);
            CountMarks(t);
            Rebuild(t);
            t.cursor = t.anchor = Min(row, t.view.n - 1);
        }
    }
    if (t.changed_at && !t.loading) {
        double wait = t.changed_at + 0.2 - ui.time;
        if (wait <= 0) Load(ui, t); else ui.WakeIn(wait);
    }
    if (t.zoom < 3) {
        // Narrow panes show fewer columns.
        static Column cols[3][4] = {{{L"Name", 0, 120}, {L"Modified", 122, 70}, {L"Type", 80, 50}, {L"Size", 68, 50, Align::Right}},
                                    {{L"Name", 0, 120}, {L"Modified", 122, 70}, {L"Size", 68, 50, Align::Right}},
                                    {{L"Name", 0, 100}, {L"Size", 68, 50, Align::Right}}};
        static const u8 kinds[3][4] = {{SortName, SortDate, SortType, SortSize}, {SortName, SortDate, SortSize}, {SortName, SortSize}};
        for (auto& c : cols) c[1].title = &c == &cols[2] ? c[1].title : t.list && t.list->bin ? L"Deleted" : L"Modified";
        int set = r.W() > 520 ? 0 : r.W() > 380 ? 1 : 2, count = 4 - set, at = -1;
        for (int i = 0; i < count; i++) if (kinds[set][i] == t.sort) at = i;
        Rect head = r.CutTop(24);
        for (int i = 1; i < count; i++) cols[set][i].width = g_col_w[kinds[set][i]];
        int col = ui.TableHeader(head, id ^ 0x40, cols[set], count, at, t.asc);
        for (int i = 1; i < count; i++) g_col_w[kinds[set][i]] = cols[set][i].width;
        ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
        r.y0 += 1;
        if (col >= 0) SortBy(ui, t, (SortColumn)kinds[set][col]);
        if (!t.list || late || t.list->error || !t.view.n) goto message;

        float h = RowH(t);
        double content = ContentH(t) + 4;
        ui.BeginScroll(r, id ^ 0x20, content, t.scroll);
        int icon_size = t.zoom < 2 ? 16 : 24;
        Query q = ParseQuery(t.filter.View());         // to show why each row matched
        EachItem(t, t.scroll.pos, t.scroll.pos + r.H(),
                      [&](int g, float y) { GroupHead(ui, {r.x0, r.y0 + 1 + y, r.x1, r.y0 + 1 + y + kHead}, t, g, id + 1001 + (u64)t.groups[g].first * 2); },
                      [&](int i, int, float y) {
            Entry& e = *At(t, i);
            y += r.y0 + 1;
            Rect row{r.x0, y, r.x1, y + h};
            float x = r.x0 + cols[set][0].width;
            Rect name{r.x0 + 8, y, x - 6, y + h};
            Rect ic = name.CutLeft((float)icon_size);
            name.CutLeft(8);
            if (t.list->dupes) {        // every other set is shaded
                if (e.group & 1) ui.Fill(row, Fade(th.hover, 0.5f));
                if (i && At(t, i - 1)->group != e.group) ui.Fill({row.x0, row.y0, row.x1, row.y0 + 1}, th.border);
            }
            bool renaming = t.renaming == i;
            if (renaming) {
                ItemBack(ui, row, t, i, e, false, focused, 0);
                RenameField(ui, Rect{name.x0 - 6, y + 1, name.x1, y + h - 1}, t);
            } else {
                Signal s = ui.Interact(id + 1000 + (u64)i * 2, row);
                ItemInput(ui, t, i, s, row);
                ItemBack(ui, row, t, i, e, s.hot, focused, 0);
            }
            Str mark;
            Color mark_color;
            if (GitMark((GitState)e.git, th, mark, mark_color)) ui.Text(name.CutRight(16), mark, {Font::Semibold, 11.5f}, mark_color, Align::Center);
            if (e.cloud && !e.dir) ui.Icon(name.CutRight(18), icon::Cloud, 11.5f, i == t.cursor && focused ? th.text : th.muted);
            float dim = e.hidden || e.ignored ? 0.5f : 1.0f;
            FileIcon(ui, ic, *t.list, e, icon_size, dim);
            Color fg = e.marked ? Mix(th.accent, th.text, 0.45f) : th.text;
            if (!renaming) {
                Str n = t.list->Name(e), folder{};
                size_t cut = t.list->flat ? n.rfind(L'\\') : Str::npos;
                if (cut != Str::npos) { folder = n.substr(0, cut); n = n.substr(cut + 1); }
                ui.TextMarked(name, n, {}, Fade(fg, dim), q.n ? MatchMarks(q, n) : 0, th.accent);
                if (folder.size()) {
                    name.CutLeft(ui.TextWidth(n) + 12);
                    if (name.W() > 40) ui.Text(name, folder, {Font::Text, 11.5f}, i == t.cursor && focused ? th.muted : th.faint);
                }
            }
            wchar_t buf[32];
            TextStyle cell_font{Font::Text, 12};
            Color sub = Fade(i == t.cursor && focused ? th.text : th.muted, dim);
            for (int c = 1; c < count; c++) {
                Rect cell = Rect{x, y, x + cols[set][c].width, y + h}.Inset(8, 0);
                x += cols[set][c].width;
                int k = kinds[set][c];
                if (k == SortDate) ui.Text(cell, FormatTime(e.time, buf), cell_font, sub);
                if (k == SortType) ui.Text(cell, TypeName(*t.list, e, buf), cell_font, sub);
                if (k == SortSize) ui.Text(cell, SizeText(e, buf), cell_font, sub, Align::Right);
            }
        });
        ui.EndScroll(r, id ^ 0x20, content, t.scroll);
    } else {
        if (!t.list || late || t.list->error || !t.view.n) goto message;
        float tile = kTiles[t.zoom - 3], th_h = TileH(t);
        t.cols = Max(1, (int)((r.W() - 16) / (tile + 20)));
        float tw = (r.W() - 16) / t.cols;
        double content = ContentH(t) + 12;
        ui.BeginScroll(r, id ^ 0x20, content, t.scroll);
        EachItem(t, t.scroll.pos - 6, t.scroll.pos + r.H(),
                      [&](int g, float y) { GroupHead(ui, {r.x0, r.y0 + y, r.x1, r.y0 + y + kHead}, t, g, id + 1001 + (u64)t.groups[g].first * 2); },
                      [&](int i, int col, float y) {
            Entry& e = *At(t, i);
            float x = r.x0 + 6 + col * tw;
            y += r.y0;
            Rect cell = Rect{x, y, x + tw, y + th_h}.Inset(3);
            Rect in = cell.Inset(6, 5);
            Rect words = in.CutBottom(46), name = words.CutTop(17);
            in.CutBottom(3);
            bool renaming = t.renaming == i;
            if (renaming) {
                ItemBack(ui, cell, t, i, e, false, focused, 4);
                RenameField(ui, Rect{cell.x0, name.y0 - 2, cell.x1, name.y1 + 3}, t);
            } else {
                Signal s = ui.Interact(id + 1000 + (u64)i * 2, cell);
                ItemInput(ui, t, i, s, cell);
                ItemBack(ui, cell, t, i, e, s.hot, focused, 4);
                Str n = t.list->Name(e);
                if (t.list->flat) { size_t k = n.rfind(L'\\'); if (k != Str::npos) n = n.substr(k + 1); }
                Str a, b;
                Color fg = e.marked ? Mix(th.accent, th.text, 0.45f) : th.text;
                TwoLines(ui, n, name.W() - 1, {Font::Text, 12}, a, b);
                ui.Text(name, a, {Font::Text, 12}, fg, Align::Center);
                if (b.size()) ui.Text(words.CutTop(15), b, {Font::Text, 12}, fg, Align::Center);
            }
            float dim = e.hidden || e.ignored ? 0.5f : 1.0f;
            Str mark;
            Color mark_color;
            if (GitMark((GitState)e.git, th, mark, mark_color)) ui.Text({cell.x1 - 20, cell.y0 + 4, cell.x1 - 4, cell.y0 + 20}, mark, {Font::Semibold, 12}, mark_color, Align::Center);
            if (e.cloud && !e.dir) ui.Icon({cell.x0 + 4, cell.y0 + 4, cell.x0 + 20, cell.y0 + 20}, icon::Cloud, 13, th.muted);
            Rect pic = in.Center(Min(in.W(), tile), Min(in.H(), tile));
            if (!HasThumb(*t.list, e) || !Thumb(ui, pic, *t.list, e, (int)tile, dim)) FileIcon(ui, pic, *t.list, e, tile < 90 ? 48 : 64, dim);
            wchar_t buf[32];
            ui.Text(words.CutTop(14), e.dir && !e.sized ? Str{L"Folder"} : SizeText(e, buf), {Font::Text, 11}, th.faint, Align::Center);
        });

        // Dragging from empty space draws a selection box.
        Signal bg = ui.Interact(id ^ 0x80, r);
        if (bg.right_clicked) WindowsMenu(ui, true, ui.mouse);
        Vec2 at{ui.mouse.x - r.x0, ui.mouse.y - r.y0 + (float)t.scroll.pos};
        if (bg.pressed) {
            t.lasso = at;
            if (!(ui.ModsDown() & ModCtrl)) ClearMarks(t);
            for (Entry& e : t.list->items) e.was = e.marked;       // Ctrl adds to these
        }
        if (bg.held && !Stale(t) && fabsf(at.x - t.lasso.x) + fabsf(at.y - t.lasso.y) > 5) {
            Rect box{Min(at.x, t.lasso.x), Min(at.y, t.lasso.y), Max(at.x, t.lasso.x), Max(at.y, t.lasso.y)};
            EachItem(t, 0, content, [](int, float) {}, [&](int i, int col, float y) {
                float x = 6 + col * tw;
                y += 6;
                Entry& e = *At(t, i);
                bool in = e.was || (x + 3 < box.x1 && x + tw - 3 > box.x0 && y + 3 < box.y1 && y + th_h - 3 > box.y0);
                if (e.marked != in) { e.marked = in; ui.Redraw(); }      // the items have been drawn already
            });
            CountMarks(t);
            ui.Box(box.Offset(r.x0, r.y0 - (float)t.scroll.pos), Fade(th.accent, 0.16f), th.accent, 2);
            if (ui.mouse.y > r.y1 - 20) { t.scroll.target += 14; ui.Redraw(); }
            if (ui.mouse.y < r.y0 + 20) { t.scroll.target -= 14; ui.Redraw(); }
        }
        ui.EndScroll(r, id ^ 0x20, content, t.scroll);
    }
    return;

message:
    if (!t.list || late) {
        if (ui.time - t.load_started > 0.15) ui.Empty(r, icon::Folder, L"Loading\u2026", t.path);
        else ui.WakeIn(0.16);
    } else if (ArcError arc = (ArcError)t.list->arc; arc != ArcError::None) {
        bool word = arc == ArcError::Password || arc == ArcError::Wrong;
        ui.Empty(r, word || arc == ArcError::NoCrypt ? icon::Lock : icon::Zip, word ? L"This archive has a password" : ArcText(arc),
                   word ? L"Press Enter to type it." : arc == ArcError::NotOne || arc == ArcError::Odd || arc == ArcError::NoCrypt ? Say(L"Go up, and Shift+Enter opens it with its own app.") : L"What is in it can't be listed.");
    } else if (t.list->error) {
        if (NetMessage(ui, r, t)) return;
        if (t.list->error == (DWORD)FVE_E_LOCKED_VOLUME) {
            wchar_t b[64];
            ui.Empty(r, icon::Lock, Fmt(b, L"Drive %c: is locked with BitLocker", t.path[0]), Say(L"Unlock it in File Explorer, then press F5 here."));
            return;
        }
        if (t.path[1] == ':' && !(DriveMask() >> ((FoldCase(t.path[0]) - 'a') & 31) & 1)) {
            wchar_t b[64];
            ui.Empty(r, icon::Drive, Fmt(b, L"Drive %c: is not connected", t.path[0]), L"This folder comes back when the drive does.");
            return;
        }
        bool denied = t.list->error == ERROR_ACCESS_DENIED;
        ui.Empty(r, denied ? icon::Lock : icon::Folder, denied ? L"You don't have access to this folder" : L"This folder can't be opened",
                   denied ? L"Run as an administrator, or pick another folder." : L"It may have been moved, renamed or deleted.");
    } else if (t.list->bin && !t.filter.len) ui.Empty(r, icon::Delete, L"The Recycle Bin is empty", L"What you delete can be restored from here.");
    else if (t.list->bin) ui.Empty(r, icon::Search, L"No matches", L"Press Esc to show everything in the Recycle Bin.");
    else if (t.net && t.filter.len) ui.Empty(r, icon::Search, L"No matches", L"Press Esc to show everything.");
    else if (t.net && t.list->more) ui.Empty(r, icon::Network, L"Looking for computers\u2026", Say(L"Ctrl+L and a name goes straight to one."));
    else if (t.net && !t.path[2]) ui.Empty(r, icon::Network, L"No computers show themselves here", Say(L"Most can still be opened: Ctrl+L, and the name after \\\\."));
    else if (t.net) ui.Empty(r, icon::Folder, L"Nothing is shared here for everyone to see", Say(L"Hidden shares can be opened by name: Ctrl+L and the path."));
    else if (t.dupes && (t.job || t.unsorted)) ui.Empty(r, icon::Copy, L"Looking for duplicates\u2026", t.path);
    else if (t.dupes && !t.filter.len) ui.Empty(r, icon::Check, L"No duplicates", t.list->skipped ? Say(L"Files ignored by git were left out. Ctrl+I includes them.") : L"No two files here or below have the same content.");
    else if (t.job || t.unsorted) ui.Empty(r, icon::Search, L"Searching\u2026", t.path);
    else if (t.arc && t.filter.len && t.search) ui.Empty(r, icon::Search, L"No matches in this archive", L"Press Esc to leave the search.");
    else if (t.arc && !t.filter.len) ui.Empty(r, icon::Zip, L"There is nothing in here", {});
    else if (t.filter.len && t.search) ui.Empty(r, icon::Search, L"No matches",
        t.list->skipped ? g_hidden ? Say(L"Files ignored by git were skipped. Ctrl+I includes them.") : Say(L"Hidden and git-ignored files were skipped. Ctrl+H and Ctrl+I include them.") :
        g_hidden ? L"Press Esc to leave the search." : Say(L"Hidden folders were skipped. Ctrl+H includes them."));
    else if (WantsGit(ParseQuery(t.filter.View()))) ui.Empty(r, icon::Check, GitOf(t.path) ? L"Git sees no changes here" : L"Not in a git repository", L"Press Esc to show everything.");
    else if (t.filter.len) ui.Empty(r, icon::Search, L"No matches in this folder", Say(L"Press Ctrl+F to search subfolders too."));
    else if (t.list->ignored) ui.Empty(r, icon::Folder, L"Git ignores everything in this folder", Say(L"Press Ctrl+I to show it."));
    else ui.Empty(r, icon::Folder, L"This folder is empty", Say(L"Press Ctrl+Shift+N to create a folder in it."));
}

// Why a folder on a server can't be shown, and what to do about it. False if that is no matter of the network.
static bool NetMessage(Ui& ui, Rect r, Tab& t) {
    wchar_t s[80], a[200], b[200];
    if (!ServerOf(t.path, s)) return false;
    if (g_sign.busy && SameServer(g_sign.path, t.path)) { ui.Empty(r, icon::Lock, Fmt(a, L"Signing in to %s\u2026", s), {}); return true; }
    const Place* p = DriveOf(t.path);
    switch (WhyNet(t.list->error)) {
    case NetWhy::SignIn:
        if (t.net) ui.Empty(r, icon::Lock, Fmt(a, L"%s doesn't let you in", s), L"Press Enter to sign in with another name.");
        else ui.Empty(r, icon::Lock, p && !t.path[3] ? L"You don't have access to this drive" : AtTop(t.path) ? L"You don't have access to this share" : L"You don't have access to this folder", Fmt(b, L"Press Enter to sign in to %s with another name.", s));
        return true;
    case NetWhy::Conflict: ui.Empty(r, icon::Lock, Fmt(a, L"Windows uses another name on %s", s), Say(L"Close what is open from there, then press F5.")); return true;
    case NetWhy::NoShare: ui.Empty(r, icon::Folder, Fmt(a, L"%s has no such share", s), p ? Str{p->share} : Str{L"Backspace shows those that it has."}); return true;
    case NetWhy::NoNetwork: ui.Empty(r, icon::Network, L"This PC has no network connection", Say(L"Press F5 to try again.")); return true;
    case NetWhy::NoAnswer: ui.Empty(r, icon::Network, Fmt(a, L"%s doesn't answer", s), Say(p ? L"It may be off, or on another network. Press F5 to try again." : L"Is the name right, and is it on? Press F5 to try again.")); return true;
    default: break;
    }
    if (!t.net) return false;
    Str why = Reason((long)t.list->error, b);
    ui.Empty(r, icon::Network, Fmt(a, L"%s can't be opened", s), why);
    return true;
}

static constexpr float kRow = 24;
static void MillionView(Ui& ui, Rect r, Tab& t, bool focused) {
    static Column cols[] = {{L"Record", 0, 160}, {L"Hash", 190, 100}, {L"Load", 170, 90}, {L"Value", 120, 70, Align::Right}};
    const Theme& th = ui.theme;
    Id id = ui.MakeId(L"million");
    if (ui.TableHeader(r.CutTop(24), id, cols, 4, 0, t.asc) == 0) t.asc = !t.asc;
    ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
    r.y0 += 1;
    if (g_bench[0]) t.scroll.target += 1700;
    if (focused && !ui.Typing()) {
        if (ui.Key(VK_HOME)) t.scroll.target = 0;
        if (ui.Key(VK_END)) t.scroll.target = 1e12;
        if (ui.Key(VK_NEXT)) t.scroll.target += r.H() - kRow;
        if (ui.Key(VK_PRIOR)) t.scroll.target -= r.H() - kRow;
        if (ui.Key(VK_DOWN)) t.scroll.target += kRow;
        if (ui.Key(VK_UP)) t.scroll.target -= kRow;
    }
    double content = g_million * (double)kRow + 8;
    ui.BeginScroll(r, id ^ 0x20, content, t.scroll);
    u64 first = (u64)(t.scroll.pos / kRow), last = Min(g_million, first + (u64)(r.H() / kRow) + 2);
    for (u64 i = first; i < last; i++) {
        u64 rec = t.asc ? i : g_million - 1 - i;
        float y = r.y0 + 4 + (float)(i * (double)kRow - t.scroll.pos);
        Rect row{r.x0, y, r.x1, y + kRow};
        Signal s = ui.Interact(id + 1000 + i * 2, row);
        if (s.pressed) t.cursor = (int)rec;
        if (t.cursor == (int)rec) ui.Fill(row, th.selection);
        if (s.hot) ui.Fill(row, th.hover);
        u64 h = (rec + 1) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
        wchar_t buf[32], txt[64];
        Str num = FormatCount(rec + 1, buf);
        swprintf_s(txt, L"Record %.*s", (int)num.size(), num.data());
        float x = r.x0 + cols[0].width;
        ui.Text(Rect{r.x0, y, x, y + kRow}.Inset(8, 0), txt, {}, th.text);
        swprintf_s(txt, L"%016llx", h);
        ui.Text(Rect{x, y, x + cols[1].width, y + kRow}.Inset(8, 0), txt, {Font::Mono, 12}, th.muted);
        x += cols[1].width;
        float load = (h >> 40 & 1023) / 1023.0f;
        ui.Progress(Rect{x, y, x + cols[2].width, y + kRow}.Inset(12, 10), load, load > 0.85f ? th.danger : th.accent);
        x += cols[2].width;
        ui.Text(Rect{x, y, x + cols[3].width, y + kRow}.Inset(8, 0), FormatCount(h >> 44, buf), {}, th.muted, Align::Right);
    }
    ui.EndScroll(r, id ^ 0x20, content, t.scroll);
}

static void GalleryView(Ui& ui, Rect r, Tab& t) {
    const Theme& th = ui.theme;
    static bool c1 = true, c2, t1 = true, t2;
    static float vol = 0.62f;
    static int seg = 1, clicks;
    static wchar_t name_text[128];
    static TextBuf name{name_text, ARRAYSIZE(name_text)};

    Id id = ui.MakeId(L"gallery");
    bool two = r.W() > 700;
    double content = two ? 500 : 840;
    ui.BeginScroll(r, id ^ 0x20, content, t.scroll);
    Rect body = r.Inset(28, 0).Offset(0, 24 - (float)t.scroll.pos);
    Rect left = body, right = body;
    if (two) { left.x1 = body.x0 + body.W() * 0.5f - 20; right.x0 = left.x1 + 40; }
    auto heading = [&](Rect& c, Str s) { ui.Text(c.CutTop(24), s, {Font::Semibold, 14}, th.text); c.CutTop(8); };

    heading(left, L"Buttons");
    Rect b = left.CutTop(30);
    if (ui.Button(b.CutLeft(120), L"Primary", ButtonKind::Primary)) clicks++;
    b.CutLeft(8);
    if (ui.Button(b.CutLeft(96), L"Normal")) clicks++;
    b.CutLeft(8);
    if (ui.Button(b.CutLeft(110), L"Ghost", ButtonKind::Ghost, icon::Palette)) clicks++;
    left.CutTop(6);
    wchar_t msg[64];
    swprintf_s(msg, L"Clicked %d %s", clicks, clicks == 1 ? L"time" : L"times");
    ui.Text(left.CutTop(24), msg, {Font::Text, 12}, th.muted);
    left.CutTop(20);

    heading(left, L"Choices");
    ui.Checkbox(left.CutTop(30), L"Show hidden files", c1);
    ui.Checkbox(left.CutTop(30), L"Calculate folder sizes", c2);
    ui.Toggle(left.CutTop(34), L"Smooth scrolling", t1);
    ui.Toggle(left.CutTop(34), L"Compact rows", t2);
    left.CutTop(20);

    heading(left, L"Theme");
    const Str modes[] = {L"System", L"Light", L"Dark", L"Midnight", L"Ember"};
    int mode = (int)ui.GetTheme();
    if (ui.Segmented(left.CutTop(30), ui.MakeId(L"theme"), modes, 5, mode)) ui.SetTheme((ThemeMode)mode);
    left.CutTop(28);

    heading(left, L"Popups");
    b = left.CutTop(30);
    if (ui.Button(b.CutLeft(90), L"Toast")) ui.Toast(L"Something finished", icon::Check);
    b.CutLeft(8);
    if (ui.Button(b.CutLeft(90), L"Palette")) ui.OpenPalette(kCmdPalette, g_pal);
    left.CutTop(28);

    if (!two) right.y0 = left.y0;
    heading(right, L"Text field");
    ui.TextField(right.CutTop(30), ui.MakeId(L"name"), name, L"Type here");
    right.CutTop(6);
    ui.Text(right.CutTop(24), L"Select, copy, paste, undo and IME input all work.", {Font::Text, 12}, th.muted);
    right.CutTop(20);

    heading(right, L"Slider and progress");
    ui.Slider(right.CutTop(28), ui.MakeId(L"volume"), vol, 0, 1);
    right.CutTop(12);
    ui.Progress(right.CutTop(6), vol, th.accent);
    right.CutTop(32);

    heading(right, L"Segmented control");
    const Str views[] = {L"Details", L"List", L"Grid", L"Gallery"};
    ui.Segmented(right.CutTop(30), ui.MakeId(L"views"), views, 4, seg);
    right.CutTop(32);

    heading(right, L"Languages");
    ui.Text(right.CutTop(24), L"\u65E5\u672C\u8A9E  \uD55C\uAD6D\uC5B4  \u4E2D\u6587  \u0395\u03BB\u03BB\u03B7\u03BD\u03B9\u03BA\u03AC  \u0420\u0443\u0441\u0441\u043A\u0438\u0439", {Font::Text, 14}, th.text);
    ui.EndScroll(r, id ^ 0x20, content, t.scroll);
}


// ------------------------------------------------------------------ keyboard
static void ListKeys(Ui& ui, Tab& t) {
    if (t.renaming >= 0 || t.editing_path) return;
    bool filtering = ui.IsFocused(FilterId(t));
    if (ui.Typing() && !filtering) return;
    bool grid = t.zoom >= 3;
    int page = grid ? 3 : Max(1, (int)(g_focus->rect.H() / RowH(t)) - 6);
    for (u32 m : {0u, (u32)ModShift}) {
        int by = 0;
        if (ui.Key(VK_DOWN, m)) by = 1;
        if (ui.Key(VK_UP, m)) by = -1;
        if (ui.Key(VK_NEXT, m)) by = page;
        if (ui.Key(VK_PRIOR, m)) by = -page;
        if (grid && by && t.cursor >= 0) by = StepRows(t, t.cursor, by) - t.cursor;
        if (!filtering) {
            if (grid && ui.Key(VK_RIGHT, m)) by = 1;
            if (grid && ui.Key(VK_LEFT, m)) by = -1;
            if (ui.Key(VK_HOME, m)) by = -t.view.n;
            if (ui.Key(VK_END, m)) by = t.view.n;
        }
        if (by) {
            // From the filter into the list, where keys act on files. Typing on goes back to the filter.
            if (filtering) { ui.Focus(0); filtering = false; }
            MoveCursor(ui, t, t.cursor < 0 ? 0 : t.cursor + by, m);
        }
    }
    if (ui.Key(VK_RETURN)) {
        if (filtering) ui.Focus(0);
        OpenMarked(ui, t);
        return;
    }
    if (ui.Key(VK_ESCAPE)) {
        if (t.dupes && !filtering && !t.filter.len && !t.marked && !t.unseen) { LeaveDupes(ui, t); return; }
        if (filtering || t.filter.len || t.search) {
            t.filter.Set({});
            t.search = false;
            if (t.job || (t.list && t.list->search)) SyncSearch(ui, t);
            else { Rebuild(t); Reveal(ui, t); }
            if (filtering) ui.Focus(0);
        }
        else ClearMarks(t);
        ui.Redraw();
    }
    if (filtering) return;
    if (ui.Key(VK_BACK)) { Exec(ui, cUp); return; }
    if (!grid) {
        Entry* e = At(t, t.cursor);
        if (ui.Key(VK_LEFT)) { Exec(ui, cUp); return; }
        if (ui.Key(VK_RIGHT) && e && Enterable(*t.list, *e) && !t.list->bin) { Open(ui, t, t.cursor); return; }
    }
    if (ui.Key(VK_SPACE)) { Exec(ui, cMark); return; }
    // Typing anywhere starts filtering; the field picks the characters up when it is drawn this frame.
    Str s = ui.Typed();
    if (s.size() && s[0] > ' ') { ui.Focus(FilterId(t), t.filter.len, -1); }
}

// Commands for the folder are fine from the sidebar; those for the files in it are not, since the cursor is elsewhere.
static bool FromSidebar(const CmdInfo& c) {
    if (!(c.when & (FilesOnly | BinOnly))) return true;
    for (Cmd k : {cPath, cBack, cForward, cRefresh, cBookmark, cFilter, cSearch}) if (c.id == k) return true;
    return false;
}
// While a text field has the keys, those that it needs itself are its own. numpad: this key also types a character.
static bool TookKey(Ui& ui, const Keys& keys, bool typing, bool& numpad) {
    for (Hotkey k : keys) {
        bool ctrl = k.mods & ModCtrl, alt = k.mods & ModAlt, shift = k.mods & ModShift, sign = !ctrl && !alt && (k.vk == VK_ADD || k.vk == VK_SUBTRACT || k.vk == VK_MULTIPLY || k.vk == VK_DIVIDE), field = sign || (!alt && k.vk == VK_DELETE);
        if (ctrl && !alt) {
            for (int vk : {VK_LEFT, VK_RIGHT, VK_HOME, VK_END, VK_BACK}) field |= k.vk == vk;
            for (int vk : {'A', 'C', 'V', 'X', 'Y', 'Z'}) field |= k.vk == vk && !shift;
        }
        if (!k.vk || (typing && field) || !ui.Key(k.vk, k.mods)) continue;
        numpad |= sign;
        return true;
    }
    return false;
}
static void Shortcuts(Ui& ui) {
    if (ui.MouseButton(3)) Exec(ui, cBack);
    if (ui.MouseButton(4)) Exec(ui, cForward);
    bool side = g_side_keys;        // then keys that act on files must not reach them
    if (side) SideKeys(ui);
    bool typing = ui.Typing();
    bool numpad = false;
    for (const CmdInfo& c : kCmds) {
        if (typing && c.when & NotTyping) continue;
        bool fits = Allowed(c, Cur()) && (!side || FromSidebar(c));
        if (!fits && (side || !NotHere(c, Cur()))) continue;
        Keys k;
        KeysNow(c, k);
        if (!TookKey(ui, k, typing, numpad)) continue;
        if (!fits) { ui.Toast(Cur().net ? L"That only works inside a share. Open one first" : L"That doesn't work inside an archive. Copy the files out first", icon::Info); continue; }
        Exec(ui, c.id);
        if (!g_focus->tabs.n) return;
    }
    for (int i = 0; i < g_own.n; i++) if (TookKey(ui, g_own[i]->keys.k, typing, numpad)) { RunOwn(ui, *g_own[i]); break; }
    if (!typing) for (int i = 0; i < 9; i++) if (ui.Key('1' + i, ModCtrl)) g_focus->active = i == 8 ? g_focus->tabs.n - 1 : Min(i, g_focus->tabs.n - 1);
    if (side) {
        Str s = ui.Typed();         // typing filters, from here too
        if (g_side_keys && Cur().kind == Kind::Files && s.size() && s[0] > ' ') { g_side_keys = false; ui.Focus(FilterId(Cur()), Cur().filter.len, -1); }
        return;
    }
    if (Cur().kind == Kind::Files && !numpad) ListKeys(ui, Cur());
}

// ----------------------------------------------------------- popups and menus
static void Popups(Ui& ui) {
    if (!g_focus->tabs.n) return;
    Tab& t = Cur();

    // Context menu: the same commands as everywhere else, with their keys beside them.
    if (ui.IsOpen(kContext) && InBinTab(t)) {
        bool e = At(t, t.cursor);
        MenuItem items[] = {{icon::Undo, L"Restore", L"Enter", false, !e}, {icon::Delete, L"Delete permanently", KeysOf(cDelete), false, !e}, {icon::Copy, L"Copy original path", KeysOf(cCopyPath), false, !e},
                            {0, {}, {}, true}, {icon::Delete, L"Empty the Recycle Bin", {}, false, !t.list || !t.list->items.n}};
        static const Cmd cmds[] = {cRestore, cDelete, cCopyPath, cNone, cEmptyBin};
        int pick = ui.Menu(kContext, items, ARRAYSIZE(items));
        if (pick >= 0) { Exec(ui, cmds[pick]); return; }
    } else if (ui.IsOpen(kContext) && t.net) {
        bool e = At(t, t.cursor), top = !t.path[2];
        MenuItem items[] = {{icon::Folder, L"Open", L"Enter", false, !e}, {icon::OpenNew, L"Open in new tab", KeysOf(cOpenTab), false, !e}, {icon::OpenNew, L"Open in other pane", KeysOf(cOpenOther), false, !e}, {0, {}, {}, true},
                            {icon::Copy, L"Copy path", KeysOf(cCopyPath)}, {icon::Star, L"Bookmark this page", KeysOf(cBookmark)}, {icon::Refresh, L"Refresh", KeysOf(cRefresh)}, {icon::Lock, L"Sign in to this server\u2026", {}, false, top}};
        static const Cmd cmds[] = {cOpen, cOpenTab, cOpenOther, cNone, cCopyPath, cBookmark, cRefresh, cSignIn};
        int pick = ui.Menu(kContext, items, ARRAYSIZE(items));
        if (pick >= 0) { Exec(ui, cmds[pick]); return; }
    } else if (ui.IsOpen(kContext) && t.arc) {
        Entry* e = At(t, t.cursor);
        const Cmd cmds[] = {cOpen, cOpenTab, cOpenOther, cNone, Across(false), Other() ? cCopyTo : cNone, cCopy, cUnpack, cNone, cCopyPath};
        MenuItem items[ARRAYSIZE(cmds)];
        Cmd used[ARRAYSIZE(cmds)];
        int n = 0;
        for (int i = 0; i < (int)ARRAYSIZE(cmds); i++) {
            const CmdInfo& c = *FindCmd(cmds[i]);
            if (!cmds[i] && i == 5) continue;
            used[n] = cmds[i];
            if (!cmds[i]) { items[n++] = {0, {}, {}, true}; continue; }
            bool off = (!e && cmds[i] != cUnpack && cmds[i] != cCopyPath) || ((cmds[i] == cOpenTab || cmds[i] == cOpenOther) && !(e && Enterable(*t.list, *e, true)));
            items[n++] = {c.icon, cmds[i] == cUnpack ? L"Unpack the whole archive next to it" : c.name, KeysOf(c), false, off};
        }
        int pick = ui.Menu(kContext, items, n);
        if (pick >= 0) { Exec(ui, used[pick]); return; }
    } else if (ui.IsOpen(kContext)) {
        Entry* e = At(t, t.cursor);
        bool dir = e && e->dir, arc = e && !dir && IsArchive(t.list->Name(*e), true);
        static Arr<int> cmds;
        static Arr<MenuItem> items;
        cmds.Clear();
        const Cmd usual[] = {cOpen, cOpenTab, cOpenOther, arc ? cUnpack : cEdit, cPack, cNone, Across(false), Across(true), cCopy, cCut, cPaste, cNone, cRename, cDelete,
                      cNewFolder, cNewFile, cNone, cCopyPath, cExplorer, cTerminal, cProperties, cNone};
        for (Cmd c : usual) cmds.Push(c);
        for (int i = 0; i < g_own.n; i++) if (g_own[i]->menu) cmds.Push(kOwn + i);
        if (cmds[cmds.n - 1]) cmds.Push(cNone);
        cmds.Push(cWinMenu);
        items.n = 0;
        items.Grow(cmds.n);
        for (int i = 0; i < cmds.n; i++) {
            if (cmds[i] >= kOwn) {
                const OwnCmd& o = *g_own[cmds[i] - kOwn];
                items[i] = {icon::Terminal, o.name, o.keys.text, false, !e && HasMark(o.line, true)};
                continue;
            }
            const CmdInfo& c = *FindCmd((Cmd)cmds[i]);
            if (!cmds[i]) { items[i] = {0, {}, {}, true}; continue; }
            bool off = (!e && cmds[i] != cPaste && cmds[i] != cNewFolder && cmds[i] != cNewFile && cmds[i] != cTerminal && cmds[i] != cExplorer && cmds[i] != cProperties && cmds[i] != cCopyPath) ||
                       ((cmds[i] == cOpenTab || cmds[i] == cOpenOther) && !dir && !arc) || (cmds[i] == cEdit && dir);
            items[i] = {c.icon, c.name, KeysOf(c), false, off};
        }
        int pick = ui.Menu(kContext, items.data, items.n);
        if (pick >= 0) { Do(ui, cmds[pick]); return; }
    }

    if (ui.IsOpen(kCmdPalette)) {
        for (int i = 0; i < g_own.n; i++) if (OwnFits(*g_own[i])) Offer(kOwn + i, icon::Terminal, g_own[i]->name, g_own[i]->line, g_own[i]->keys.text);
        for (const CmdInfo& c : kCmds) {
            if (c.id == cPalette || !Allowed(c, t)) continue;
            if (c.id >= cCopyRight && c.id <= cMoveLeft && c.id != Across(false) && c.id != Across(true)) continue;
            Offer(c.id, c.icon, c.name, {}, KeysOf(c));
        }
        if (int who = Choose(ui, kCmdPalette, L"Run a command")) { Do(ui, who); return; }
    }

    Customizing(ui);
    if (ui.IsOpen(kMenuExts)) {
        struct Hit { int score, at; u64 marks; };
        static Arr<Hit> hits;
        static Arr<PaletteItem> items;
        hits.Clear();
        items.Clear();
        for (int i = 0; i < g_exts.n; i++) {
            u64 m;
            int s = FuzzyMatch(g_exts[i].name, g_pal.query.View(), &m);
            if (s >= 0) hits.Push({s, i, m});
        }
        Sort(hits.data, hits.n, [](const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.at < b.at; });
        for (Hit& h : hits) {
            MenuExt& x = g_exts[h.at];
            bool off = Skipped(x.id);
            items.Push({off ? (wchar_t)0 : icon::Check, 0, x.name, off ? Str{L"Left out"} : Str{x.from}, {}, h.marks});
        }
        int pick = ui.Palette(kMenuExts, g_pal, L"Enter shows an entry or leaves it out", items.data, items.n);
        if (pick >= 0) {
            const wchar_t* id = g_exts[hits[pick].at].id;
            bool was = false;
            for (int i = g_skip.n; i--;) if (!Icmp(g_skip[i], id)) { free(g_skip[i]); g_skip.Remove(i); was = true; }
            if (!was) g_skip.Push(_wcsdup(id));
            if (g_settings_on) SaveSettings();
            ui.Redraw();
        }
    }

    if (ui.IsOpen(kGoTo)) {
        struct Hit { int score, order; u64 marks; Str text, path; wchar_t icon; };
        static Arr<Hit> hits;
        static Arr<PaletteItem> items;
        // What was shown last. It stays until the next folder has been read, or the list would blink empty at every step.
        static Arr<PaletteItem> held;
        static Arr<wchar_t> held_text;
        static Scroll held_scroll;
        static int held_sel;
        bool wait = false;
        hits.Clear();
        items.Clear();
        Str q = g_pal.query.View();
        wchar_t typed[kMaxPath];
        bool path = q.size() == 2 && q[1] == ':';
        for (wchar_t c : q) path |= c == '\\' || c == '/' || c == '%' || c == '"';
        if (path) q = TidyPath(q, t.path, typed);
        size_t slash = q.rfind(L'\\');
        bool typed_path = slash != Str::npos;
        auto add = [&](Str text, Str path, wchar_t glyph, int bonus, Str needle) {
            for (Hit& h : hits) if (!h.path.empty() && h.path == path) return;
            u64 m;
            int s = FuzzyMatch(text, needle, &m);
            if (s < 0 && !path.empty() && !needle.empty()) { s = FuzzyMatch(path, needle) / 4; if (FuzzyMatch(path, needle) < 0) return; m = 0; }
            if (s >= 0) hits.Push({s + bonus, hits.n, m, text, path, glyph});
        };
        if (typed_path) {       // complete a path one folder at a time
            wchar_t dir[kMaxPath];
            size_t n = Min(slash == 2 || (slash == 1 && q[0] == '\\') ? slash + 1 : slash, (size_t)kMaxPath - 1);        // C:\ and \\ keep it
            memcpy(dir, q.data(), n * sizeof(wchar_t));
            dir[n] = 0;
            if (n && wcscmp(dir, g_go_dir)) { wcscpy_s(g_go_dir, dir); g_go_gen = (g_go_gen + 1) & 0x7FFFFFFF; g_go_since = ui.time; if (!wcscmp(dir, kNet)) KnowServers(); LoadListing(0, g_go_gen, dir); }
            Str rest = q.substr(slash + 1);
            wait = held.n && !(g_go_list && !wcscmp(g_go_list->path, dir)) && ui.time - g_go_since < 0.3;
            if (g_go_list && !wcscmp(g_go_list->path, dir))
                for (int i : g_go_view) {
                    Entry& e = g_go_list->items[i];
                    if (e.dir) add(g_go_list->Name(e), {}, g_go_list->net == NetList::Computers ? icon::Pc : icon::Folder, 0, rest);
                }
        } else {
            for (wchar_t* b : g_bookmarks) add(LeafOf(b), b, icon::StarFill, 12, q);
            for (Place& p : g_places) add(p.name, p.path, p.icon, 8, q);
            for (wchar_t* r : g_recent) add(LeafOf(r), r, icon::History, 4, q);
            if (t.list && t.kind == Kind::Files && !q.empty() && !t.flat) for (int i : t.view) if (t.list->items[i].dir) add(t.list->Name(t.list->items[i]), {}, icon::Folder, 0, q);
        }
        Sort(hits.data, hits.n, [](const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.order < b.order; });
        for (int i = 0; i < Min(hits.n, 200); i++)
            items.Push({hits[i].icon, 0, hits[i].text, hits[i].path.empty() ? (typed_path ? Str{} : Str{L"in this folder"}) : hits[i].path, {}, hits[i].marks});
        if (wait) {
            g_pal.sel = held_sel;
            g_pal.scroll = held_scroll;
            ui.WakeIn(0.3);
        } else {        // a copy, since the names belong to listings that may go at any time
            held.Clear();
            held_text.Clear();
            for (PaletteItem& i : items) {
                held.Push(i);
                for (Str s : {i.text, i.detail}) if (!s.empty()) memcpy(held_text.Grow((int)s.size()), s.data(), s.size() * sizeof(wchar_t));
            }
            const wchar_t* at = held_text.data;
            for (PaletteItem& i : held) for (Str* s : {&i.text, &i.detail}) { *s = {at, s->size()}; at += s->size(); }
        }
        Arr<PaletteItem>& shown = wait ? held : items;
        int pick = ui.Palette(kGoTo, g_pal, L"Go to a folder, or type a path", shown.data, shown.n);
        held_sel = g_pal.sel;
        held_scroll = g_pal.scroll;
        wchar_t p[kMaxPath] = {};
        auto resolve = [&](const Hit& h) {
            if (!h.path.empty()) Fmt(p, L"%.*s", (int)h.path.size(), h.path.data());
            else JoinPath(typed_path ? g_go_dir : t.path, h.text, p);
        };
        if (wait) {     // Enter means what is typed; the rows are those of the folder before
            g_pal.sel = 0;
            g_pal.scroll = {};
            if (pick >= 0) {
                if (!TypedPath(q, t.path, p)) return;
                if (t.kind == Kind::Files) Navigate(ui, t, p); else NewTab(ui, g_focus, Kind::Files, p);
                return;
            }
        } else if (g_pal.complete && g_pal.sel < items.n) {
            resolve(hits[g_pal.sel]);
            size_t n = wcslen(p);
            if (n && p[n - 1] != '\\') wcscat_s(p, L"\\");
            ui.OpenPalette(kGoTo, g_pal, p);
        } else if (pick >= 0 || (typed_path && !g_pal.changed && ui.Key(VK_RETURN))) {
            // With nothing typed after the last slash, Enter means the folder itself. What isn't in the list may be a file.
            if (pick >= 0 && !(typed_path && slash + 1 == q.size() && g_pal.sel == 0)) resolve(hits[pick]);
            else if (!TypedPath(q, t.path, p)) return;
            if (t.kind == Kind::Files) Navigate(ui, t, p); else NewTab(ui, g_focus, Kind::Files, p);
            return;
        }
    }

    if (ui.IsOpen(kApps)) {
        struct Hit { int score, at; u64 marks; };
        static Arr<Hit> hits;
        static Arr<PaletteItem> items;
        hits.Clear();
        items.Clear();
        for (int i = 0; i < g_apps.n; i++) {
            u64 m;
            int s = FuzzyMatch(g_apps[i].name, g_pal.query.View(), &m);
            if (s >= 0) hits.Push({s, i, m});
        }
        Sort(hits.data, hits.n, [](const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.at < b.at; });
        for (Hit& h : hits) items.Push({icon::App, 0, g_apps[h.at].name, {}, {}, h.marks});
        int pick = ui.Palette(kApps, g_pal, L"Open with", items.data, items.n);
        if (pick >= 0 && !OpenWith(hits[pick].at, g_app_for)) ui.Toast(L"That app could not open it", icon::Info);
    }

    bool del = g_op == Op::Delete || g_op == Op::Erase;
    int r = ui.Dialog(kConfirm, g_op_title, g_op_detail, del ? L"Delete" : g_op == Op::Copy ? L"Copy" : L"Move", del ? nullptr : &g_edit, del);
    if (r == 1) {
        wchar_t to[kMaxPath] = L"";
        if (del || TypedPath(g_edit.View(), t.path, to)) { GiveOp(ui, g_op, del ? nullptr : to); ClearMarks(t); }
    }

    // Names that were taken. Everything else has been copied or moved by now.
    if (g_clashes.n && !g_clash.job && !ui.AnyOpen() && !ui.Typing() && !ui.Drop().over) {
        const DoneMsg& d = *g_clashes[0];
        g_clash = {d.job, d.op, d.turn, d.clashes ? d.clashes : d.stuck, d.clashes ? Snag::None : d.snag, d.erase, d.why};
        wcscpy_s(g_clash.what, d.what);
        wcscpy_s(g_clash.who, d.who);
        FreeMsg(g_clashes[0]);
        g_clashes.Remove(0);
        ui.OpenDialog(kClash, nullptr, -1, true);
    }
    if (g_clash.job && g_clash.snag != Snag::None) {
        auto& g = g_clash;
        wchar_t title[260], detail[260], why[200];
        bool one = g.n == 1, bad = g.snag == Snag::NoBin, admin = g.snag == Snag::Rights && !IsAdmin();
        const wchar_t* done = g.erase ? L"deleted" : g.op == Op::Rename || g.op == Op::RenameAll ? L"renamed" : g.op == Op::Move || g.turn != Turn::First ? L"moved" : g.op == Op::Restore ? L"restored" : L"copied";
        if (g.snag == Snag::Busy) {
            if (one) Fmt(title, g.who[0] ? L"\u201C%.60s\u201D is open in %s" : L"\u201C%.60s\u201D is open in another program", g.what, g.who);
            else Fmt(title, L"%d items are open in other programs", g.n);
            if (one) wcscpy_s(detail, L"Close it there, then try again.");
            else Fmt(detail, L"One is \u201C%.40s\u201D, in %.30s. Close them, then try again.", g.what, g.who[0] ? g.who : L"a program");
        } else if (g.snag == Snag::Rights) {
            if (one) Fmt(title, L"\u201C%.60s\u201D can only be %s by an administrator", g.what, done);
            else Fmt(title, L"%d items can only be %s by an administrator", g.n, done);
            wcscpy_s(detail, admin ? L"Windows asks for your permission next." : L"Windows doesn't allow it, although Dirk runs as an administrator.");
        } else if (bad) {
            if (one) Fmt(title, L"Delete \u201C%.60s\u201D for good?", g.what); else Fmt(title, L"Delete %d items for good?", g.n);
            wcscpy_s(detail, one ? L"The Recycle Bin can't take it, so this can't be undone." : L"The Recycle Bin can't take them, so this can't be undone.");
        } else {
            if (one) Fmt(title, L"\u201C%.60s\u201D could not be %s", g.what, done); else Fmt(title, L"%d items could not be %s", g.n, done);
            Str text = Reason(g.why, why);
            Fmt(detail, L"%.*s.", (int)text.size(), text.data());
        }
        int a = ui.IsOpen(kClash) ? ui.Dialog(kClash, title, detail, bad ? L"Delete for good" : admin ? L"Continue" : L"Try again", nullptr, bad, nullptr, 0, bad ? L"Keep" : L"Skip") : 0;
        if (a >= 0) {
            AnswerSnag(g.job, a != 1 ? Fix::Skip : bad ? Fix::Forever : admin ? Fix::Admin : Fix::Again);
            g_clash = {};
        }
    }
    else if (g_clash.job) {
        wchar_t title[80];
        static const Str more[] = {L"Newer only", L"Replace"};
        Fmt(title, g_clash.n == 1 ? L"%d item is already there" : L"%d items are already there", g_clash.n);
        int a = ui.IsOpen(kClash) ? ui.Dialog(kClash, title, L"The rest is done. Replaced files go to the Recycle Bin.", L"Keep both", nullptr, false, more, 2, L"Skip") : 0;
        if (a >= 0) {
            AnswerClash(g_clash.job, a == 1 ? Clash::KeepBoth : a == 2 ? Clash::Newer : a == 3 ? Clash::Replace : Clash::Skip);
            g_clash = {};
        }
    }

    if (g_word.wanted && !g_word.open && !ui.AnyOpen() && !ui.Typing()) {
        g_word_buf.secret = true;
        g_word_buf.Set({});
        ui.OpenDialog(kPassword, &g_word_buf);
        g_word.open = true;
    }
    if (g_word.wanted && g_word.open) {
        wchar_t title[200];
        const wchar_t* leaf = wcsrchr(g_word.archive, L'\\');
        Fmt(title, L"Password for \u201C%.90s\u201D", leaf ? leaf + 1 : g_word.archive);
        int a = ui.IsOpen(kPassword) ? ui.Dialog(kPassword, title, g_word.wrong ? L"That one doesn't fit, or the file is damaged. Try again:" : L"It is remembered until Dirk is closed.", L"OK", &g_word_buf) : 0;
        if (a >= 0) {
            auto w = g_word;
            g_word = {};
            bool typed = a == 1 && g_word_buf.len;
            if (typed) { SetPassword(w.archive, g_word_buf.data); g_unlocked++; }
            SecureZeroMemory(g_word_text, sizeof g_word_text);
            g_word_buf.Set({});
            if (w.job && !typed) DropJob(w.job);
            else if (w.job) RetryOp(w.job);
            if (typed && w.then == After::Open) FetchPacked(w.path);
            if (typed) for (Pane* p : g_panes) for (Tab* x : p->tabs) if (x->list && x->list->arc && x->arc && Inside(w.archive, x->path)) Load(ui, *x);
            if (typed && w.then == After::Nothing) ui.Toast(L"Now it can be dragged or pasted", icon::Check);
        }
    }

    if (g_sign.wanted && !SameServer(g_sign.path, t.path)) g_sign = {};       // no longer there
    if (g_sign.wanted && !g_word.wanted && !ui.AnyOpen() && !ui.Typing()) {
        g_word_buf.Set({});
        ui.OpenSignIn(kSignIn, g_user, g_word_buf, true);
        g_sign.wanted = false;
        g_sign.open = true;
    }
    if (g_sign.open) {
        wchar_t s[80] = L"", title[120], detail[200];
        ServerOf(g_sign.path, s);
        int a = ui.IsOpen(kSignIn) ? ui.SignIn(kSignIn, Fmt(title, L"Sign in to %s", s), SignText(s, detail), g_user, g_word_buf, g_sign_keep) : 0;
        if (a >= 0) {
            g_sign.open = false;
            Str name = Trim(g_user.View());
            if (a == 1 && name.empty()) AskSign(ui, g_sign.path, g_sign.why, g_sign.tried);
            else if (a == 1) {
                g_user.Set(name);
                // What we watch there ourselves would keep the present name in use.
                for (Pane* p : g_panes) for (Tab* x : p->tabs) if (x->kind == Kind::Files && SameServer(g_sign.path, x->path)) Unwatch(*x);
                g_sign.busy = true;
                SignIn(g_sign.path, g_user.data, g_word_buf.data, g_sign_keep);
            }
            SecureZeroMemory(g_word_text, sizeof g_word_text);
            g_word_buf.Set({});
        }
    }

    // Whoever types another extension means that one: "notes.md" shouldn't become notes.md.txt.
    auto typed_ext = [] {
        int n = g_edit.len - 4;
        if (!g_txt || n < 0 || wcscmp(g_edit.data + n, L".txt") || wcschr(g_edit.data, L'.') == g_edit.data + n) return;
        g_edit.data[g_edit.len = n] = 0;
        g_txt = false;
    };
    for (bool file : {false, true}) {
        Id id = file ? kNewFile : kNewFolder;
        if (!ui.IsOpen(id)) continue;
        if (file) typed_ext();
        Str name = Trim(g_edit.View()), was = file ? L"New file" : L"New folder";
        if (ui.Dialog(id, was, t.path, L"Create", &g_edit, false, nullptr, 0, {}, NameProblem(name, &t)) != 1) break;
        if (file) typed_ext();
        name = Trim(g_edit.View());
        if (!ValidName(name)) break;
        wchar_t p[kMaxPath], *deep;
        JoinPath(t.path, name, p);
        deep = Long(p);
        HANDLE h = file ? CreateFileW(deep, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
        bool ok = file ? h != INVALID_HANDLE_VALUE : CreateDirectoryW(deep, nullptr);
        DWORD err = GetLastError();
        free(deep);
        if (ok) {
            if (file) CloseHandle(h);
            UndoSet* u = NewUndo(Op::NewFolder, 1);
            AddStep(u, file ? UndoStep::Recycle : UndoStep::RemoveFolder, p, nullptr);      // by then there may be something in a file
            PushUndo(g_undo, u);
            ClearUndo(g_redo);
            wcsncpy_s(t.reselect, wcsrchr(p, L'\\') + 1, _TRUNCATE);
            Load(ui, t);
            break;
        }
        ui.Toast(err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS ? L"Something with that name already exists" : file ? L"Windows wouldn't create a file here" : L"Windows wouldn't create a folder here", icon::Info);
        ui.OpenDialog(id, &g_edit);         // with what was typed
        break;
    }
    static const Str locked[] = {L"With a password\u2026"};
    wchar_t leaf[kMaxPath + 8] = L"";
    if (ui.IsOpen(kPack)) if (Str name = Trim(g_edit.View()); !name.empty())
        Fmt(leaf, name.size() > 4 && !Nicmp(name.data() + name.size() - 4, L".zip", 4) ? L"%.*s" : L"%.*s.zip", (int)name.size(), name.data());
    if (int a = ui.Dialog(kPack, g_op_title, L"Into this zip file, in the folder shown:", L"Pack", &g_edit, false, locked, 1, {}, NameProblem(leaf, &t)); a > 0) {
        JoinPath(t.path, leaf, g_zip);
        if (!ValidName(leaf)) {}
        else if (FileAttr(g_zip) != INVALID_FILE_ATTRIBUTES) { ui.Toast(L"Something with that name already exists", icon::Info); ui.OpenDialog(kPack, &g_edit); }
        else if (a == 1) Pack(ui, t, nullptr);
        else {
            g_word_buf.secret = false;      // there is no second chance to find a slip
            g_word_buf.Set({});
            ui.OpenDialog(kPackWord, &g_word_buf);
        }
    }
    if (int a = ui.Dialog(kPackWord, L"Password for the new zip file", L"Write it down: without it, nobody can open the files. Their names stay visible.", L"Pack", &g_word_buf); a >= 0) {
        if (a == 1 && g_word_buf.len) Pack(ui, t, g_word_buf.data);
        else if (a == 1) ui.Toast(L"No password was typed, so nothing was packed", icon::Info);
        SecureZeroMemory(g_word_text, sizeof g_word_text);
        g_word_buf.Set({});
    }
    if (ui.Dialog(kSelectMask, L"Mark by pattern", L"Use * and ? as wildcards. Adds to the current marks.", L"Mark", &g_edit) == 1 && t.list && !Stale(t)) {
        int hits = 0;
        for (int i : t.view) {
            Entry& e = t.list->items[i];
            Str n = t.list->Name(e);
            if (!e.dir && Wild(g_edit.View(), n)) { e.marked = true; hits++; }
        }
        CountMarks(t);
        wchar_t b[120];
        if (!hits) ui.Toast(Fmt(b, L"No file here fits \u201C%.60s\u201D", g_edit.data), icon::Info);
    }

    if (ui.IsOpen(kDropMenu)) {
        MenuItem items[] = {{icon::Forward, L"Move here", {}}, {icon::Copy, L"Copy here", {}}, {0, {}, {}, true}, {icon::Close, L"Cancel", L"Esc"}};
        int pick = ui.Menu(kDropMenu, items, 4);
        if (pick == 0 || pick == 1) GiveOp(ui, pick ? Op::Copy : Op::Move, g_drag.target);
    }
}

// --------------------------------------------------------------------- panes
static void Footer(Ui& ui, Rect r, Tab& t) {
    const Theme& th = ui.theme;
    ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
    r.y0 += 1;
    TextStyle ts{Font::Text, 11.5f};
    if (t.kind != Kind::Files) { ui.Text(r.Inset(10, 0), t.kind == Kind::Million ? L"Only the visible rows are laid out and drawn" : L"", ts, th.faint); return; }
    bool filtering = ui.IsFocused(FilterId(t)), active = filtering || t.filter.len || t.search;
    float width = Clamp(r.W() * 0.4f, 110.0f, t.search ? 320.0f : 220.0f);
    if (ui.TextField(r.CutLeft(width), FilterId(t), t.filter, t.search ? L"Search subfolders" : L"Type to filter", t.search ? icon::Search : icon::Filter, true)) {
        t.scroll = {};
        Rebuild(t, false, true);
        SyncSearch(ui, t);
    }
    if (active && r.W() > 100 && !InBinTab(t) && !t.net) {
        Rect c = r.CutLeft(84).Center(76, 17);
        Signal s = ui.Interact(FilterId(t) + 7, c);
        if (t.search || s.hot) ui.Fill(c, t.search ? th.selection : th.hover, 3);
        if (!t.search) ui.Box(c, {}, th.border, 3);
        ui.Text(c, L"Subfolders", {Font::Text, 11}, t.search ? th.text : th.muted, Align::Center);
        if (s.clicked) { t.search = !t.search; if (t.flat) { t.flat = false; Load(ui, t); } SyncSearch(ui, t); ui.Focus(FilterId(t), t.filter.len, -1); }
    }
    if (!t.list || (t.list->error && !Stale(t))) return;
    r.CutRight(10);
    if (Stale(t)) {
        if (ui.time - t.load_started > 0.15) ui.Text(r, t.job ? L"Searching\u2026" : L"Reading\u2026", ts, th.muted, Align::Right);
        return;
    }
    wchar_t b[128], x[32], y[32];
    Str n = FormatCount(t.view.n, x);
    if (t.marked) {
        Str z = FormatSize(t.marked_size, y);
        Str s = Fmt(b, t.unseen ? L"%d of %.*s marked, %.*s. %d more hidden" : L"%d of %.*s marked, %.*s", t.marked, (int)n.size(), n.data(), (int)z.size(), z.data(), t.unseen);
        if (t.unseen && ui.TextWidth(s, ts) > r.W()) s = Fmt(b, L"%d marked, %d hidden", t.marked, t.unseen);
        ui.Text(r, s, ts, th.accent, Align::Right);
    } else if (t.unseen) ui.Text(r, Fmt(b, r.W() < 220 ? L"%d marked, hidden" : L"%d marked, hidden by the filter", t.unseen), ts, th.muted, Align::Right);
    else if (filtering && !t.filter.len) {
        Str hint = L"=exact   a|b   !not   *.txt   >10mb   :image   :today";
        if (ui.TextWidth(hint, ts) < r.W()) ui.Text(r, hint, ts, th.faint, Align::Right);
    } else if (t.job && t.dupes) {
        Str z = FormatCount(t.scanned, y);
        ui.Text(r, t.percent ? Fmt(b, L"Comparing\u2026 %d%%", t.percent) : Fmt(b, L"%.*s looked at\u2026", (int)z.size(), z.data()), ts, th.muted, Align::Right);
    } else if (t.list->dupes) {
        if (!t.sets) return;
        if (r.W() > 170) {
            Rect c = r.CutRight(82).Center(82, 17);
            Signal s = ui.Interact(ui.MakeId(L"extras"), c);
            if (s.hot) ui.Fill(c, th.hover, 3);
            ui.Box(c, {}, th.border, 3);
            ui.Text(c, L"Mark extras", {Font::Text, 11}, th.muted, Align::Center);
            ui.Tooltip(s, ui.MakeId(L"extras"), L"Marks all copies but the oldest of each");
            if (s.clicked) Exec(ui, cMarkExtras);
            r.CutRight(8);
        }
        Str z = FormatSize(t.waste, y);
        ui.Text(r, Fmt(b, r.W() > 200 ? L"%d %s, %.*s in extra copies" : L"%d %s, %.*s", t.sets, t.sets == 1 ? L"set" : L"sets", (int)z.size(), z.data()), ts, th.faint, Align::Right);
    } else if (t.job) {
        Str z = FormatCount(t.scanned, y);
        ui.Text(r, Fmt(b, r.W() < 180 ? L"%.*s\u2026" : L"%.*s found, %.*s searched\u2026", (int)n.size(), n.data(), (int)z.size(), z.data()), ts, th.muted, Align::Right);
    } else if (t.list->search && r.W() >= 130) {
        Str z = FormatCount(t.scanned, y);
        if (t.list->skipped) {      // say so if there is room: a search for build folders would look complete otherwise
            Str s = Fmt(b, L"%s%.*s found, git-ignored skipped", t.list->truncated ? L"First " : L"", (int)n.size(), n.data());
            if (ui.TextWidth(s, ts) < r.W()) { ui.Text(r, s, ts, th.faint, Align::Right); return; }
        }
        if (r.W() < 230) ui.Text(r, Fmt(b, L"%s%.*s found", t.list->truncated ? L"First " : L"", (int)n.size(), n.data()), ts, th.faint, Align::Right);
        else ui.Text(r, Fmt(b, L"%s%.*s of %.*s in %.0f ms", t.list->truncated ? L"First " : L"", (int)n.size(), n.data(), (int)z.size(), z.data(), t.list->ms), ts, th.faint, Align::Right);
    } else if (t.list->bin) {
        u64 sum = 0;
        for (int i : t.view) sum += t.list->items[i].size;
        Str z = FormatSize(sum, y);
        ui.Text(r, Fmt(b, L"%.*s %s, %.*s", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items", (int)z.size(), z.data()), ts, th.faint, Align::Right);
    } else if (r.W() < 130) ui.Text(r, Fmt(b, L"%.*s %s", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items"), ts, th.faint, Align::Right);
    else if (t.loading && ui.time - t.load_started > 0.15) ui.Text(r, L"Reading\u2026", ts, th.muted, Align::Right);
    else if (t.batch) ui.Text(r, L"Adding up folders\u2026", ts, th.muted, Align::Right);
    else if (g_sign.busy && SameServer(g_sign.path, t.path)) ui.Text(r, L"Signing in\u2026", ts, th.muted, Align::Right);
    else if (t.list->more) ui.Text(r, L"Looking for more\u2026", ts, th.muted, Align::Right);
    else if (t.net) ui.Text(r, Fmt(b, L"%.*s %s", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items"), ts, th.faint, Align::Right);
    else if (t.sizes_ms && !Icmp(t.size_root, t.path)) ui.Text(r, Fmt(b, L"%.*s %s, sizes in %.0f ms", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items", t.sizes_ms), ts, th.faint, Align::Right);
    else if (t.list->ignored && !t.list->flat) ui.Text(r, Fmt(b, L"%.*s %s, %d ignored by git", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items", t.list->ignored), ts, th.faint, Align::Right);
    else ui.Text(r, Fmt(b, L"%s%.*s %s in %.1f ms", t.list->truncated ? L"First " : L"", (int)n.size(), n.data(), t.view.n == 1 ? L"item" : L"items", t.list->ms), ts, th.faint, Align::Right);
    if (t.flat && !active) {
        float w = 78;
        r.CutRight(150);
        if (r.W() > w) { Rect c = r.CutRight(w).Center(w, 17); ui.Fill(c, th.selection, 3); ui.Text(c, L"Flattened", {Font::Text, 11}, th.text, Align::Center); }
    }
}

static void PaneView(Ui& ui, Rect r, Pane* p) {
    const Theme& th = ui.theme;
    p->rect = r;
    if (!p->tabs.n) return;
    if (ui.Pressed(r)) SetFocus(ui, p);
    if (g_dropping && r.Contains(ui.mouse) && (IsFiles(p) || (p->tabs.n && InBinTab(Cur(p)))) && !(g_drag.from == &Cur(p))) {
        wcscpy_s(g_drag.target, Cur(p).path);       // rows drawn below may narrow this to a folder
        g_drag.hl = r;
    }
    ui.PushId(p->id);
    ui.Fill(r, th.panel);
    Rect bar = r.CutTop(ux::Title);
    ui.Fill(bar, th.window);
    ui.Fill({bar.x0, bar.y1 - 1, bar.x1, bar.y1}, th.border);
    if (Caption(ui, bar)) bar.CutRight(16);
    if (!g_side && r.x0 == 0 && bar.y0 == 0) {
        if (ui.IconButton(bar.CutLeft(34).Center(28, 26), icon::Sidebar, Say(L"Show sidebar (Ctrl+B)"), true, 13)) Exec(ui, cSidebar);
    }
    Arr<TabItem> items;
    for (Tab* t : p->tabs) {
        u64 img = 0;
        if (t->kind == Kind::Files) {
            const wchar_t* of = IconOf(t->path);
            img = PathIcon(ui, of);
            if (ui.Image({}, img) == Img::Missing) RequestImage(img, of, (int)(16 * ui.scale + 0.5f), false);
        }
        items.Push({t->id, t->title, t->kind == Kind::Files ? icon::Folder : t->kind == Kind::Million ? icon::Speed : icon::Palette, img});
    }
    TabEvent ev = ui.TabBar(bar, items.data, items.n, p->active, p == g_focus);
    items.Free();
    switch (ev.kind) {
    case TabEvent::Select: p->active = ev.index; break;
    case TabEvent::Close: CloseTab(ui, p, ev.index); break;
    case TabEvent::New: SetFocus(ui, p); Exec(ui, cNewTab); break;
    case TabEvent::Move: {
        Tab* t = p->tabs[ev.index];
        p->tabs.Remove(ev.index);
        p->tabs.Insert(ev.to, t);
        p->active = ev.to;
        break;
    }
    case TabEvent::Drag: case TabEvent::Drop: g_tabdrag = {p, ev.index, ev.kind == TabEvent::Drop}; break;
    default: break;
    }
    if (p->tabs.n) {
        Tab& t = Cur(p);
        ui.PushId(t.id);
        ui.PushClip(r);
        Rect nav = r.CutTop(ux::Bar), line = nav;
        NavBar(ui, nav, t);
        nav = line;
        ui.Fill({nav.x0, nav.y1 - 1, nav.x1, nav.y1}, th.border);
        Rect foot = r.CutBottom(ux::Status);
        if (t.kind == Kind::Files) {
            if (ui.ModsDown() & ModCtrl) if (float w = ui.Wheel(r)) SetZoom(ui, t, t.zoom + (w > 0 ? 1 : -1));
            FilesView(ui, r, t, p == g_focus && !g_side_keys);
            // What the rows did not take is the folder itself.
            Signal rest = ui.Interact(ui.MakeId(L"rest"), r);
            if (rest.right_clicked) { SetFocus(ui, p); WindowsMenu(ui, true, ui.mouse); }
            if (rest.pressed && !(ui.ModsDown() & (ModCtrl | ModShift))) ClearMarks(t);
            // Holding files near the top or bottom scrolls.
            if (g_dropping && r.Contains(ui.mouse)) {
                float edge = ui.mouse.y < r.y0 + 44 ? -1.0f : ui.mouse.y > r.y1 - 24 ? 1.0f : 0.0f;
                if (edge != 0) { t.scroll.target += edge * 500 * ui.dt; ui.Redraw(); }
            }
        } else if (t.kind == Kind::Million) MillionView(ui, r, t, p == g_focus && !g_side_keys);
        else GalleryView(ui, r, t);
        if (&Cur(p) == &t) {
            Footer(ui, foot, t);
            if (t.renaming >= 0 && !ui.IsFocused(RenameId(t))) FinishRename(ui, t, true);
        }
        ui.PopClip();
        ui.PopId();
        OpenClicked(ui);
    }
    ui.PopId();
}

static void Layout(Ui& ui, Rect r) {
    Pane *a = g_panes[0], *b = g_panes.n > 1 ? g_panes[1] : nullptr;
    if (!b) { PaneView(ui, r, a); return; }
    float size = r.W(), lo = Min(170.0f, size * 0.5f), hi = Max(size - 170, size * 0.5f);
    float at = floorf(Clamp(size * g_split, lo, hi) * ui.scale) / ui.scale;
    Rect left = r.CutLeft(at), line = r.CutLeft(1);
    ui.Fill(line, ui.theme.border);
    // The grab area overlaps both panes, and comes first so that it wins.
    if (ui.Splitter({line.x0 - 3, line.y0, line.x1 + 3, line.y1}, ui.MakeId(L"split"), at, lo, hi)) g_split = at / size;
    PaneView(ui, left, a);
    PaneView(ui, r, b);
}

// Dropping a tab on another pane moves it there. With a single pane, its left and right edges open a second one.
// The pane that a tab held there would go to, and where in it. side: 1 or 2 for a new pane left or right of it.
static Pane* DockAt(Vec2 at, Rect& z, int& side) {
    Pane* to = nullptr;
    for (Pane* p : g_panes) if (p->rect.Contains(at)) to = p;
    if (!to) return nullptr;
    Rect r = z = to->rect;
    float fx = (at.x - r.x0) / r.W();
    side = g_panes.n > 1 || at.y < r.y0 + 62 ? 0 : fx < 0.28f ? 1 : fx > 0.72f ? 2 : 0;
    if (side == 1) z.x1 = r.x0 + r.W() / 2;
    if (side == 2) z.x0 = r.x0 + r.W() / 2;
    return to;
}
// Tabs that were dragged here from another window.
static void TakeTabs(Ui& ui) {
    for (GivenTab& g : g_given) {
        Rect z;
        int side = 0, before = g_panes.n;
        Pane* to = DockAt(g.at, z, side);
        CloseTool();
        if (to && side) to = NewPane(side == 1);
        if (!to) to = g_focus;
        if (AddTab(ui, to, {g.text, (size_t)g.n})) { g_focus = to; g_side_keys = false; ui.Focus(0); }
        else if (g_panes.n > before) PrunePanes(ui);
        free(g.text);
    }
    g_given.Clear();
}
static void DragLabel(Ui& ui, Str s) {
    float w = Min(300.0f, ui.TextWidth(s) + 25), x = Clamp(ui.mouse.x + 12, 4.0f, Max(4.0f, ui.window.x1 - w - 4)), y = Clamp(ui.mouse.y + 8, 4.0f, Max(4.0f, ui.window.y1 - 30));
    Rect g{x, y, x + w, y + 26};
    ui.Shadow(g.Offset(0, 3), 4, 10, ui.theme.shadow);
    ui.Box(g, ui.theme.raised, ui.theme.accent, 4);
    ui.Text(g.Inset(12, 0), s, {}, ui.theme.text);
}
static void DockTabs(Ui& ui) {
    Rect z;
    int side = 0;
    Vec2 at;
    if (ui.TabOver(at) && DockAt(at, z, side)) {
        ui.BeginOverlay();
        ui.Box(z.Inset(3), Fade(ui.theme.accent, 0.18f), ui.theme.accent, 4);
        ui.EndOverlay();
    }
    if (!g_tabdrag.from) return;
    auto d = g_tabdrag;
    g_tabdrag = {};
    if (d.index >= d.from->tabs.n) return;
    TabSpot place = ui.TabPlace();
    if (place != TabSpot::Here && d.from->tabs[d.index]->kind == Kind::Files) {
        Tab& t = *d.from->tabs[d.index];
        int all = 0;
        for (Pane* q : g_panes) all += q->tabs.n;
        if (place == TabSpot::Outside && all == 1) return;       // it has a window of its own already
        if (!d.drop) {
            wchar_t b[200];
            ui.BeginOverlay();
            DragLabel(ui, place == TabSpot::Window ? Str{t.title} : Fmt(b, L"New window: %s", t.title));
            ui.EndOverlay();
            return;
        }
        bool gone;
        if (place == TabSpot::Window) {
            Arr<wchar_t> text;
            TabText(t, text);
            gone = ui.GiveTab({text.data, (size_t)text.n});
            text.Free();
            if (!gone) ui.Toast(L"The other window did not take the tab. Is it asking something?", icon::Info);
        } else gone = OpenWindow(ui, t, true);
        if (gone) CloseTab(ui, d.from, d.index);
        return;
    }
    side = 0;
    Pane* to = DockAt(ui.mouse, z, side);
    if (!to) return;
    bool noop = to == d.from && (!side || d.from->tabs.n == 1);
    Tab* t = d.from->tabs[d.index];
    if (!d.drop) {
        ui.BeginOverlay();
        if (!noop) ui.Box(z.Inset(3), Fade(ui.theme.accent, 0.18f), ui.theme.accent, 4);
        DragLabel(ui, t->title);
        ui.EndOverlay();
        return;
    }
    if (noop) return;
    if (side) to = NewPane(side == 1);
    d.from->tabs.Remove(d.index);
    if (d.from->active >= d.from->tabs.n) d.from->active = Max(0, d.from->tabs.n - 1);
    to->tabs.Push(t);
    to->active = to->tabs.n - 1;
    SetFocus(ui, to);
    ui.Redraw();
}

// Whether files may be put in a folder: not into themselves, and moving them to where they are makes no sense.
static bool CanDrop(const wchar_t* paths, const wchar_t* to, bool move) {
    size_t n = wcslen(to);
    if (n && to[n - 1] == '\\') n--;
    for (const wchar_t* p = paths; *p; p += wcslen(p) + 1) {
        if (Inside(p, to)) return false;
        const wchar_t* leaf = wcsrchr(p, L'\\');
        if (move && leaf && (size_t)(leaf - p) == n && !Nicmp(p, to, n)) return false;
    }
    return true;
}

struct Arriving { wchar_t *temp, *to; };
static Arr<Arriving> g_arriving;        // being written by the program they come from
static void DropFiles(Ui& ui) {
    FileDrop& d = ui.Drop();
    if (!d.over || !g_drag.target[0]) return;
    if (g_drag.run) {               // Windows starts it with them
        if (!d.count || (g_drag.from && g_drag.from->arc)) return;
        d.effect = d.copy_ok ? Effect::Copy : Effect::Move;
        d.open = true;
        wcscpy_s(d.folder, g_drag.target);
        ui.BeginOverlay();
        ui.Box(g_drag.hl, Fade(ui.theme.accent, 0.10f), ui.theme.accent, 3);
        ui.EndOverlay();
        if (d.dropped) ui.DropInto(g_drag.target);
        return;
    }
    if (ArchiveAt(g_drag.target)) return;
    if (IsBin(g_drag.target)) {     // only from here: other programs would not expect their files to go there
        if (!d.own || !d.count || !d.move_ok) return;
        d.effect = Effect::Move;
        wcscpy_s(d.folder, kBin);
    }
    // Windows' rules: a move within a drive, a copy to another one. Ctrl copies and Shift moves.
    bool move = d.mods & ModCtrl ? false : d.mods & ModShift ? true : d.preferred != Effect::None ? d.preferred == Effect::Move :
                !Nicmp(d.paths, g_drag.target, 3);
    if (!d.count) move = false;
    if (move ? !d.move_ok : !d.copy_ok) move = !move;
    if (move ? !d.move_ok : !d.copy_ok) return;
    if (d.count && !IsBin(g_drag.target) && !CanDrop(d.paths, g_drag.target, move)) return;
    d.effect = move || IsBin(g_drag.target) ? Effect::Move : Effect::Copy;
    wcscpy_s(d.folder, g_drag.target);
    ui.BeginOverlay();
    ui.Box(g_drag.hl, Fade(ui.theme.accent, 0.10f), ui.theme.accent, 3);
    ui.EndOverlay();
    if (!d.dropped) return;

    if (!d.count) {         // a mail attachment, say: it becomes a file in a hidden folder there first
        long err;
        wchar_t b[200], why[200], *temp = MakeTemp(g_drag.target, err);
        if (!temp) { Str r = Reason(err, why); ui.Toast(Fmt(b, L"Could not save it here. %.*s", (int)Min(r.size(), (size_t)120), r.data()), icon::Info); return; }
        g_arriving.Push({temp, _wcsdup(g_drag.target)});
        ui.SaveDrop(temp, [](Ui& ui, const wchar_t* temp, int saved, int failed) {
            for (int i = 0; i < g_arriving.n; i++) {
                Arriving a = g_arriving[i];
                if (wcscmp(a.temp, temp)) continue;
                g_arriving.Remove(i);
                wchar_t b[120];
                if (!saved) ui.Toast(Fmt(b, L"%d %s could not be saved", failed, failed == 1 ? L"item" : L"items"), icon::Info);
                if (saved) { g_ops_running++; g_jobs.Push(StartArrival(ui.hwnd, a.temp, a.to, failed)); }
                else DropTemp(a.temp);
                free(a.to);
                break;
            }
        });
        return;
    }
    g_op_paths.Clear();
    for (const wchar_t* p = d.paths; *p; p += wcslen(p) + 1) {
        int n = (int)wcslen(p) + 1;
        memcpy(g_op_paths.Grow(n), p, n * sizeof(wchar_t));
    }
    g_op_paths.Push(0);
    g_op_count = d.count;
    if (IsBin(g_drag.target)) { GiveOp(ui, Op::Delete, nullptr); return; }
    // Within the app a plain drop asks, as does the right button. The target stays valid for the menu.
    if (d.move_ok && (d.right || (d.own && !(d.mods & (ModCtrl | ModShift))))) ui.OpenMenu(kDropMenu, ui.mouse);
    else GiveOp(ui, move ? Op::Move : Op::Copy, g_drag.target, d.own ? nullptr : ui.TakeDrop());
}

// ----------------------------------------------------------------- inspector
static void Inspector(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    ui.PushId(0x1259);
    ui.Fill(r, th.side);
    Rect bar = r.CutTop(32);
    ui.Fill(bar, th.window);
    ui.Fill({bar.x0, bar.y1 - 1, bar.x1, bar.y1}, th.border);
    Caption(ui, bar);
    ui.Text(bar.Inset(12, 0), L"Inspector", {Font::Text, 12}, th.muted);
    Tab& t = Cur();
    Entry* e = t.kind == Kind::Files ? At(t, t.cursor) : nullptr;
    if (!e) { ui.Empty(r, icon::Eye, L"Nothing to show", L"Move the cursor to an item."); ui.PopId(); return; }

    Str name = t.list->Name(*e);
    bool pic = HasThumb(*t.list, *e, true) && LookFor(*t.list, *e).icon != icon::Document;
    // An archive shows what is in it, unless finding that out takes reading through a lot.
    Look look = LookFor(*t.list, *e);
    Str ext = t.list->Ext(*e);
    bool quick = ext.size() < 5 && ext.size() > 1 && (FoldCase(ext[0]) == '7' || FoldCase(ext[0]) == 'i' || FoldCase(ext[0]) == 'r' || (FoldCase(ext[0]) == 'z' && FoldCase(ext[1]) == 'i'));      // zip, 7z, rar, iso
    bool arc = !e->dir && !t.arc && !t.list->bin && !e->cloud && IsArchive(name) && look.icon == icon::Zip && (quick || e->size < 32 << 20);
    u64 key = (HashName(t.path) * 31 + HashItem(*t.list, *e) + e->time + (t.arc || arc ? g_unlocked : 0)) | 1;
    if (key != g_preview_key) {
        g_preview_key = key;
        g_preview_gen = (g_preview_gen + 1) & 0x7FFFFFFF;
        g_preview_scroll = {};
        FreeMsg(g_preview); g_preview = nullptr;
        FreeMsg(g_peek); g_peek = nullptr;
        wchar_t p[kMaxPath];
        RealPath(*t.list, *e, p);
        if (t.net) {}       // no contact with a server just because the cursor goes by
        else if (e->dir || arc) LoadListing(0, g_preview_gen | 0x80000000, p);
        else if (!pic && !e->cloud) LoadPreview(g_preview_gen, p);
    }
    Rect info = r.CutBottom(82).Inset(12, 8);
    ui.Fill({r.x0, r.y1, r.x1, r.y1 + 1}, th.border);
    wchar_t a[32], b[96];
    Str sz = FormatSize(e->size, a);
    ui.Text(info.CutTop(20), name, {Font::Semibold, 12.5f}, th.text);
    if (arc && g_peek && !g_peek->arc) ui.Text(info.CutTop(18), Fmt(b, L"%.*s, %d %s", (int)sz.size(), sz.data(), g_peek_view.n, g_peek_view.n == 1 ? L"item" : L"items"), {Font::Text, 12}, th.muted);
    else ui.Text(info.CutTop(18), t.net ? TypeName(*t.list, *e, a) : e->dir ? (g_peek ? Fmt(b, L"Folder, %d %s", g_peek_view.n, g_peek_view.n == 1 ? L"item" : L"items") : Str{L"Folder"})
                                    : Fmt(b, L"%.*s", (int)sz.size(), sz.data()), {Font::Text, 12}, th.muted);
    ui.Text(info.CutTop(18), FormatTime(e->time, a), {Font::Text, 12}, th.muted);

    Id sid = ui.MakeId(7);
    if (arc && g_peek && g_peek->arc) {
        ArcError why = (ArcError)g_peek->arc;
        ui.Empty(r, why == ArcError::Password ? icon::Lock : icon::Zip, why == ArcError::Password ? L"This archive has a password" : ArcText(why), {});
    } else if (e->dir || arc) {
        if (g_peek) {
            double content = g_peek_view.n * 22.0 + 8;
            ui.BeginScroll(r, sid, content, g_preview_scroll);
            int first = Max(0, (int)(g_preview_scroll.pos / 22));
            for (int i = first; i < Min(g_peek_view.n, first + (int)(r.H() / 22) + 2); i++) {
                Entry& c = g_peek->items[g_peek_view[i]];
                float y = r.y0 + 4 + (float)(i * 22.0 - g_preview_scroll.pos);
                Rect row = Rect{r.x0, y, r.x1, y + 22}.Inset(12, 0);
                FileIcon(ui, row.CutLeft(16), *g_peek, c, 16, 1);
                row.CutLeft(8);
                ui.Text(row, g_peek->Name(c), {Font::Text, 12}, th.muted);
            }
            ui.EndScroll(r, sid, content, g_preview_scroll);
        }
    } else if (pic) {
        Rect box = r.Inset(12);
        float side = Min(box.W(), box.H());
        int px = side * ui.scale > 256 ? 512 : 256;     // two sizes, so resizing the panel does not reload the image
        if (!Thumb(ui, box, *t.list, *e, (int)(px / ui.scale), 1)) FileIcon(ui, box, *t.list, *e, 64, 0.8f);
    } else if (g_preview) {
        PreviewMsg& m = *g_preview;
        double content = (m.lines.n - 1) * 16.0 + 16;
        ui.BeginScroll(r, sid, content, g_preview_scroll);
        int first = Max(0, (int)(g_preview_scroll.pos / 16));
        for (int i = first; i < Min(m.lines.n - 1, first + (int)(r.H() / 16) + 2); i++) {
            float y = r.y0 + 8 + (float)(i * 16.0 - g_preview_scroll.pos);
            Str line{m.text.data + m.lines[i], size_t(m.lines[i + 1] - m.lines[i])};
            // Clipped at the edge rather than ellipsized: this is text, not a label.
            ui.Text({r.x0 + 12, y, r.x0 + 6000, y + 16}, line, {Font::Mono, 11}, m.binary ? th.faint : th.muted);
        }
        ui.EndScroll(r, sid, content, g_preview_scroll);
    } else if (e->cloud) ui.Empty(r, icon::Download, L"Stored online", L"Opening it will download it.");
    ui.PopId();
}

// The keys used most. They leave from the right when it gets narrow.
static void ShortcutBar(Ui& ui, Rect r) {
    const Theme& th = ui.theme;
    ui.Fill(r, th.window);
    ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
    bool right = Across(false) != cCopyLeft;
    struct { Cmd c; Str key, label; } keys[] = {
        {cPalette, L"F1", L"Commands"}, {Across(false), right ? L"Ctrl \u2192" : L"Ctrl \u2190", L"Copy"}, {Across(true), right ? L"Ctrl Shift \u2192" : L"Ctrl Shift \u2190", L"Move"},
        {cOtherPane, L"Tab", L"Other pane"}, {cDelete, L"Del", L"Delete"}, {cRename, L"F2", L"Rename"}, {cRefresh, L"F5", L"Refresh"},
        {cNewFolder, L"Ctrl Shift N", L"New folder"}, {cContext, L"F10", L"Menu"}};
    constexpr int kKeys = (int)ARRAYSIZE(keys);
    wchar_t own[kKeys][48];
    for (int i = 0; i < kKeys; i++) if (g_keys[keys[i].c]) {
        Str k = keys[i].key = Fmt(own[i], L"%.*s", (int)FirstKey(keys[i].c).size(), FirstKey(keys[i].c).data());
        for (size_t c = 0; c + 1 < k.size(); c++) if (own[i][c] == '+') own[i][c] = ' ';
    }
    TextStyle ts{Font::Text, 12}, ks{Font::Semibold, 11};
    float cap[kKeys], w[kKeys], sum = 0;
    int n = 0;
    for (; n < kKeys; n++) {
        cap[n] = keys[n].key.empty() ? 0 : Max(27.0f, ui.TextWidth(keys[n].key, ks) + 12);
        w[n] = cap[n] + 6 + ui.TextWidth(keys[n].label, ts) + 12;
        if (sum + w[n] > r.W()) break;
        sum += w[n];
    }
    float extra = n ? (r.W() - sum) / n : 0;
    ui.PushId(0xF0F0);
    for (int i = 0; i < n; i++) {
        Rect c = r.CutLeft(w[i] + extra);
        Signal s = ui.Interact(ui.MakeId((u64)i), c);
        if (s.hot) ui.Fill(c, s.held ? th.press : th.hover);
        bool off = !Allowed(*FindCmd(keys[i].c), Cur()) || (keys[i].c == cOtherPane && g_panes.n < 2);
        Rect in = c.Center(w[i] - 12, c.H());
        Rect k = in.CutLeft(cap[i]).Center(cap[i], 17);
        if (cap[i]) ui.Fill(k, th.press, 3);
        ui.Text(k, keys[i].key, ks, off ? th.faint : th.accent, Align::Center);
        in.CutLeft(6);
        ui.Text({in.x0, in.y0, in.x1 + 4, in.y1}, keys[i].label, ts, off ? th.faint : s.hot ? th.text : th.muted);
        if (s.clicked && !off) Exec(ui, keys[i].c);
    }
    ui.PopId();
}

// One line per copy or move that takes longer than a moment.
static void OpBars(Ui& ui, Rect& all) {
    const Theme& th = ui.theme;
    for (OpJob* j : g_jobs) {
        OpState s = GetOp(j);
        if (s.own) ui.WakeIn(s.seconds < 0.5f ? 0.1 : 0.06);
        if (!s.own || s.seconds < 0.5f || all.H() < 200) continue;
        Rect r = all.CutBottom(30);
        ui.Fill(r, th.window);
        ui.Fill({r.x0, r.y0, r.x1, r.y0 + 1}, th.border);
        ui.PushId((u64)j);
        Rect in = r.Inset(10, 0);
        if (s.can_stop && !s.stopping && ui.IconButton(in.CutRight(24).Center(24, 24), icon::Close, L"Stop", true, 10)) StopOp(j);
        // A file costs time of its own, whatever its size.
        double all_work = (double)s.total + s.of * 131072.0, work = (double)s.bytes + s.files * 131072.0;
        float t = all_work > 0 ? (float)(work / all_work) : 0;
        wchar_t b[200], a1[32] = {}, a2[32] = {}, a3[32], a4[32], a5[32], left[48] = {};
        if (!s.scanning && s.seconds > 1 && t > 0.02f) {
            int sec = (int)(s.seconds * (1 - t) / t) + 1;
            if (sec < 60) Fmt(left, L"   %d s left", sec); else Fmt(left, L"   %d min left", (sec + 59) / 60);
        }
        Str head = s.stopping ? Str{L"Stopping"} : s.op == Op::Pack && !s.of ? Str{L"Packing"} : !s.of ? Str{s.op == Op::Delete || s.op == Op::Erase ? L"Deleting" : s.op == Op::Move ? L"Finishing" : L"Checking links"} : Fmt(b, L"%s %s of %s%s", s.turn != Turn::First ? s.turn == Turn::Undo ? L"Undoing" : L"Redoing" : s.op == Op::Move ? L"Moving" : s.op == Op::Restore ? L"Restoring" : s.op == Op::Erase || s.op == Op::Delete ? L"Deleting" : s.op == Op::Pack ? L"Packing" : L"Copying", FormatCount(s.files, a1).data(), FormatCount(s.of, a2).data(), s.scanning ? L"+" : L"");
        in.CutRight(8);
        if (s.away && !s.stopping) {        // from the cloud: that is what it waits for
            wchar_t z[32], d[64];
            Str more = Fmt(d, L"%s to download", FormatSize(s.away, z).data());
            float w = Min(ui.TextWidth(head) + 14, in.W() * 0.4f);
            ui.Text(in.CutLeft(w), head, {}, th.text);
            Rect c = in.CutLeft(Min(ui.TextWidth(more) + 36, in.W()));
            ui.Icon(c.CutLeft(16), icon::Cloud, 12, th.accent);
            c.CutLeft(6);
            ui.Text(c, more, {}, th.muted);
        } else ui.Text(in.CutLeft(Min(230.0f, in.W() * 0.4f)), head, {}, th.text);
        if (!s.total) ui.Progress(in.Center(in.W(), 4), t, th.accent);
        else if (s.of) {
            wchar_t c[200];
            Str tail = Fmt(c, L"%s of %s   %s/s%s", FormatSize(s.bytes, a3).data(), FormatSize(s.total, a4).data(), FormatSize((u64)(s.bytes / Max(s.seconds, 0.1f)), a5).data(), left);
            if (in.W() > 380) ui.Text(in.CutRight(290), tail, {}, th.muted, Align::Right);
            in.CutRight(12);
            ui.Progress(in.Center(in.W(), 4), t, th.accent);
        }
        ui.PopId();
    }
}

// --------------------------------------------------------------------- frame
static void BenchStep(Ui& ui) {
    if (ui.stats.frames > 60) g_samples.Push(ui.stats.cpu_ms);
    ui.Redraw();
    if (g_samples.n < 1200) return;
    Sort(g_samples.data, g_samples.n, [](auto a, auto b) { return a < b; });
    double sum = 0;
    for (float f : g_samples) sum += f;
    FILE* f = nullptr;
    if (!_wfopen_s(&f, g_bench, L"w") && f) {
        fprintf(f, "frames %d  avg %.3f ms  median %.3f  p99 %.3f  max %.3f  quads %d  startup %.0f ms\n", g_samples.n,
                sum / g_samples.n, g_samples[g_samples.n / 2], g_samples[g_samples.n * 99 / 100], g_samples[g_samples.n - 1],
                ui.stats.quads, ui.stats.startup_ms);
        fclose(f);
    }
    g_samples.Clear();
    ui.Quit();
}

#include "tools.inl"

static void Frame(Ui& ui) {
    if (!g_focus || !g_focus->tabs.n) return;
    WatchFolders();
    if (g_bench[0]) BenchStep(ui);
    ui.CaptionArea({0, 0, ui.window.x1, 32});
    bool tool = g_tool != Tool::None;
    g_dropping = ui.Drop().over && !tool;
    if (!ui.Drop().own) g_drag.from = nullptr;
    if (g_dropping || !ui.IsOpen(kDropMenu)) { g_drag.target[0] = 0; g_drag.run = false; }
    if (!tool) Shortcuts(ui);
    tool = g_tool != Tool::None;
    PrunePanes(ui);
    if (!g_focus->tabs.n) return;

    Rect all = ui.window;
    ui.Fill(all, ui.theme.panel);
    if (g_fbar && !tool) ShortcutBar(ui, all.CutBottom(26));
    OpBars(ui, all);
    if (g_side && all.W() > kSideMin) {
        Rect s = all.CutLeft(g_side_w);
        Rect line = all.CutLeft(1);
        ui.Splitter({line.x0 - 3, line.y0, line.x1 + 3, line.y1}, ui.MakeId(L"side"), g_side_w, 150, 340);
        SidebarView(ui, s);
        ui.Fill(line, ui.theme.border);
    }
    if (g_info && all.W() > 640) {
        Rect s = all.CutRight(g_info_w);
        Rect line = all.CutRight(1);
        float inv = -g_info_w;
        if (ui.Splitter({line.x0 - 3, line.y0, line.x1 + 3, line.y1}, ui.MakeId(L"info"), inv, -520, -200)) g_info_w = -inv;
        Inspector(ui, s);
        ui.Fill(line, ui.theme.border);
    }
    if (tool) { if (g_tool == Tool::Rename) RenameView(ui, all); else if (g_tool == Tool::Sync) SyncView(ui, all); else if (g_tool == Tool::Space) SpaceView(ui, all); }
    else {
        Layout(ui, all);
        DockTabs(ui);
        DropFiles(ui);
    }
    Popups(ui);
    PrunePanes(ui);
}

// ------------------------------------------------------------------ settings
static bool SettingsPath(wchar_t (&out)[MAX_PATH]) {
    if (g_settings[0]) { wcscpy_s(out, g_settings); return true; }
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", out, MAX_PATH);
    if (!n || n > MAX_PATH - 32) return false;
    wcscat_s(out, L"\\dirk");
    CreateDirectoryW(out, nullptr);
    wcscat_s(out, L"\\settings.txt");
    return true;
}
static int g_theme, g_scale = 100;

// The layout: "g" is the place of the window, "s" says how two panes share the width, "p" starts a pane, and "a" is a tab in it.
static Arr<wchar_t> g_session;      // as text; what will be restored, or was saved last
static bool g_keep_session;         // started for particular folders: leave the saved layout alone
static WindowPlace g_place;         // as it was saved

static void PutPanes(Arr<wchar_t>& out) {
    if (g_panes.n > 1) Put(out, L"s 0 %d\n", (int)(g_split * 1000));
    for (Pane* p : g_panes) {
        int active = 0, count = 0;
        for (int i = 0; i < p->tabs.n; i++) if (p->tabs[i]->kind == Kind::Files) { if (i <= p->active) active = count; count++; }
        Put(out, L"p %d %d\n", active, (int)(p == g_focus));
        for (Tab* t : p->tabs) if (t->kind == Kind::Files) Put(out, L"a %d %d %d %s\n", t->zoom, (int)t->sort, (int)t->asc | t->grouped << 1, t->path);
    }
}

static void PutLayout(Ui& ui, Arr<wchar_t>& out) {
    WindowPlace w = ui.GetPlace();
    if (w.w > 0) Put(out, L"g %d %d %d %d %d\n", w.x, w.y, w.w, w.h, (int)w.max);
    PutPanes(out);
}

static wchar_t* NextLine(wchar_t*& at) {
    if (!*at) return nullptr;
    wchar_t* line = at;
    while (*at && *at != '\n') at++;
    if (*at) *at++ = 0;
    return line;
}
// Older versions had any number of panes, also above each other: tabs of a third one and so on go to the second.
static void MakePanes(Ui& ui, wchar_t* at) {
    Pane* p = g_focus;
    int active = 0, seen = 0;
    auto finish = [&] {
        if (!p->tabs.n) NewTab(ui, p, Kind::Files, g_places[0].path);
        p->active = Clamp(active, 0, p->tabs.n - 1);
    };
    bool shared = false;
    while (wchar_t* line = NextLine(at)) {
        wchar_t* end;
        int v = wcstol(line + 1, &end, 10);
        if (line[0] == 's' && !shared) {
            shared = true;
            if (!v) g_split = Clamp((float)wcstol(end, &end, 10) / 1000, 0.05f, 0.95f);
        } else if (line[0] == 'p') {
            if (seen) finish();
            if (seen == 1) p = NewPane();
            if (seen < 2) active = v;
            seen++;
            if (wcstol(end, &end, 10) & 1) g_focus = p;
        } else if (line[0] == 'a') {
            int sort = wcstol(end, &end, 10), asc = wcstol(end, &end, 10);
            if (*end != ' ' || !end[1] || wcslen(end + 1) >= kMaxPath) continue;
            Tab& t = NewTab(ui, p, Kind::Files, end + 1);
            if (g_views_known) continue;        // older versions kept this for each tab, not for each folder
            t.zoom = Clamp(v, 0, kMaxZoom);
            t.sort = (SortColumn)Clamp(sort, 0, (int)SortSize);
            t.asc = asc & 1;
            RememberView(t);
        }
    }
    finish();
    for (Pane* x : g_panes) for (Tab* t : x->tabs) t->went = false;      // nobody asked for them just now
}

static bool SettingsChanged();
static bool g_unread;               // there are settings, but they could not be read yet: nothing may be saved over them
static bool g_save_again;           // it did not work the last time
static bool g_reread;
// Saved shortly after a change as well as at the end, so it survives a restart of Windows.
static void WatchSession(Ui& ui) {
    static double next;
    static bool first = true;
    static double look;
    if (!g_settings_on) return;
    // The other windows should have a change before the user gets there, or they would write over it.
    if (ui.time >= look) { look = ui.time + 0.3; if (SettingsChanged() || g_save_again) SaveSettings(); }
    else ui.WakeIn(look - ui.time + 0.01);
    if (g_unread) g_reread = true;
    if (g_unread || g_save_again) ui.WakeIn(0.5);
    if (g_keep_session) return;
    if (ui.time < next) { ui.WakeIn(next - ui.time + 0.01); return; }
    Arr<wchar_t> now;
    PutLayout(ui, now);
    now.Push(0);
    bool same = now.n == g_session.n && !memcmp(now.data, g_session.data, now.n * sizeof(wchar_t));
    Arr<wchar_t> old = g_session;
    g_session = now;
    old.Free();
    if (same) return;
    next = ui.time + 2;
    if (!first) SaveSettings();
    first = false;
}

// Before it was called Dirk, this program kept its settings here.
static bool OldSettingsPath(wchar_t (&out)[MAX_PATH]) {
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", out, MAX_PATH);
    if (g_settings[0] || !n || n > MAX_PATH - 32) return false;
    wcscat_s(out, L"\\flint\\demo.txt");
    return true;
}
// Another program can have the file for a moment, such as one that makes backups. That must not pass for a file that isn't
// there, or the next save would replace everything in it by nothing.
enum class Read : u8 { Done, Missing, Busy };
static Read OpenSettings(const wchar_t* p, int tries, FILE*& f) {
    for (;;) {
        f = _wfsopen(p, L"r, ccs=UTF-8", _SH_DENYNO);
        if (f) return Read::Done;
        if (errno == ENOENT) return Read::Missing;
        if (--tries < 0) return Read::Busy;
        Sleep(10);
    }
}
// Replaces what is set now, but only if the file can be read.
static Read ReadSettings(int tries, bool layout_only = false) {
    wchar_t p[MAX_PATH], line[kMaxPath + 8];
    FILE* f = nullptr;
    if (!SettingsPath(p)) return Read::Missing;
    Read r = OpenSettings(p, tries, f);
    if (r == Read::Missing && OldSettingsPath(p)) r = OpenSettings(p, tries, f);
    if (r != Read::Done) return r;
    g_session.Clear();
    if (!layout_only) {
        for (wchar_t* b : g_bookmarks) free(b);
        for (wchar_t* x : g_skip) free(x);
        for (FolderView& v : g_views) free(v.path);
        g_bookmarks.Clear();
        g_skip.Clear();
        g_views.Clear();
        ClearCustom();
    }
    while (fgetws(line, ARRAYSIZE(line), f)) {
        size_t n = wcslen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n < 3) continue;
        int v = _wtoi(line + 2);
        if (layout_only && !wcschr(L"gspa", line[0])) continue;
        wchar_t* end = line + 1;
        switch (line[0]) {
        case 't': g_theme = Clamp(v, 0, (int)ThemeMode::Count - 1); break;
        case 'z': g_scale = Clamp(v, 60, 250); break;
        case 'w': g_side_w = (float)Clamp(v, 150, 340); break;
        case 'i': g_info_w = (float)Clamp(v, 200, 520); break;
        case 'c': for (int i = 1; i < (int)ARRAYSIZE(g_col_w); i++) g_col_w[i] = (float)Clamp((int)wcstol(end, &end, 10), 50, 480); break;
        case 'f':
            g_side = v & 1; g_fbar = v & 2; g_hidden = v & 4; g_info = v & 8; g_ignored = v & 16;
            g_open_marks = !(v & 32); g_open_drives = !(v & 64); g_open_places = !(v & 128);
            break;
        case 'x': g_skip.Push(_wcsdup(line + 2)); break;
        case 'b': g_bookmarks.Push(_wcsdup(line + 2)); break;
        case 'k': case 'o': ReadCustom(line); break;
        case 'n': case 'v': {
            FolderView x{};
            x.zoom = Clamp((int)wcstol(end, &end, 10), 0, kMaxZoom);
            x.sort = Clamp((int)wcstol(end, &end, 10), 0, (int)SortSize);
            int bits = wcstol(end, &end, 10);
            x.asc = bits & 1;
            x.grouped = bits & 2;
            x.below = bits & 4;
            if (line[0] == 'n') { g_normal = x; g_normal.below = false; g_views_known = true; }
            else if (*end == ' ' && end[1]) { x.path = _wcsdup(end + 1); g_views.Push(x); }
            break;
        }
        case 'g': {
            int at[5];
            for (int& i : at) i = wcstol(end, &end, 10);
            g_place = {at[0], at[1], at[2], at[3], at[4] != 0};
            [[fallthrough]];
        }
        case 's': case 'p': case 'a': Put(g_session, L"%s\n", line); break;
        }
    }
    fclose(f);
    if (g_session.n) g_session.Push(0);
    return Read::Done;
}
// All windows share the file. One only writes it after a change of its own, and the others then read it again.
static u64 g_saved, g_saved_layout;     // what the file and this window agreed on last
static FILETIME g_saved_time;
static void PutSettings(Arr<wchar_t>& o) {
    int shown = (int)g_side | g_fbar << 1 | g_hidden << 2 | g_info << 3 | g_ignored << 4, closed = (int)!g_open_marks | !g_open_drives << 1 | !g_open_places << 2;
    Put(o, L"t %d\nz %d\nw %d\ni %d\nc %d %d %d\nf %d\n", g_theme, g_scale, (int)g_side_w, (int)g_info_w, (int)g_col_w[1], (int)g_col_w[2], (int)g_col_w[3], shown | closed << 5);
    for (wchar_t* b : g_bookmarks) Put(o, L"b %s\n", b);
    for (wchar_t* x : g_skip) Put(o, L"x %s\n", x);
    PutCustom(o);
    Put(o, L"n %d %d %d\n", g_normal.zoom, g_normal.sort, (int)g_normal.asc | g_normal.grouped << 1);
    for (FolderView& v : g_views) Put(o, L"v %d %d %d %s\n", v.zoom, v.sort, (int)v.asc | v.grouped << 1 | v.below << 2, v.path);
}
static u64 HashText(const Arr<wchar_t>& a) {
    u64 h = 14695981039346656037ull;
    for (int i = 0; i < a.n && a.data[i]; i++) h = (h ^ a.data[i]) * 1099511628211ull;
    return h;
}
static FILETIME SettingsTime() {
    wchar_t p[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (SettingsPath(p)) GetFileAttributesExW(p, GetFileExInfoStandard, &d);
    return d.ftLastWriteTime;
}
static bool SettingsMoved() { FILETIME t = SettingsTime(); return CompareFileTime(&t, &g_saved_time) != 0; }
static void SettingsAgree() {
    Arr<wchar_t> o;
    PutSettings(o);
    g_saved = HashText(o);
    g_saved_layout = HashText(g_session);
    g_saved_time = SettingsTime();
    o.Free();
}
static bool SettingsChanged() {
    Arr<wchar_t> o;
    PutSettings(o);
    bool changed = HashText(o) != g_saved;
    o.Free();
    return changed;
}
static u64 g_first;                     // the layout that a window began with whose settings could not be read
static u64 HashPanes() { Arr<wchar_t> o; PutPanes(o); u64 h = HashText(o); o.Free(); return h; }
static void Reread(Ui& ui) {
    static double again;
    if (ui.time < again) { ui.WakeIn(again - ui.time); return; }
    g_reread = false;
    if (!g_settings_on || (!g_unread && !SettingsMoved())) return;
    if (!g_unread && SettingsChanged()) return;                // ours are newer, and about to be written
    Arr<wchar_t> own = g_session;
    g_session = {};
    Read r = ReadSettings(2);
    bool late = g_unread;
    if (r == Read::Busy) { g_reread = true; again = ui.time + 0.5; ui.WakeIn(0.5); }
    if (r == Read::Missing) { g_unread = false; g_saved = 0; }      // someone deleted it: ours are written again
    if (r != Read::Done) { g_session.Free(); g_session = own; return; }
    g_unread = false;
    if (late && !g_keep_session && g_session.n && HashPanes() == g_first) {     // the tabs that should have been there from the start
        wchar_t* text = _wcsdup(g_session.data);
        for (Pane* p : g_panes) while (p->tabs.n) CloseTab(ui, p, 0);
        g_closed.Clear();
        g_focus = NewPane();
        MakePanes(ui, text);
        PrunePanes(ui);
        free(text);
    }
    if (g_keep_session) own.Free(); else { g_session.Free(); g_session = own; }
    ui.SetTheme((ThemeMode)g_theme);
    ui.SetZoom(g_scale / 100.0f);
    u64 layout = g_saved_layout;
    SettingsAgree();
    if (!g_keep_session) g_saved_layout = layout;
}
static void SaveSettings(int tries) {
    wchar_t p[MAX_PATH], fresh[MAX_PATH + 8];
    FILE* f = nullptr;
    g_save_again = false;
    if (g_unread || !SettingsPath(p)) return;
    if (g_keep_session && SettingsMoved()) {        // the layout is another window's
        if (ReadSettings(tries, true) == Read::Busy) { g_save_again = true; return; }
        g_saved_layout = HashText(g_session);
    }
    Arr<wchar_t> text;
    PutSettings(text);
    bool same = HashText(text) == g_saved && HashText(g_session) == g_saved_layout;
    text.Push(0);
    struct Freed { Arr<wchar_t>& a; ~Freed() { a.Free(); } } freed{text};
    if (same) return;
    // Written next to the old file and then swapped in, so a crash cannot leave half of it.
    swprintf_s(fresh, L"%s.new", p);
    for (int i = 0; !f; i++) {          // another window can be at it
        if (!_wfopen_s(&f, fresh, L"w, ccs=UTF-8") && f) break;
        f = nullptr;
        if (i >= tries) { g_save_again = true; return; }
        Sleep(10);
    }
    fputws(text.data, f);
    if (g_session.n) fputws(g_session.data, f);
    bool bad = ferror(f);
    if (fclose(f) || bad) return;
    bool ok;
    for (int i = 0; !(ok = MoveFileExW(fresh, p, MOVEFILE_REPLACE_EXISTING)) && i < tries; i++) Sleep(10);
    if (ok) { SettingsAgree(); TellWindows(); }
    else g_save_again = true;
}

// ------------------------------------------------- folders from other programs
// Windows starts "dirk --open folder". If a window is open already, that one gets the folder, as a tab. Without a folder, as from
// Win+E, there is always a new window.
static Arr<wchar_t> g_handed;       // paths, each with its null; an empty one only asks for the window
static u32 WindowId() {             // the same for all that use the same settings
    wchar_t p[MAX_PATH];
    return SettingsPath(p) ? (u32)HashName(p) & 0x7fffffff | 1 : 0;
}
static bool AddHanded(Str s) {
    if (s.size() >= kMaxPath || s.find(L'\0') != Str::npos) return false;
    memcpy(g_handed.Grow((int)s.size()), s.data(), s.size() * sizeof(wchar_t));
    g_handed.Push(0);
    return true;                    // opened by the next frame: this can arrive in the middle of one
}
static bool OnHanded(Ui&, Str s) { return AddHanded(s); }
static void OpenHanded(Ui& ui) {
    if (!g_handed.n || ui.AnyOpen() || !g_focus || !g_focus->tabs.n) return;      // a question is answered first
    for (const wchar_t *p = g_handed.data, *end = p + g_handed.n; p < end; p += wcslen(p) + 1) {
        if (!*p) continue;
        CloseTool();
        g_side_keys = false;
        ui.Focus(0);
        bool found = false;
        auto look = [&](Pane* q) {
            for (int i = 0; i < q->tabs.n && !found; i++) if (q->tabs[i]->kind == Kind::Files && !Icmp(q->tabs[i]->path, p)) { q->active = i; g_focus = q; found = true; }
        };
        look(g_focus);
        for (Pane* q : g_panes) if (!found) look(q);
        if (!found) NewTab(ui, g_focus, Kind::Files, p);
    }
    g_handed.Clear();
    ui.Redraw();
}
// What Windows passes on: "D:\" in quotes arrives as D:" since the backslash is taken to belong to the quote.
static bool HandedPath(const wchar_t* arg, wchar_t (&out)[kMaxPath]) {
    wchar_t p[kMaxPath];
    size_t n = wcslen(arg);
    if (!n || n >= kMaxPath - 1) return false;
    wcscpy_s(p, arg);
    if (p[n - 1] == '"') p[n - 1] = '\\';
    DWORD got = GetFullPathNameW(p, kMaxPath, out, nullptr);
    if (!got || got >= kMaxPath) return false;
    while (got > 3 && out[got - 1] == '\\') out[--got] = 0;
    DWORD a = FileAttr(out);
    return a == INVALID_FILE_ATTRIBUTES || a & FILE_ATTRIBUTE_DIRECTORY;       // one that can't be read says so in its tab
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetErrorMode(SEM_FAILCRITICALERRORS);       // an empty card reader is no reason for Windows to open a window
    static const wchar_t* start[2];
    static Kind kind = Kind::Files;
    static bool window;                 // one more, with the tab that StartTab has
    bool plain = false, open = false, at_mouse = false, win_e = false;
    const wchar_t* folder = nullptr;
    int argc = 0, paths = 0, theme = -1;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        bool more = i + 1 < argc;
        if (!wcscmp(argv[i], L"--bench") && more) { wcsncpy_s(g_bench, argv[++i], _TRUNCATE); kind = Kind::Million; plain = true; }
        else if (!wcscmp(argv[i], L"--million")) kind = Kind::Million;
        else if (!wcscmp(argv[i], L"--gallery")) kind = Kind::Gallery;
        else if (!wcscmp(argv[i], L"--plain")) plain = true;            // ignore saved settings and leave them alone
        else if (!wcscmp(argv[i], L"--settings") && more) wcsncpy_s(g_settings, argv[++i], _TRUNCATE);
        else if (!wcscmp(argv[i], L"--window")) window = true;
        else if (!wcscmp(argv[i], L"--at-mouse")) at_mouse = true;
        else if (!wcscmp(argv[i], L"--win-e")) win_e = true;
        else if (!wcscmp(argv[i], L"--open")) { open = true; if (more && argv[i + 1][0] != '-') folder = argv[++i]; }
        else if (!wcscmp(argv[i], L"--theme") && more) theme = Clamp(_wtoi(argv[++i]), 0, (int)ThemeMode::Count - 1);
        else if (argv[i][0] != '-' && paths < 2) start[paths++] = argv[i];
    }
    static HANDLE starting;             // several folders opened at once: the first makes the window, and the others wait for it
    u32 id = plain ? 0 : WindowId();
    WinEFor(id, g_settings);
    if (win_e) return WaitForWinE();
    if (open) {
        wchar_t p[kMaxPath] = L"", name[40];
        if (folder && !HandedPath(folder, p)) p[0] = 0;
        if (id && (starting = CreateMutexW(nullptr, FALSE, Fmt(name, L"dirk-%08x", id).data()))) WaitForSingleObject(starting, 5000);
        if (!folder) window = OpenWindows(id) > 0;     // the first one has the layout of the last time
        else if (HandOver(id, p)) return 0;
        else AddHanded(p);              // to ourselves, for the first frame
        paths = 0;
    }
    Warm();
    FindPlaces();
    if (!g_places.n) return 1;
    if (!plain) g_unread = ReadSettings(100) == Read::Busy;
    g_settings_on = !plain;
    if (!plain) SettingsAgree();
    StartTab();                         // before anything else is started
    g_keep_session = paths || window || kind != Kind::Files;
    if (theme >= 0) g_theme = theme;
    if (!start[0]) start[0] = g_places[0].path;
    if (!start[1]) start[1] = paths ? start[0] : g_places[Min(2, g_places.n - 1)].path;

    AppDesc app;
    app.title = L"Dirk";
    app.width = 1240;
    app.on_post = OnPost;
    app.id = id;
    app.on_handed = OnHanded;
    app.on_tab = OnTab;
    app.place = g_place;
    if (window) {                       // next to the one it came from, and not right on top of another
        int by = 32 * ((Max(OpenWindows(id), 1) - 1) % 8 + 1);
        app.place.x += by;
        app.place.y += by;
        app.place.max = false;
    }
    float zoom = g_scale / 100.0f;
    if (at_mouse) app.at_mouse = {((g_side ? g_side_w : 0) + 70) * zoom, ux::Title / 2 * zoom};       // on its tab
    app.on_told = [](Ui&) { g_reread = true; };
    app.on_drives = [](Ui&) { ReadDrives(true); };
    app.on_render = [](Ui&, u32 format) { ClipboardRender(format, [](Arr<wchar_t>& paths) { return Fetch(*g_ui, paths); }); };
    app.on_activate = [](Ui& ui) {
        ReadDrives(false);
        g_win_e = HasWinE();
        g_reread = true;
        for (Pane* p : g_panes) for (Tab* t : p->tabs) if (t->kind == Kind::Files && IsLoose(t->path)) t->changed_at = ui.time - 1;     // these are not watched
        if (g_panes.n) WatchFolders(true);      // git only reports what happens at the top of its own folder
    };
    app.on_start = [](Ui& ui) {
        g_ui = &ui;
        ReadDrives(true);
        if (g_settings_on) { RepairStandard(); RepairWinE(); }
        g_win_e = HasWinE();
        g_standard = IsStandard();
        TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE, void*) { CleanTemp(false); }, nullptr, nullptr);
        ui.SetTheme((ThemeMode)g_theme);
        ui.SetZoom(g_scale / 100.0f);
        g_focus = NewPane();
        if (kind != Kind::Files) NewTab(ui, g_focus, kind, nullptr);
        else if (window) { if (!AddTab(ui, g_focus, StartTab())) NewTab(ui, g_focus, Kind::Files, start[0]); }
        else if (g_session.n && !g_keep_session) {
            wchar_t* text = _wcsdup(g_session.data);
            MakePanes(ui, text);
            free(text);
        }
        else {
            NewTab(ui, g_focus, Kind::Files, start[0]);
            NewTab(ui, NewPane(), Kind::Files, start[1]);
        }
        g_first = HashPanes();
        if (g_unread) ui.Toast(L"Another program is using the file with Dirk's settings. They are back once it is done", icon::Info);
#ifndef _M_ARM64
        // Windows shows 32-bit programs other files in System32, and a menu without the 64-bit extensions. On ARM it has to translate this one.
        USHORT process, machine = 0;
        IsWow64Process2(GetCurrentProcess(), &process, &machine);
        if (machine == IMAGE_FILE_MACHINE_ARM64) ui.Toast(L"This PC has an ARM processor. dirk-arm64.exe is faster on it", icon::Info);
#ifndef _WIN64
        if (machine == IMAGE_FILE_MACHINE_AMD64) ui.Toast(L"This is the 32-bit version. The 64-bit one works better on this PC", icon::Info);
#endif
#endif
    };
    app.frame = [](Ui& ui) {
        static bool shown;
        if (!shown) shown = true;
        else if (starting) { ReleaseMutex(starting); CloseHandle(starting); starting = nullptr; }     // the window can be found now
        if (g_reread) Reread(ui);
        TakeTabs(ui);
        OpenHanded(ui);
        Frame(ui);
        if (starting) ui.Redraw();
        g_theme = (int)ui.GetTheme();
        g_scale = (int)(ui.GetZoom() * 100 + 0.5f);
        if (g_focus && g_focus->tabs.n) {
            WatchSession(ui);
            wchar_t title[160];
            ui.WindowTitle(Fmt(title, L"%s - Dirk", Cur().title));
        }
    };
    int code = Run(app);
    if (!g_keep_session && g_focus && g_focus->tabs.n) { g_session.Clear(); PutLayout(*g_ui, g_session); g_session.Push(0); }
    if (!plain) SaveSettings(100);
    FinishOps();
    CleanTemp(true);
    return code;
}
