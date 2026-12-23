# flint

A small, fast, immediate-mode UI library for native Windows apps, in C++20.
Direct3D 11 draws everything in one instanced draw call, DirectWrite rasterises glyphs into an atlas,
and nothing is drawn while nothing changes. No dependencies beyond Windows itself.

## Build

```powershell
cmake -S . -B build
cmake --build build --config Release
.\build\Release\flint_demo.exe
```

`build-all.cmd` builds `dist\flint-x64.exe` and `dist\flint-x86.exe`. Each is a single file that needs nothing installed. Use the 64-bit one on
64-bit Windows: there, Windows shows a 32-bit program other files in `System32` and leaves 64-bit extensions out of its menu. The app says so if
you start the wrong one.

Runs on Windows 10 version 1703 and later.

Needs Visual Studio 2022 and a Windows 10/11 SDK. Mica needs Windows 11 22H2 or later; elsewhere the window is opaque.

## A minimal app

```cpp
#include "flint.h"
using namespace fl;

int __stdcall wWinMain(struct HINSTANCE__*, struct HINSTANCE__*, wchar_t*, int) {
    AppDesc app;
    app.title = L"Hello";
    app.frame = [](Ui& ui) {
        Rect r = ui.window;
        ui.Fill(r, ui.theme.window);
        Rect bar = r.CutTop(40);            // layout: cut pieces off a rectangle
        ui.CaptionArea(bar);
        ui.CaptionButtons(bar);
        if (ui.Button(r.Center(120, 34), L"Close", ButtonKind::Primary)) ui.Quit();
    };
    return Run(app);
}
```

Release builds start at `src/entry.cpp` instead of the C runtime's startup code, so `main` and functions registered
with `atexit` are not run. Global constructors are.

## The demo: a two-pane file manager

```
flint_demo.exe [folder] [folder] [--theme 0-4] [--plain] [--million] [--gallery] [--bench results.txt]
```

`--plain` neither reads nor writes the settings in `%LOCALAPPDATA%\flint\demo.txt`; `--settings <file>` uses another file. `--bench` scrolls the
million-row table and records CPU time per frame.

Everything is on the keyboard. F1 lists and searches every command. Operations act on the marked items, or on the item
under the cursor if nothing is marked.

| Keys | |
|---|---|
| type | Filter the folder; Up or Down goes on to the list. Ctrl+F, F3, or the Subfolders button, extends it to everything below |
| Ctrl+Shift+F | Search subfolders |
| Left, Right | Up, and into a folder. Going up remembers the way back down, over any number of levels |
| Ctrl+Right, Ctrl+Left | Copy to the right or left pane |
| Ctrl+Shift+Right, Ctrl+Shift+Left | Move to the right or left pane |
| Tab, Ctrl+U, Ctrl+Shift+E | Switch pane (also F6), swap panes, show this folder in the other pane |
| Ctrl+Z, Ctrl+Y | Undo and redo copying, moving, renaming, deleting and new folders |
| F10, Shift+F10 | Quick menu, Windows' own menu. With the mouse: right-click, Shift+right-click |
| F2, F5, Del | Rename, refresh (also Ctrl+R), delete to the Recycle Bin |
| Ctrl+Shift+N, Ctrl+E, Alt+P | New folder, edit, inspector |
| Space, Ctrl+A, Ctrl+Shift+A, Num + | Mark, mark all, invert, mark by pattern |
| Ctrl+M, Ctrl+Shift+M | Mark what is new or changed compared with the other pane; sync the two panes |
| Ctrl+Shift+R, or F2 with several marked | Rename them together |
| Ctrl+Shift+D | Find duplicates in this folder and below |
| Ctrl+Shift+U | Show what takes up space here |
| Ctrl+Shift+S | Add up folder sizes: the marked folders, or all of them |
| Alt+1, Alt+2, Alt+3 | Into the sidebar: bookmarks, drives, places. Up and Down choose, Enter opens, Esc or Tab goes back. Keys that act on files do nothing there |
| Ctrl+P, Ctrl+L | Go to a folder, edit the path (also F4, Alt+D) |
| Ctrl+T, Ctrl+W, Ctrl+Shift+T, Ctrl+Tab | New, close, reopen, next tab |
| Ctrl+\\, Ctrl+Shift+W | Open a second pane, close this one |
| Ctrl+G, Alt+G | Flatten subfolders, thumbnails |
| Ctrl+H, Ctrl+I | Show hidden files, show files ignored by git |
| Ctrl+Up, Ctrl+Down, Ctrl +, Ctrl - | Item size, interface size |

Filtering and searching understand the same things. All of them have to hold, in any order:

| Type | To find |
|---|---|
| `report 2026` | Names with both words. In a search, a parent folder's name may supply some of them, but not all |
| `"two words"`, `jpg\|png` | An exact phrase, either of two words |
| `=readme.md`, `="my file.txt"`, `=src\main.cpp` | Exactly that name, extension included, in any case. With a path, the folder has to match too |
| `*.txt`, `img?.jpg`, `src\main` | Wildcards for the whole name, part of a path |
| `bin\` | Folders with exactly that name |
| `src\*\bin`, `src\**\bin` | With a slash, wildcards go folder by folder, starting anywhere: `*` is one folder, `**` any number, also none |
| `!old`, `!:image` | Anything but |
| `>10mb`, `<1.5k` | Files by size. A bare number means MB |
| `:image` `:video` `:audio` `:document` `:code` `:archive` `:program` `:folder` `:file` | By kind; two letters are enough |
| `:today` `:week` `:month` `:year` | Changed since midnight, or in the last 7, 31 or 365 days |
| `:changed` | What git sees as changed, new or in conflict |

Sorted by name, the best fits come first: the whole name, then its start, the start of a word, and the rest. If nothing
in a folder fits, names with the same letters in order are shown (`rdm` for readme). A search shows matches as they
are found, and stops after about 20,000. It looks at names, not inside files, and
skips hidden folders unless Ctrl+H is on.

The first search below a folder reads the disk and keeps what it read in memory, so the next ones there take a fraction of
the time. Windows reports every change, and only folders that changed are read again. Nothing is written to disk. The
listings go when no tab is inside that folder any more, after ten minutes without use, and stop growing at 192 MB. Network and
removable drives are read every time.

Files that git ignores are left out of lists, flattened folders and searches, and the footer says how many. Ctrl+I shows
them, dimmed. The rules are git's own: `.gitignore` at every level, `.git/info/exclude` and your global excludes file,
and tracked files always show. `.git` itself counts as ignored. A folder that is ignored as a whole shows everything once you open it. A list notices
changes in its own folder; after editing a `.gitignore` further up, reload with F5. Folder sizes and file operations on a
folder include what is ignored.

**Git status** shows next to names: `M` changed (green once staged), `A` added, `?` new, `!` in conflict, and a dot on folders with
changes inside. The branch is next to the path, with how many commits it is ahead or behind; click it to list all changed
files. Deleted files are only counted. It comes from the `git` you have installed, run in the background, and is read again when a listing changes, after
a commit, and when you come back to the window. An edit deeper down shows then, or with F5. Opening a folder never runs programs that a repository brings along: if its
own settings define filters (Git LFS set up for one repository does), include other files or point to a server, only the branch is shown.
Network drives are left out. Without git installed, nothing about git is shown, and no files are hidden for being ignored. It is looked for once, at the start.

There are one or two panes, side by side. Copying and moving across starts at once, since it can be undone; the only question
is about names that are already taken. With a single pane it asks for a folder. "Copy to a folder" and "Move to a folder" in the
command list always do.

Drives come and go in the sidebar by themselves. Those that can be taken out have an eject button, which lets go of everything
this app has open there first. They are not watched for changes, since that would keep other programs from ejecting them; they
are read again when you come back to the window, or with F5. A mounted disc image is detached.

The Recycle Bin is a place like any other: it lists what was deleted, latest first, with the folder it came from, and can be
filtered, sorted and marked. Enter restores, Del deletes for good after asking, and the button at the top right empties it. Only bins
on fixed drives are shown.

**Renaming several items** shows each new name before anything happens. `*` stands for the old name, `##` for a number and
`{date}` for the day the file was changed. Names may swap places. It only starts when every name can be used.

**Finding duplicates** compares content, not names. Only files of equal size are read. The list keeps sets together, the most
wasteful first, and "Mark extras" marks all but the oldest of each. Hard links to one file do not count as copies, and
empty files and files that are only online are left out.

**Sync** compares the folders in the two panes with everything below, and lists what would happen before it does it. Each
row can be changed with Left, Right, Space and Del. "Both ways" and "Update" never delete; "Mirror" does, to the Recycle Bin
and only after all copying went well. Replaced files can't be brought back, so it asks first. Links are left out, and so is
any folder that can't be read, which is never taken for an empty one.

**Disk space** adds up a folder and shows it as a list, largest first, and as a map in which every file has the area it takes.
Right or Enter goes into a folder, Left goes up, Ctrl+Enter shows the item in the file list, Del moves it to the Recycle Bin after
asking, F5 counts again. It uses file sizes, not what they occupy on disk: links and files that are only online are left out, hard links count
every time. Folders that could not be read are counted at the bottom.

Undo covers the last 50 operations until the app closes. Undoing a copy moves the copies to the Recycle Bin. Files that were
replaced by a copy or move cannot be brought back.

Copies and moves are done by the app itself: several files at a time on an SSD or a network, one at a time on a hard disk. Counting
goes on while the copying has already begun. Anything that takes longer than half a second shows a bar with a stop button. Names
that are already taken do not hold up the rest; there is one question about all of them at the end. A move to another drive
deletes the originals only once everything has arrived, and stopping it leaves them as they were. Files that are in use or need
more rights are handed to Windows, which can ask; deleting and renaming go through Windows as well. Closing the window does
not break off a copy: the program stays in the background until it is done, and skips names that are taken.

Junctions and symbolic links are copied as links. Those that point into the folder being copied, moved or renamed point to its new
place afterwards, so a project with a `node_modules` made by pnpm keeps working. Copying a link you have selected yourself gives
what it leads to. Drives without links, such as most USB sticks, cannot take them, and the app then says how many are missing.

Files can be dragged to and from other programs. As in Explorer, a drop from outside moves within a drive and copies to another
one; Ctrl copies and Shift moves. A plain drag inside the window, or one with the right button, asks first. Holding files
over a tab opens it, and near the top or bottom of a list scrolls. Things that are no files yet, such as mail attachments, are
handed to Windows, and those cannot be undone here.

The Windows menu has everything other programs add to it. Right-clicking empty space opens the one for the folder, with New.
It works on items from one folder at a time. Copy, cut, rename and delete go through this app, so they can be undone; what other
entries do cannot. "Choose what the Windows menu shows" in the command list leaves out entries for this app only. Extensions
that are left out are not loaded at all, which helps if one is slow or crashes: they run inside this program, as they do in Explorer.

Tabs and panes come back at the next start, saved about two seconds after a change. Starting with folders on the command line
opens those instead and leaves the saved layout alone. With several windows open, the last one to change wins.

Folder sizes are only calculated when asked for. One request covers the whole tree, so subfolders show their sizes as
soon as they are opened. Sizes are a snapshot: a folder's size disappears when its own contents change, but a change
deeper down goes unnoticed until you ask again. `>` means some of it could not be read. Links are not followed, and
hard links count every time, so `C:\Windows` adds up to more than it occupies.

## Layout

| File | What it does |
|---|---|
| `include/flint.h` | The whole public API |
| `src/gfx.cpp`, `src/ui.hlsl` | Renderer |
| `src/text.cpp` | Fonts, fallback, glyph atlas |
| `src/images.cpp` | Image cache in one texture |
| `src/ui.cpp` | Ids, input, focus, animation, themes |
| `src/widgets.cpp`, `src/tabs.cpp` | Widgets, tab strip |
| `src/popup.cpp` | Menus, palette, dialogs, toasts, fuzzy matching |
| `src/drag.cpp` | Drag and drop with other programs |
| `src/app.cpp`, `src/entry.cpp` | Window, message loop, frame scheduling; startup |
| `demo/files.cpp` | Listing, sorting, folder sizes, previews |
| `demo/search.cpp` | Query language, searching subfolders |
| `demo/ignore.cpp` | Git's ignore rules |
| `demo/git.cpp` | Git status |
| `demo/tree.cpp`, `demo/tree.h` | Folder listings kept in memory, adding up disk space |
| `demo/copy.cpp` | Copying and moving, links |
| `demo/tools.cpp`, `demo/tools.inl` | Renaming many items, folder sync, disk space: the work, and the views |
| `demo/drives.cpp` | Drives, eject, Recycle Bin |
| `demo/shell.cpp` | Icons, thumbnails, other file operations, undo, clipboard, Windows menu |
| `demo/main.cpp` | Panes, tabs, commands |

## Not done yet

- UI Automation (screen readers cannot see the controls)
- Complex text shaping (Arabic, Indic scripts, ligatures) and colour emoji
- Multi-line text editing, multiple windows
- Searching inside files
