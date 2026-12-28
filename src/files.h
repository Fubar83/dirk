// The demo's backend. Everything that touches a disk or the shell runs off the UI thread and posts a Msg back.
#pragma once
#include "haft.h"

constexpr int kMaxPath = 1024;
constexpr unsigned long kAway = 0x1000 | 0x40000 | 0x400000;       // attributes that say that only the name is here, and reading fetches the rest: OFFLINE, RECALL_ON_OPEN, RECALL_ON_DATA_ACCESS
constexpr int kClouds = 12;

enum class MsgKind : haft::u8 { Listing, Changed, Image, Preview, Done, Size, Search, Drives, Eject, Sync, Space, Git, Packed, DriveSpace, Signed, Run };
struct Msg { MsgKind kind; };

struct Entry {
    haft::u32 name;       // offset into Listing::names
    haft::u16 tail;       // where the name proper starts, after any relative path
    haft::u16 len, ext;   // ext: offset of the extension within the name, or len
    bool dir, hidden, marked;
    bool was;           // marked when the box over the thumbnails was begun
    bool special;       // the folder has its own icon (desktop.ini)
    bool ignored;       // by git
    bool link;          // a junction or symbolic link to a folder
    bool cloud;         // reading it would download it
    bool vague;         // the size is not known, as for some packed files
    enum : haft::u8 { NoSize, Sizing, Sized, Partial } sized;     // folders only; Partial = some of it was not readable
    haft::u8 rank;        // how well it fits the filter; lower is better
    haft::u64 size, time;
    haft::u8 git;         // a GitState; GitUnknown while searching
    haft::u32 group;      // copies of the same file, in a list of duplicates
};

enum class NetList : haft::u8 { No, Computers, Shares };
struct Listing : Msg {
    haft::u32 tab, gen;
    wchar_t path[kMaxPath];
    haft::Arr<Entry> items;
    haft::Arr<wchar_t> names;
    unsigned long error;
    bool file;          // it failed since the path leads to a file
    float ms;
    bool flat, truncated;
    bool skip_ignored;  // do not read ignored folders when flattening
    int ignored;        // left out of the last view because git ignores them
    bool search;        // the results of a search; then flat is set as well
    bool skipped;       // that search left out what git ignores
    bool bin;           // the Recycle Bin: names are the paths things had, and times when they were deleted
    haft::Arr<haft::u32> real;      // for each item there, where in names its present path starts, ending with a null
    bool dupes;         // files with the same content; then flat is set as well
    bool archive;       // the path leads into an archive, or to one
    bool direct;        // there: any file can be had without unpacking others before it
    int at;             // there: how much of path is the archive. 0 if it doesn't lead into one
    haft::u8 arc;         // there: why it failed, as an ArcError
    haft::Arr<wchar_t> locked;      // there: which archive needs a password
    NetList net;        // what a server shares, or the computers on the network. All of them are folders
    bool more;          // there: still looking, and another list follows
    void* watch;        // change notification handle, owned by the receiver
    haft::Str Name(const Entry& e) const { return {names.data + e.name, e.len}; }
    haft::Str Ext(const Entry& e) const { return Name(e).substr(e.ext); }
};
struct ChangedMsg : Msg { haft::u32 tab; };
struct ImageMsg : Msg { haft::u64 key; int w, h; haft::u32* px; bool dropped; };
struct PreviewMsg : Msg {
    haft::u32 gen;
    bool binary, cut;
    haft::Arr<wchar_t> text;
    haft::Arr<int> lines;     // start of each line, plus one past the end
};
struct SizeMsg : Msg { haft::u32 tab, gen, id; int index; haft::u64 size; bool partial, done, last; float ms; };
struct SearchMsg : Msg {
    haft::u32 tab, gen;
    haft::Arr<Entry> items;       // new matches; names hold paths relative to where the search began
    haft::Arr<wchar_t> names;
    haft::u64 scanned;
    bool done, truncated;
    bool skipped;               // something was left out because git ignores it
    int percent;                // of the reading, when looking for duplicates
    float ms;
};
struct PackedMsg : Msg { haft::u8 arc; wchar_t path[kMaxPath], file[kMaxPath], locked[kMaxPath]; };      // file: a copy of what is in an archive at path
// loose: can be ejected. locked: by BitLocker. net: really a share. off: that Windows remembers, but isn't connected to now
struct DriveInfo { wchar_t letter; bool loose, locked, net, off; wchar_t label[34]; haft::u64 total, free; float used; wchar_t share[260]; };
struct DrivesMsg : Msg { int n, clouds; DriveInfo drives[26]; wchar_t cloud[kClouds][260]; };
struct DriveSpaceMsg : Msg { wchar_t letter; haft::u64 total, free; float used; };       // for one of a network, which may take long to answer
struct SignedMsg : Msg { wchar_t path[kMaxPath]; unsigned long error; bool forgot; };       // forgot: signed in, but Windows won't remember it
struct EjectMsg : Msg { wchar_t letter; bool ok, busy; };
enum class Op : haft::u8 { Copy, Move, Delete, Rename, NewFolder, Restore, Erase, RenameAll, Sync, Pack, Paste };
// How to reverse one finished operation. Reversing it gives another set, which is how redo works.
struct UndoStep {
    enum Kind : haft::u8 { Move, Restore, Recycle, RemoveFolder, MakeFolder } kind;
    wchar_t *from, *to;             // Restore: id or from says where the item is in the Recycle Bin.
    struct _ITEMIDLIST* id;
    bool dir;                       // for a Move: from is a folder
};
struct UndoSet { Op op; int count; int replaced; haft::Arr<UndoStep> steps; };   // replaced: files overwritten for good
enum class Turn : haft::u8 { First, Undo, Redo };
// Why something can't be done as things are. The app asks what to do about it, since Windows' own questions never show up.
enum class Snag : haft::u8 { None, Busy, Rights, NoBin, Other };      // open in a program; only for administrators; the Recycle Bin can't take it
enum class Fix : haft::u8 { Skip, Again, Admin, Forever };             // Forever: delete without the Recycle Bin
struct OpJob;
struct DoneMsg : Msg {
    OpJob* job;             // give it to EndOp, or to AnswerClash if clashes is set, or to AnswerSnag if stuck is
    Op op; Turn turn;
    int count, missing;
    int clashes;            // not done yet: so many names are taken
    int stuck;              // not done yet: this many need an answer, because of
    Snag snag;
    bool erase;             // it was about to be deleted
    long why;               // the error
    wchar_t what[90], who[80];      // one of them, and the program that has it open, if known
    int skipped, forever;   // left out after such a question; deleted for good
    int blocked;            // could not be undone. why is 0 if something else has the name now
    int stale;              // moved, but with the permissions of the old folder
    int kept, gone, lost;   // originals that stayed; sources that disappeared; links that could not be made
    bool inside, here;      // a folder into itself; already in that folder
    long hr;
    bool aborted;
    UndoSet *back, *rest;   // rest: not reversed yet
    haft::u8 arc;           // copying out of an archive failed, as an ArcError; RetryOp tries it again
    bool unpacked;          // all of an archive, into a folder of its own
    int bad, odd;           // files in there that are damaged, or packed in an unknown way
    int unread;             // Pack: files that could not be read, and are not in it
    int unsaved;            // what StartArrival was told
    const wchar_t* locked;  // the archive that needs a password. Lives as long as job
    void* token;
};

// Win+E. A process without a window has to wait for it, and starts at sign-in.
enum class WinE : haft::u8 { Off, On, Half };  // Half: only one of the two, such as until the next sign-in
void WinEFor(haft::u32 id, const wchar_t* settings);      // first: which windows this is about, as for HandOver
int WaitForWinE();                              // is that process, until it is told to stop
WinE HasWinE();
WinE SetWinE(bool on);
void RepairWinE();                              // Dirk was moved: if the file that Windows would start is gone, it is this one from now on

enum SortColumn { SortName, SortDate, SortType, SortSize };

// Whether an earlier version of Dirk was made what Windows opens folders with. Only for this user, in the registry.
bool IsStandard();
bool DropStandard();                            // back to what it was before
void RepairStandard();                          // if the file that Windows would start is gone, folders would not open at all: back to what it was before
bool HasApp(const wchar_t* path);                // whether Windows knows what to open it with
struct AppName { wchar_t name[80]; };
void ListApps(const wchar_t* path, haft::Arr<AppName>& out);          // what it could be opened with, and
bool OpenWith(int app, const wchar_t* path);                        // one of that list
bool TakesFiles(const wchar_t* path);                               // a program or script that files can be dropped on
void PostMsg(Msg* m);                                               // frees the message if the window is gone
void FreeMsg(Msg* m);

void LoadListing(haft::u32 tab, haft::u32 gen, const wchar_t* path, bool flat = false, bool skip_ignored = false);
int NaturalCompare(haft::Str a, haft::Str b);                           // case-insensitive, "file2" < "file10", and letters in the order of the user's language
wchar_t SortLetter(wchar_t c);                                      // the plain letter that c is sorted with, or itself in lower case
// Names, as Windows compares them: whatever the case, and not only for the letters of English.
int Icmp(const wchar_t* a, const wchar_t* b);
// With \\?\ in front, or \\?\UNC\ on the network, so that it can be of any length. slash: ends in a backslash. False if it doesn't fit.
bool LongPath(const wchar_t* path, wchar_t* out, size_t cap, bool slash = false);
size_t TopLength(const wchar_t* p, size_t n);      // how much of such a path, or one without that prefix, is the drive or the share, with the backslash after it
int Nicmp(const wchar_t* a, const wchar_t* b, size_t n);
haft::u32 FileAttr(const wchar_t* path);                            // GetFileAttributesW for a path of any length
// Times as a clock here showed them then. Summer time in the other half of the year counts.
haft::u64 ToLocal(haft::u64 utc);
haft::u64 ToUtc(haft::u64 local);
haft::u64 LocalShift(haft::u64 utc);                                // what ToLocal adds, remembered. Only for the thread of the window
struct _WIN32_FIND_DATAW;
Entry MakeEntry(const _WIN32_FIND_DATAW& d, int prefix, int len);   // without Entry::name

// What the filter and the search understand. All of it has to hold, in any order:
//   word  "two words"  jpg|png  *.txt  src\main    in the name; other words may be in a folder's name instead
//   !word                                          not in the name
//   >10mb  <1kb                                    size
//   :image :video :audio :document :code :archive :program :folder :file    kind
//   :changed                                       git sees a change; not known yet while searching
//   :today :week :month :year                      modified since
struct Query {
    struct Term { haft::u16 at, len; haft::u8 group; bool exclude, wild, path, exact, dir; };     // terms in one group are alternatives
    wchar_t text[160];
    Term terms[24];
    int n;
    haft::u32 words;                  // one bit per group
    haft::u32 kinds, not_kinds;
    haft::u64 min_size, max_size, since;
    haft::Str Text(const Term& t) const { return {text + t.at, t.len}; }
    bool Empty() const { return !n && !kinds && !not_kinds && !min_size && max_size == ~0ull && !since; }
};
Query ParseQuery(haft::Str s);
haft::u32 MatchFolder(const Query& q, haft::Str folder);                // the words found in it
int MatchItem(const Query& q, const Entry& e, haft::Str full, size_t name_at, haft::u32 folder, bool fuzzy = false);    // rank, or -1
haft::u64 MatchMarks(const Query& q, haft::Str name);                   // characters to highlight
bool Narrows(const Query& q, const Query& base);
bool WantsGit(const Query& q);
bool Wild(haft::Str pattern, haft::Str s);
bool WildPath(haft::Str pattern, haft::Str path);

// Git's ignore rules. Paths are absolute and folders end in a backslash. A set owns all the rules made from it and may
// be used from several threads.
struct IgnoreSet;
struct Rules;                                   // null: nothing is ignored
enum class Ignore : haft::u8 { No, Yes, Tracked };        // Tracked: a pattern fits, but git tracks it or something in it
IgnoreSet* NewIgnores();
void FreeIgnores(IgnoreSet* s);
const Rules* RulesAbove(IgnoreSet* s, haft::Str dir);     // in force where dir is, before looking into dir
const Rules* EnterFolder(IgnoreSet* s, const Rules* up, haft::Str dir, bool has_git, bool has_gitignore);
const Rules* EnterIgnored(IgnoreSet* s, const Rules* up);       // for a folder that came back as Tracked
Ignore Ignored(const Rules* r, haft::Str path, size_t name_at, bool dir);

// The .git folder of the working tree at top, and the one with what all its worktrees share. No slash at the end.
bool GitFolders(const wchar_t* top, wchar_t (&git)[kMaxPath], wchar_t (&common)[kMaxPath]);

// Searches everything below path, posting SearchMsgs until one says done.
struct SearchJob;
SearchJob* StartSearch(haft::u32 tab, haft::u32 gen, const wchar_t* path, const Query& q, bool hidden, bool ignored);
void EndSearch(SearchJob* s);
// The same, for files with equal content. The matches come all at once at the end, with those that take the most space first.
SearchJob* StartDupes(haft::u32 tab, haft::u32 gen, const wchar_t* path, bool hidden, bool ignored);

void BuildView(Listing& l, const Query& q, bool hidden, bool ignored, SortColumn col, bool asc, haft::Arr<int>& view);

// Adds up whole folder trees on several threads. Items are indices of folders in l. Posts a SizeMsg carrying id for
// each of them, and remembers the total of every folder below them, which FillSizes then puts into any listing.
struct SizeBatch;
SizeBatch* StartSizes(const Listing& l, const haft::Arr<int>& items, haft::u32 id);
void EndSizes(SizeBatch* b);                    // cancels it if it is still running
void FillSizes(Listing& l, bool running);       // running: folders without a total yet are still being added up

// Compares two folders and everything below them. Links, and what is both hidden and a system file, are left out.
struct SyncRow {
    haft::u32 name;       // the path relative to both folders, in SyncMsg::names, ending with a null
    int len;
    bool dir;           // everything in it, too
    enum State : haft::u8 { LeftOnly, RightOnly, LeftNewer, RightNewer, Differ, Mismatch } state;     // Differ: from the same moment; Mismatch: a file and a folder
    enum Act : haft::u8 { Skip, ToRight, ToLeft, Remove } act;
    haft::u64 size[2], time[2];
};
struct SyncMsg : Msg {
    haft::u32 id;
    bool done, failed;                  // failed: one of the folders can't be read at all
    int same, links, unread;            // equal files; links left out; folders left out because they could not be read
    haft::u64 scanned;
    haft::Arr<SyncRow> rows;
    haft::Arr<wchar_t> names;
    haft::Str Name(const SyncRow& r) const { return {names.data + r.name, (size_t)r.len}; }
};
struct SyncJob;
SyncJob* StartSync(haft::u32 id, const wchar_t* left, const wchar_t* right);      // posts SyncMsgs until one says done
void EndSync(SyncJob* s);
enum class SyncMode : haft::u8 { Both, UpdateRight, MirrorRight, UpdateLeft, MirrorLeft };
void PlanSync(SyncMsg& m, SyncMode mode);       // sets what to do with each row

// Adds up everything below a folder for the view of the disk space. The children of a node are next to each other.
struct SpaceNode {
    haft::u32 name, up, first, count;     // the first node is the folder itself
    haft::u16 len;
    bool dir, unread, gone;
    haft::u32 files;
    haft::u64 size;
};
struct SpaceMsg : Msg {
    haft::u32 id;
    bool done, failed;
    int unread;                         // folders that could not be read to the end
    haft::u64 scanned, bytes;
    haft::Arr<SpaceNode> nodes;
    haft::Arr<wchar_t> names;
    haft::Arr<haft::u32> order;             // from first on: the children, the largest first
    haft::Str Name(const SpaceNode& x) const { return {names.data + x.name, x.len}; }
};
struct SpaceJob;
SpaceJob* StartSpace(haft::u32 id, const wchar_t* path);      // posts SpaceMsgs until one says done
void EndSpace(SpaceJob* s);
void LetGoCaches(const wchar_t* path);                   // closes those that keep a folder at or above them from being moved
void KeepCaches(const wchar_t* const* paths, int n);        // lets go of listings that none of these folders is in

// What git thinks of the files. Runs git itself, in the background.
enum GitState : haft::u8 { GitNone, GitModified, GitStaged, GitAdded, GitNew, GitConflict, GitWithin, GitUnknown = 255 };     // Within: a folder with changes below
struct GitItem { haft::u64 key; GitState state; };
struct GitMsg : Msg {
    wchar_t root[kMaxPath], branch[64];
    bool off;                           // git was not asked, or gave no answer
    bool unsafe;                        // because the repository's own settings may start programs
    int ahead, behind, changes, deleted;    // deleted: part of the changes, but in no list
    haft::Arr<GitItem> items;             // sorted by key
};
bool HasGit();                                  // is it installed? If not, nothing about git is shown and nothing counts as ignored
haft::u64 GitKey(haft::u64 h, haft::Str path);        // of a path relative to the root; start with 0
GitState GitLookup(const GitMsg& m, haft::u64 key);
void GitShow(const wchar_t* const* folders, int n, bool again);      // the folders on screen. again: something may have changed

// Folders that OneDrive, Dropbox and the like keep in step with what they store.
int CloudFolders(wchar_t (&out)[kClouds][260]);
long long CloudRoot(const wchar_t* path);           // the number of the one that path is in, or 0
void* CloudCall(const char* name);                  // a function of Windows' own cldapi.dll, or null
// Drives. A loose one is never watched for changes, since that would keep it from being ejected, by us or anyone.
int FixedDrives(DriveInfo (&out)[26]);
void ReadDrives(bool changed);
// The network. \\server is what it shares, and \\ alone are all computers.
inline constexpr wchar_t kNet[] = L"\\\\";
enum class NetWhy : haft::u8 { None, SignIn, Conflict, NoShare, NoNetwork, NoAnswer };
bool IsNet(const wchar_t* path);                                    // one of those two
bool OnNetwork(const wchar_t* path);                                // on a server, also through a drive with a letter
void ForgetNetwork();                                               // which drives those are
NetWhy WhyNet(unsigned long error);                                 // what a Windows error means for a path on a server
bool NetDrive(wchar_t letter, bool there, DriveInfo& d);
unsigned long Reconnect(const wchar_t* path);                       // a drive that Windows remembers. The error, or 0 also if there is nothing to do
void ListNet(Listing* l, void (*post)(Listing*));
void KnowServer(const wchar_t* path);                               // for the list of computers
void SignIn(const wchar_t* path, const wchar_t* user, const wchar_t* word, bool keep);        // to the server that path is on. Answers with a SignedMsg                  // posts a DrivesMsg
bool IsLoose(const wchar_t* path);
void EjectDrive(wchar_t letter);                // posts an EjectMsg

// The Recycle Bin is a folder with this path. Restore and Erase take pairs of paths: the present one, then the original.
constexpr const wchar_t* kBin = L"Recycle Bin";
bool IsBin(const wchar_t* path);
void ListBin(Listing* l);
// Renames, and moves within a drive. Windows opens the folder that receives something for writing each time, and closing it again
// takes longer than the rest. So for many into one folder, this keeps it open: that is more than twice as fast. Zeroed at the start.
struct Slider { wchar_t* dir; void* open; };
bool Slide(Slider& s, const wchar_t* from, const wchar_t* to, unsigned long flags = 0);
void EndSlide(Slider& s);
struct BinRun { Slider to; wchar_t root, folder[kMaxPath]; haft::u64 most; bool cloud, none; };      // zeroed at the start, and EndSlide at the end: the drive, or 0 if it is none of this PC's own, a folder known to be on it, how much may be in the bin, whether that folder is kept in step with an online one, and whether there is no bin
enum class BinEnd : haft::u8 { Done, Windows, Never, Failed };      // Windows: better left to it. Never: too large, or there is no bin. Failed: see GetLastError
BinEnd BinFile(const wchar_t* path, wchar_t (&bin)[kMaxPath], BinRun& run);  // puts a file or folder there
void AskBin(wchar_t drive);                     // finds out in the background how full it is, if that was a while ago
bool BinRecord(const wchar_t* real, wchar_t (&out)[kMaxPath]);      // the file that describes it; false if real is not in the bin

void RequestImage(haft::u64 key, const wchar_t* path, int px, bool thumbnail);      // path: or ? and a name, for the icon that files with such names have; only ? means folders
void LoadPreview(haft::u32 gen, const wchar_t* path);
// paths: null-separated, ending with an empty string. The callee frees it.
// RenameAll takes pairs of paths, old and new. Sync takes threes: "c" to copy, "r" to replace or "d" to delete, then from and to.
// Pack makes the zip file that arg names.
// All of it is done here, see copy.h. Windows only does what takes an administrator, and some files that are kept online.
OpJob* StartOp(HWND__* owner, Op op, haft::Arr<wchar_t> paths, int count, const wchar_t* arg, void* token = nullptr);     // token: handed back in the DoneMsg
// Files that are still being written to a hidden folder: MakeTemp gives one next to where they go, and StartArrival moves them from there.
wchar_t* MakeTemp(const wchar_t* folder, long& err);
void DropTemp(wchar_t* temp);
OpJob* StartArrival(HWND__* owner, wchar_t* temp, const wchar_t* folder, int unsaved);      // unsaved: how many did not get there, for the message
OpJob* StartUndo(HWND__* owner, UndoSet* set, Turn turn);           // takes over set
enum class Clash : haft::u8 { Skip, Replace, Newer, KeepBoth };
void AnswerClash(OpJob* j, Clash how);          // goes on with it; another DoneMsg follows
void AnswerSnag(OpJob* j, Fix how);             // the same
haft::Str Reason(long err, wchar_t (&buf)[200]);      // a Windows error in words
bool IsAdmin();
struct OpState { bool own, scanning, can_stop, stopping; Op op; Turn turn; haft::u64 bytes, total, away; int files, of; float seconds; };    // own: under way, and not waiting for an answer. away: what is still to be fetched from the cloud
OpState GetOp(OpJob* j);
void StopOp(OpJob* j);
void EndOp(OpJob* j);
void RetryOp(OpJob* j);                         // instead of EndOp, if nothing was changed yet; another DoneMsg follows
void FinishOps();                               // the window is gone: waits for copies and moves under way, without asking anything
UndoSet* NewUndo(Op op, int count);
void AddStep(UndoSet* set, UndoStep::Kind kind, const wchar_t* from, const wchar_t* to, _ITEMIDLIST* id = nullptr);     // takes over id
void FreeUndo(UndoSet* set);
void ClipboardClear(HWND__* owner);
// False if another program keeps the clipboard to itself.
bool ClipboardPutFiles(HWND__* owner, const haft::Arr<wchar_t>& paths, bool cut);
// What is in an archive goes there as paths into it, for this program. Others get files, made when they ask for them.
bool ClipboardPutPacked(HWND__* owner, const haft::Arr<wchar_t>& paths);
void ClipboardRender(haft::u32 format, bool (*fetch)(haft::Arr<wchar_t>& paths));      // they are asking
OpJob* StartPaste(HWND__* owner, const wchar_t* folder);           // the text or picture on the clipboard becomes a file there; null if there is none
bool ClipboardGetFiles(HWND__* owner, haft::Arr<wchar_t>& paths, int& count, bool& cut);

// Windows' own right-click menu, with everything other programs add to it. Paths are the items, all in one folder, or
// empty for the menu of the folder itself. What to leave out is a list of ids: "{class id}" for an extension, which is
// then never loaded, or "=verb" for a single entry.
struct MenuExt { wchar_t id[96], name[80], from[64]; bool windows; };
using IdList = haft::Arr<wchar_t*>;
enum class MenuDo : haft::u8 { Nothing, Open, Rename, Delete, Copy, Cut, Paste };      // chosen, but better done by the app
MenuDo ShowShellMenu(HWND__* owner, const wchar_t* folder, const wchar_t* paths, int x, int y, bool dark, const IdList& skip);
void WarmShellMenu(const wchar_t* folder, const IdList& skip);      // loads extensions in the background, once
void ListMenuExts(const wchar_t* folder, const wchar_t* item, haft::Arr<MenuExt>& out);

// The user's own commands: a line such as: code {folder}. {file} is the item under the cursor and {name} only its name, {files} all
// that are marked, {folder} what is shown and {other} what the other pane shows.
constexpr int kRunName = 60, kRunLine = 800;
enum class RunHow : haft::u8 { Normal, Hidden, Admin };
enum class RunError : haft::u8 { None, NoItem, NoOther, Long, NotFound };
struct RunWith { const wchar_t *folder, *file, *files, *other; };       // files: each ends in a 0, and one more after the last
struct RunJob { wchar_t line[kRunLine], name[kRunName], folder[kMaxPath], file[kMaxPath], other[kMaxPath]; haft::Arr<wchar_t> files; HWND__* window; RunHow how; int gen; };
struct RunMsg : Msg { int gen; RunError err; bool folder; unsigned long code; wchar_t name[kRunName], program[kMaxPath], args[kMaxPath]; };  // folder: program is one, to be shown
bool HasMark(const wchar_t* line, bool items);                      // any of these, or only those for items
RunError FillRun(const wchar_t* line, const RunWith& w, wchar_t (&program)[kMaxPath], haft::Arr<wchar_t>& args);
// Looks where programs are installed, never in the folder shown (here) unless the name says so.
bool FindProgram(const wchar_t* name, const wchar_t* here, wchar_t (&out)[kMaxPath]);
bool InPath(const wchar_t* name, wchar_t (&out)[kMaxPath], bool network);       // network: also in folders on servers, which may take long
void StartRun(RunJob* j);                       // in the background, and answers with a RunMsg. Takes over j. With a gen it only says what would run

haft::Str FormatSize(haft::u64 bytes, wchar_t (&buf)[32]);
haft::Str FormatTime(haft::u64 filetime, wchar_t (&buf)[32]);
haft::Str FormatCount(haft::u64 n, wchar_t (&buf)[32]);
