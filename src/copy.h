// Copies, moves and deletes files itself, on several threads. Links are copied as links, and those that point into what is
// being copied point into the copy afterwards. Names that are taken and files that need an answer are collected, for the
// caller to deal with.
#pragma once
#include "files.h"

struct CopyTask {
    enum Kind : haft::u8 { File, Folder, Link, Relink, Fetch } kind;      // Fetch: from is only kept online, and has to be here before what it is in can move
    bool folder;            // Link: to a folder
    bool replace;           // whatever has the name goes
    bool fresh;             // inside a folder that this run created
    int unit;               // index into Copier::units, or -1
    haft::u64 size, time;
    wchar_t *from, *to;     // to: null if it is to be deleted
    Snag snag;              // once it has failed
    long err;
    bool away;              // a file that is only kept online
};
struct CopyRoot { wchar_t *from, *real, *to; };                 // real: from without links on the way
// Something new at the destination; its source goes once all of it is there. Or, if later is set, something that moves once all of it has been fetched.
struct CopyUnit { wchar_t *from, *to; volatile long failed; bool later; CopyTask t; };

struct CopySwap { CopyTask t; wchar_t* fresh; bool slid; };     // fresh: the new one, complete, next to what it replaces. slid: it is the original itself, on the same drive
struct Binned { const wchar_t* path; _ITEMIDLIST* id; wchar_t* bin; bool no; };        // where it is in the Recycle Bin, or null. id only if Windows put it there. no: it can't go there

// Two folders that something moves between, the last ones that were looked at. give: null if both give the same permissions.
// out: the first one is kept in step with the cloud, and the other is not, or with another.
struct Heir { wchar_t *from, *to; void* give; bool out; };

struct Copier {
    UndoSet* set;                   // receives the steps that reverse it
    bool move;
    volatile long stop;             // set from any thread to cancel
    volatile long long bytes, total, files, of;
    volatile long long away;        // bytes that still have to come from the cloud, as part of the total
    volatile long scanning;         // folders not listed yet
    haft::Arr<CopyTask> clash;        // the name is taken
    haft::Arr<CopyTask> failed;       // could not be done as things are
    int kept;                       // could not be moved completely, so the originals are still there
    int gone, lost;                 // sources that disappeared; links that could not be made
    int here;                       // already where they should go
    int stale;                      // moved, but what may open them could not be changed to what the new folder says
    int passed;                     // names that were taken, and were left as they are
    bool inside, crossed;           // a folder into itself; some of the move was to another drive
    long hr;                        // why everything stopped, such as a full disk
    void (*recycle)(Binned* list, int n);     // puts files into the Recycle Bin. Where that can't be done they may go for good, or stay
    volatile long swapping;         // that is going on, and can't be stopped

    // Internal
    haft::Arr<CopyTask> folders, work;
    haft::Arr<CopyRoot> roots;
    haft::Arr<CopyUnit> units;
    haft::Arr<CopySwap> swaps;
    haft::Arr<wchar_t*> emptied;      // folders that were merged into others, innermost first
    int active, listing, threads;
    Slider slide;
    Heir heir;
    void *lock, *more;              // SRWLOCK, CONDITION_VARIABLE
};

void AddCopy(Copier& c, const wchar_t* from, const wchar_t* to);    // for a move, does it at once if a change of name is enough
void RunCopy(Copier& c);
void ResolveCopy(Copier& c, Clash how);
void AddRelink(Copier& c, const wchar_t* was, const wchar_t* now);  // repairs links into a folder that has moved
void RelinkRenamed(Copier& c, const UndoSet& set);                  // the same for moves that build on each other
int ThreadsFor(const wchar_t* path, int most = 8);      // how many make sense: one for a hard disk
void RenamePairs(Copier& c, const wchar_t* paths);         // pairs of the old and the new path, within one folder each
bool Leaves(Copier& c, const wchar_t* from, const wchar_t* to);     // whether a move goes out of a cloud folder. Then it has to go through AddCopy
void Adopt(Copier& c, const wchar_t* from, const wchar_t* to);      // after a change of name from one folder to another: the permissions follow
void AddAgain(Copier& c, CopyTask t);    // one that had failed. Takes over its paths
void Unable(Copier& c, const wchar_t* path, Snag why, long err);      // could not be deleted
void FreeTask(CopyTask& t);
// Everything below a path that starts with \\?\, never following a link. False if something could not be deleted.
// give: the security descriptor of the folder it is in now, which its permissions should come from.
struct TreeWork { bool erase; volatile long* stop; volatile long long *files, *bytes; const void* give = nullptr; };      // all but erase may be null
bool WalkTree(const wchar_t* path, const TreeWork& w);
bool EraseTree(const wchar_t* path);     // deletes for good
wchar_t* Long(const wchar_t* path);      // with \\?\ in front, and
wchar_t* Plain(const wchar_t* path);     // without. Free what they return
int CountLinks(const wchar_t* folder);
void FreeCopy(Copier& c);
bool UniqueName(const wchar_t* path, bool copy, wchar_t (&out)[kMaxPath]);     // "a - Copy.txt" or "a (2).txt"
