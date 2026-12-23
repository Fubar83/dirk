// Archives as folders. A path may go on inside an archive: C:\a.zip\sub\b.txt, or C:\a.zip\inner.7z\c.txt.
// Zip files are read here. For everything else Windows has a library of its own, archiveint.dll, which is libarchive.
// It has no passwords for 7z; seven.cpp takes that layer off first.
#pragma once
#include "files.h"

enum class ArcError : haft::u8 {
    None, Missing, NotOne, Password, Wrong,     // NotOne: not an archive, or one that nothing here can read. Password: needs one. Wrong: it needs another one
    NoCrypt,                                    // has a password, in a format where that is not supported
    Damaged, Odd,                               // Odd: packed in an unknown way
    Stopped, Full, Write,                       // Full: the drive it goes to. Write: that can't be written to
    Fixed, Taken, Changed, Busy, Empty          // for changes. Fixed: only zip files can be changed. Taken: the name. Changed: by someone else. Busy: in use, or write protected
};

bool IsArchive(haft::Str name, bool any = false);     // by its extension. any: also files that are archives underneath, such as docx and jar
int ArchiveAt(const wchar_t* path);             // how much of path names an archive on disk, or 0
inline bool InArchive(const wchar_t* path) { int n = ArchiveAt(path); return n && path[n] == '\\' && path[n + 1]; }      // something in one, not the archive itself
void ListArchive(Listing* l);
void SetPassword(const wchar_t* archive, const wchar_t* word);      // kept until the program ends; null forgets it. archive: as in locked, below

struct Unpacking {
    volatile long* stop;
    volatile long long *bytes, *total, *files, *of;
    int bad, odd, links, gone;                  // files left out: damaged, packed in an unknown way; links, which are never made; paths that lead nowhere
    wchar_t locked[kMaxPath];                   // the archive that wants a password
};
// Writes files and folders of one archive into dir, which has to exist. outs receives where each path went, null-separated;
// some are in folders of their own below dir, since names can be the same. A path ending in \* stands for all of it.
// If it fails, dir may hold a part of them.
ArcError Unpack(const wchar_t* paths, const wchar_t* dir, Unpacking& u, haft::Arr<wchar_t>& outs);
ArcError ReadPacked(const wchar_t* path, haft::u8* to, haft::u32 cap, haft::u32& got, haft::u64& size);     // the start of a file
ArcError UnpackTemp(const wchar_t* path, wchar_t (&out)[kMaxPath], wchar_t (&locked)[kMaxPath]);     // one file, to a folder that goes when the program ends
ArcError UnpackTemp(const wchar_t* paths, haft::Arr<wchar_t>& outs, wchar_t (&locked)[kMaxPath]);     // the same for any number of files and folders
void FetchPacked(const wchar_t* path);           // the same for one file, in the background. Posts a PackedMsg
haft::u64 PackedSize(const wchar_t* paths, wchar_t (&locked)[kMaxPath], int& files);        // once unpacked. locked: set if a password is missing

// Changes to zip files. Each is finished or did not happen; until then the zip stays as it was.
struct Packing {
    volatile long *stop, *scanning;
    volatile long long *bytes, *total, *files, *of;
    Clash how;                                  // for names that are taken
    int clashes, skipped;                       // how many are; how many of those stayed out
    int unread, links, gone;                    // left out: what could not be read; links; paths that lead nowhere
    bool changed;
    wchar_t locked[kMaxPath], undo[kMaxPath];   // undo: a file for ReverseZip, or empty if there was no room for one
};
ArcError MakeZip(const wchar_t* paths, const wchar_t* zip, Packing& p);     // with the password set for it, if there is one
ArcError AddToZip(const wchar_t* paths, const wchar_t* folder, bool ask, Packing& p);      // folder: the zip or a folder in it. ask: do nothing if there are clashes
ArcError DeleteFromZip(const wchar_t* paths, Packing& p);
ArcError RenameInZip(const wchar_t* path, const wchar_t* name, Packing& p);
ArcError FolderInZip(const wchar_t* path, Packing& p);
ArcError ReverseZip(const wchar_t* zip, const wchar_t* undo, Packing& p);
void CleanTemp(bool end);                       // what this program unpacked for others, or at the start, what earlier ones left behind

struct Bytes {
    haft::u64 size = 0;
    virtual haft::u32 Read(haft::u64 at, void* to, haft::u32 n) = 0;      // fewer only at the end or after an error
    virtual void Close() = 0;
};
// A 7z archive without its encryption. file is still needed for as long as the result is; null if there is no encryption.
// word may be null: then the names can be read if they are not encrypted, but no contents. For one thread.
Bytes* OpenSeven(Bytes* file, const wchar_t* word, ArcError& err);
bool DecodeSeven(Bytes* packed, haft::Arr<haft::u8>& out, haft::u64 max);     // the only file of a plain archive, through Windows' library
haft::u32 Crc(haft::u32 crc, const void* data, size_t n);
