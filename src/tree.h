// Folder listings kept in memory, so that looking through the same tree again hardly touches the disk.
#pragma once
#include "files.h"
#include <windows.h>

// The tree below one folder. Windows reports what changes in it, and what has changed is read again when it is needed.
struct Cache;
Cache* OpenCache(const wchar_t* root);      // \\?\ and a slash at the end. Null if this place can't be watched. May take a while
void CloseCache(Cache* c);

struct CachedList { volatile LONG refs; int size; };        // followed by the records
struct FolderReader {
    Cache* cache;
    CachedList* list;           // read from here if set
    int at;
    HANDLE find;
    WIN32_FIND_DATAW ahead;     // what opening it returned
    haft::Arr<haft::u8> record;
    haft::u64 key, token;
    bool first, ok;             // ok: read to the end without an error
};
bool OpenFolder(FolderReader& r, Cache* cache, const wchar_t* dir);        // like the root; cache may be null
bool NextItem(FolderReader& r, WIN32_FIND_DATAW& d);        // without . and ..
void CloseFolder(FolderReader& r);                          // remembers the folder if it was read to the end
