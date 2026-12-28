# Dirk

A small, fast, keyboard-first file manager for Windows, with tabs and two panes. One file of about 600 KB that needs nothing installed.

It is drawn with [Haft](https://github.com/Fubar83/haft), a UI library of its own.

![Two panes, one with a list and one with thumbnails](docs/panes.png)

| Commands, in the light theme | What takes up space |
|---|---|
| ![The command list](docs/commands.png) | ![A map of the files in a folder by size](docs/disk-space.png) |

## Download

Get `dirk-x64.exe` from the [latest release](https://github.com/Fubar83/dirk/releases/latest) and run it; there is nothing to install.
`dirk-arm64.exe` is for PCs with an ARM processor, such as those with a Snapdragon, and `dirk-x86.exe` for 32-bit Windows only.

The files are not signed yet, so Windows may warn the first time: choose "More info" and then "Run anyway". To remove Dirk, delete the file
and the folder `%LOCALAPPDATA%\dirk`, where its settings are.

## Build

```powershell
git clone --recurse-submodules https://github.com/Fubar83/dirk.git
cd dirk
cmake -S . -B build
cmake --build build --config Release
.\build\Release\dirk.exe
```

`build-all.cmd` builds `dist\dirk-x64.exe` and `dist\dirk-x86.exe`, and `dist\dirk-arm64.exe` if the ARM64 build tools are installed. Use the 64-bit one on
64-bit Windows: there, Windows shows a 32-bit program other files in `System32` and leaves 64-bit extensions out of its menu. The app says so if
you start the wrong one.

Runs on Windows 10 version 1703 and later. Needs Visual Studio 2022 and a Windows 10/11 SDK to build.

### Release a version

1. Set the new version in `CMakeLists.txt`, and write what changed under the same number in `CHANGELOG.md`.
2. Commit and push that to `main`.
3. Tag it and push the tag:

```powershell
git tag v0.6.0
git push origin v0.6.0
```

GitHub then builds all three versions, checks that they start, and publishes them as a release. It stops without publishing if the tag and the version
in `CMakeLists.txt` differ, if `CHANGELOG.md` says nothing about the version, or if the commit is not on `main`.

To rehearse it, run "Build and release" by hand on the Actions page: that makes a draft release only you can see. Delete it afterwards.

### Haft

The folder `haft` is a git submodule: this repository records exactly which version of the library it was built with. In a copy made without
it, run `git submodule update --init`. To move to the newest version:

```powershell
git submodule update --remote haft
git commit -am "Update Haft"
```

To change both together, keep them next to each other and build against that copy: `cmake -S . -B build -DHAFT_DIR=../haft`.

## Use

```
dirk.exe [folder] [folder] [--theme 0-4] [--plain] [--million] [--gallery] [--bench results.txt]
```

`--plain` neither reads nor writes the settings in `%LOCALAPPDATA%\dirk\settings.txt`; `--settings <file>` uses another file. `--gallery` shows
all of Haft's components, and `--bench` scrolls a million-row table and records CPU time per frame.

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
| Ctrl+Z, Ctrl+Y | Undo and redo copying, moving, renaming, deleting, pasting, new files and folders |
| F10, Shift+F10 | Quick menu, Windows' own menu. With the mouse: right-click, Shift+right-click |
| Alt+E | Unpack: the marked archives, each to a folder next to it, or the archive you are in |
| Alt+C | Pack what is marked into a new zip file, with a password if you like |
| Shift+Enter | Open an archive with its own program instead of going into it |
| F2, F5, Del | Rename, refresh (also Ctrl+R), delete to the Recycle Bin |
| Ctrl+N, Ctrl+Shift+N | New file, new folder |
| Ctrl+V | Paste files. A picture, such as a screenshot, is saved as a PNG file, and text as a text file. The name can be typed right away |
| Ctrl+E, Alt+P | Edit, inspector |
| Space, Ctrl+A, Ctrl+Shift+A, Num + | Mark, mark all, invert, mark by pattern |
| Ctrl+Enter | Open the folder in the other pane and go there |
| Ctrl+M, Ctrl+Shift+M | Mark what is new or changed compared with the other pane; sync the two panes |
| Ctrl+Shift+R, or F2 with several marked | Rename them together |
| Ctrl+Shift+D | Find duplicates in this folder and below |
| Ctrl+Shift+U | Show what takes up space here |
| Ctrl+Shift+S | Add up folder sizes: the marked folders, or all of them |
| Alt+1, Alt+2, Alt+3 | Into the sidebar: bookmarks, drives, places. Up and Down choose, Enter opens, Esc or Tab goes back. Keys that act on files do nothing there |
| Ctrl+P, Ctrl+L | Go to a folder, edit the path (also F4, Alt+D) |
| Alt+N, Alt+Shift+N | New window, move this tab to a new window |
| Ctrl+T, Ctrl+W, Ctrl+Shift+T, Ctrl+Tab | New, close, reopen, next tab |
| Ctrl+\\, Ctrl+Shift+W | Open a second pane, close this one |
| Ctrl+G, Alt+G | Flatten subfolders, thumbnails |
| Ctrl+H, Ctrl+I | Show hidden files, show files ignored by git |
| Ctrl+Up, Ctrl+Down, Ctrl +, Ctrl - | Item size, interface size |

**Other keys**: "Customize hotkeys and commands" in the command list shows every command with its keys, and Enter changes them. A command can
have three. Each key does one thing, so giving it to one command takes it from another, and the form says which. "Reset all hotkeys" in the same list
puts everything back. Letters alone, the arrows, Enter, Esc and Space keep what they do in a list. To see what a key does, type its name into the
command list: `F5`, `Ctrl+G`.

**Commands of your own** start any program, web page or folder. "New command of your own" asks for a name, what to run, and keys if you want some:

| Runs | What it does |
|---|---|
| `code {folder}` | Opens the folder in VS Code |
| `cmd /k` | A command prompt in this folder |
| `"C:\Tools\convert.exe" {files} --to png` | Hands all marked files to a program |
| `cmd /c dir /s > "{folder}\list.txt"` | A command of the command prompt, best with "No window" |
| `cmd /k fc {file} "{other}\{name}"` | Compares a file with the one of the same name in the other pane |
| `https://github.com` | Opens a web page |
| `C:\Projects` | Goes to that folder in Dirk |

| | |
|---|---|
| `{folder}` | The folder that is shown. Every program starts there anyway |
| `{file}`, `{name}` | What the cursor is on: with its whole path, or only its name |
| `{files}` | Everything that is marked, or what the cursor is on if nothing is |
| `{other}` | The folder in the other pane |

Quotes are put around these by themselves, unless they are in quotes already. While you type, the form shows what would run now.
Variables such as `%USERPROFILE%` work too. A program without a path has to be in the `PATH` or registered with Windows; one that lies in the folder that is
shown only runs if you say so with `.\program`. As administrator, some programs start in a folder of their own choice, so give them `{folder}`.
Commands that need a file or folder don't work inside archives and the Recycle Bin.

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

**The network** is a place too. It lists the computers that Windows finds, and those you have been to or have a bookmark or drive for. Windows only
finds others where network discovery is on, which it rarely is at work, but any computer can be opened by name: Ctrl+L and `\\server`, or
`\\server\share`. A computer lists what it shares; hidden shares have to be typed. If a server doesn't let you in, Dirk asks for a name and
password. It tries each password only once, since servers lock accounts after a few wrong ones. "Remember it on this PC" hands them to Windows, which
keeps them with its other passwords (Credential Manager), so Explorer and other programs get in as well. Dirk keeps nothing itself.

Drives of the network are among the other drives. One that Windows remembers but has not connected yet says so, and is connected when you open it.
How much space is left shows up once the server has answered. Dirk doesn't give shares a drive letter; that is for Windows.

**Cloud folders** of OneDrive, Dropbox and other apps that keep a folder in step with what they store are among the places by themselves, also
several of one app. Google Drive is among the drives, or among the places if it is set to keep a copy of everything here. A small cloud marks
files that are only online. Looking at a folder never downloads them: their pictures and previews are left out until they are here.

Copying such files, or moving them out of the cloud folder, takes downloading them. The bar then says how much is still to come, and can stop
it at any time. What is moved stays where it is until all of it has arrived, so nothing is lost if the connection is, or if the cloud app isn't
running. Moves within the cloud folder download nothing.

The Recycle Bin is a place like any other: it lists what was deleted, latest first, with the folder it came from, and can be
filtered, sorted and marked. Enter restores, Del deletes for good after asking, and the button at the top right empties it. Only bins
on fixed drives are shown.

**Renaming several items** shows each new name before anything happens. `*` stands for the old name, `##` for a number and
`{date}` for the day the file was changed. Names may swap places. It only starts when every name can be used.

**Finding duplicates** compares content, not names. Only files of equal size are read. The list keeps sets together, the most
wasteful first, and "Mark extras" marks all but the oldest of each. It asks before it deletes the last copy of something. Hard links to one file do not count as copies, and
empty files and files that are only online are left out.

**Sync** compares the folders in the two panes with everything below, and lists what would happen before it does it. Each
row can be changed with Left, Right, Space and Del. "Both ways" and "Update" never delete; "Mirror" does, to the Recycle Bin
and only after all copying went well. Replaced files go to the Recycle Bin too. It asks before it starts. Links are left out, and so is
any folder that can't be read, which is never taken for an empty one.

**Disk space** adds up a folder and shows it as a list, largest first, and as a map in which every file has the area it takes.
Right or Enter goes into a folder, Left goes up, Ctrl+Enter shows the item in the file list, Del moves it to the Recycle Bin,
F5 counts again. It uses file sizes, not what they occupy on disk: links and files that are only online are left out, hard links count
every time. Folders that could not be read are counted at the bottom.

Del moves to the Recycle Bin at once, since Ctrl+Z brings it back. Only what the Recycle Bin can't take, because of its size or the
drive it is on, is asked about first.

Undo covers the last 50 operations until the app closes. Undoing a copy moves the copies to the Recycle Bin. Files that a
copy, move or sync replaces go there first, and undo puts them back. Where there is no Recycle Bin, such as on network drives
and most USB sticks, or when a file is too big for it, they are gone for good, and a message says how many.

Copies and moves are done by the app itself: several files at a time on an SSD or a network, one at a time on a hard disk. Counting
goes on while the copying has already begun. Anything that takes longer than half a second shows a bar with a stop button. Names
that are already taken do not hold up the rest; there is one question about all of them at the end. A move to another drive
deletes the originals only once everything has arrived, and stopping it leaves them as they were. What is moved takes the
permissions of its new folder, as in Explorer; those set on the file itself stay. Closing the window does
not break off a copy: the program stays in the background until it is done, and skips names that are taken.

Deleting, renaming and undo are done by the app itself too, without Windows' own progress and error windows. If a file is in use, it
says by which program, and you can close it there and try again, or skip it. If something takes an administrator, Windows asks
for that permission. A folder can be renamed, moved or deleted while other tabs show what is in it; they go along with it. Folders that
OneDrive keeps in step are still put into the Recycle Bin by Windows.

Junctions and symbolic links are copied as links. Those that point into the folder being copied, moved or renamed point to its new
place afterwards, so a project with a `node_modules` made by pnpm keeps working. Copying a link you have selected yourself gives
what it leads to. Drives without links, such as most USB sticks, cannot take them, and the app then says how many are missing.

Files can be dragged to and from other programs. As in Explorer, a drop from outside moves within a drive and copies to another
one; Ctrl copies and Shift moves. A plain drag inside the window, or one with the right button, asks first. Holding files
over a tab opens it, and near the top or bottom of a list scrolls. Things that are no files yet, such as mail attachments, are
saved by the app, and can be undone like any other copy.

The Windows menu has everything other programs add to it. Right-clicking empty space opens the one for the folder, with New.
It works on items from one folder at a time. Copy, cut, rename and delete go through this app, so they can be undone; what other
entries do cannot. "Choose what the Windows menu shows" in the command list leaves out entries for this app only. Extensions
that are left out are not loaded at all, which helps if one is slow or crashes: they run inside this program, as they do in Explorer.

Tabs and panes come back at the next start, saved about two seconds after a change. Starting with folders on the command line
opens those instead and leaves the saved layout alone.

Drag a tab to the other pane, to another Dirk window, or outside to give it a window of its own; Esc calls it off. The filter, the cursor and
the way back go along, marks don't. Windows share bookmarks, theme and folder views. The layout that comes back at the next start is that of
the first window, not of those made from a tab, Alt+N or Win+E.

**Win+E**: "Open Dirk with Win+E" in the list of commands (F1) makes those keys open Dirk instead of File Explorer: the first time with the tabs and
panes you had, and with a new window in your home folder if Dirk is open already. Newer versions of Windows 11 leave no setting for that, so a part of
Dirk without a window waits for the keys: it starts when you sign in, takes about 2 MB, and is listed as Dirk under the startup apps in the Task Manager. It sees every key that is pressed, compares it with E, and keeps
nothing. While a program that runs as administrator is in front, Win+E still opens File Explorer. "Stop opening Dirk with Win+E" ends all of it; do that
before replacing or deleting dirk.exe, which is in use as long as it waits.

Versions 0.3 and 0.4 could be made the default for opening folders. This one can't, but where that is still set, "Stop being the default" in the same list
puts back what was there before.

**Archives** open like folders, also those inside other archives. Files in them can be viewed in the inspector, searched, copied out,
dragged to other programs, and opened, which makes a temporary copy that goes when the app closes. They are read-only: there is no
adding, deleting or renaming inside one, and changes to an opened file are not put back. Damaged files are left out of a copy, and counted.

| | |
|---|---|
| Zip | Every common method, including Deflate64, LZMA and Zstandard, more than 4 GB, and passwords of both kinds (ZipCrypto and AES) |
| 7z | With passwords too, also when the names are encrypted |
| RAR, RAR5 | Without passwords |
| tar | As it is, or packed with gz, bz2, xz, zst, lzma or Z. Those also work for single files |
| Others | cab, iso, lzh, cpio, xar, deb |

Files that are zip files underneath, such as docx, jar and apk, open in their own program; Ctrl+O or Ctrl+Enter shows what is in them.
A password is asked for when it is needed and remembered until the app closes, never on disk. Zip files are read by the app itself, on several processor cores.
For the rest it uses the library that comes with Windows, so what works depends on the version: there is none before 1803, and
Windows 10 knows fewer formats than Windows 11, and discs in the UDF format may show very little. In 7z files the app does by itself what that library
can't do or gets wrong: passwords, PPMd, and the filters for programs for other processors than x86.

**Making a zip file**, with Alt+C, uses Deflate on all processor cores, about as tight as other zip programs, and it opens everywhere. With a password
it is encrypted with AES-256, which 7-Zip and WinRAR can open, but File Explorer may not; names, sizes and dates stay readable. Links are left out, and so
are files that can't be read; the app says how many. The file gets its name when it is complete. After a crash a hidden `~dirk-….tmp` may stay behind.

Folder sizes are only calculated when asked for. One request covers the whole tree, so subfolders show their sizes as
soon as they are opened. Sizes are a snapshot: a folder's size disappears when its own contents change, but a change
deeper down goes unnoticed until you ask again. `>` means some of it could not be read. Links are not followed, and
hard links count every time, so `C:\Windows` adds up to more than it occupies.

## Layout

| File | What it does |
|---|---|
| `src/files.cpp` | Listing, sorting, folder sizes, previews |
| `src/search.cpp` | Query language, searching subfolders |
| `src/ignore.cpp` | Git's ignore rules |
| `src/git.cpp` | Git status |
| `src/tree.cpp`, `src/tree.h` | Folder listings kept in memory, adding up disk space |
| `src/copy.cpp` | Copying, moving and deleting, links |
| `src/tools.cpp`, `src/tools.inl` | Renaming many items, folder sync, disk space: the work, and the views |
| `src/archive.cpp`, `src/seven.cpp` | Archives: reading them, 7z passwords and filters |
| `src/inflate.cpp`, `src/ppmd.cpp` | Unpacking Deflate and PPMd |
| `src/pack.inl`, `src/deflate.cpp` | Making zip files, packing with Deflate |
| `src/drives.cpp` | Drives, eject, cloud folders, Recycle Bin |
| `src/net.cpp` | Computers, shares, network drives, signing in |
| `src/shell.cpp` | Icons, thumbnails, other file operations, undo, clipboard, Windows menu |
| `src/run.cpp`, `src/custom.inl` | Commands and hotkeys of the user's own |
| `src/keys.cpp` | Waiting for Win+E |
| `src/main.cpp` | Panes, tabs, commands |
| `haft` | The UI library |

## Not done yet

- RAR files with a password
- 7z files packed with Deflate64, which 7-Zip only does when told to

## License

[MIT](LICENSE)
