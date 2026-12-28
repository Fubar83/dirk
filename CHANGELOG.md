# Changes

The text under a version becomes the text of its release on GitHub.

## 0.5.0

- Commands of your own: give one a name and what it runs, such as `code {folder}`, and it is in the command list, on the keys you want and,
  if you like, in the item menu. It can be given the folder, the file, all marked files or the folder in the other pane, and run without a
  window or as administrator
- Every command can have other keys, up to three: "Customize hotkeys and commands" in the command list (F1). Menus, tooltips and hints show the
  keys that work now
- Win+E opens Dirk again, also on newer versions of Windows 11, which ignore the setting that 0.3 and 0.4 used: "Open Dirk with Win+E" in the command
  list. Each press opens a new window. A small part of Dirk without a window waits for the keys, from when you sign in
- Dirk can no longer be made the default for opening folders. Where that is set, "Stop being the default" in the command list puts back what was there
  before, and that happens by itself if the Dirk that was the default is gone
- Typing a key into the command list, such as F5 or Ctrl+G, finds what it does
- Fixed: "Open terminal here" would have started a program called `wt.exe` or `powershell.exe` from the folder that was open, if there was one
  in it. That could have been harmful in a folder from someone else. Programs are now only started from where they are installed

## 0.4.0

- The network: "Network" in the sidebar lists computers, and a computer lists what it shares. `\\server` can also be typed with Ctrl+L
- Signing in to a server happens in Dirk's own window, and Windows can remember the name and password for you
- Network drives are listed with the others, also those that are not connected at the moment, and never keep the rest waiting
- A server that doesn't answer, a share that doesn't exist, no access and a drive locked with BitLocker each say so, and what to do about it
- The folders of OneDrive, Dropbox and the like are in the sidebar by themselves, and Google Drive is called by its name among the drives
- A small cloud marks files that are only online
- Copying and moving such files says how much is still to be downloaded, and can be stopped at any time
- Fixed: a folder moved out of a cloud folder could end up with files that nothing can read any more, if they were only online. Now all of
  it is downloaded first, and nothing moves until it has arrived
- Fixed: a folder whose own icon is gone, as OneDrive's often is, showed an empty page. Now it looks like any other folder
- Fixed: looking into a cloud folder could download files that git uses, and programs, for their icons
- Fixed: after a click that came while the window was being minimized, closing it could leave Dirk running unseen
- Fixed: keys that reached a minimized window, such as Del, were acted on when it came back
- Fixed: moved files and folders kept the permissions of the old folder. Now they take those of the new one, as in Explorer
- Fixed: long paths on network drives could not be opened on PCs where Windows allows only 260 letters
- Fixed: moving and replacing files failed between two shares of one server
- Tab goes through the fields and buttons of a question
- Dirk opens the way it was left: the size and place of the window, the width of the columns, and which parts of the side bar are open
- Fixed: a question, such as what to do with files that are already there, went away by itself after a switch to another program. The rest of
  the copying was then left out without a word
- Fixed: bookmarks and settings could be lost if another program had the settings file open when Dirk started
- Fixed: Del, copying and moving also took files that were marked but hidden by a filter. Now only what can be seen counts, and the
  line at the bottom says if there is more
- Fixed: while a slow folder was still being read, keys worked on the files of the folder before
- Fixed: new files and folders, renaming, previews and undo in folders with very long paths
- Fixed: skipped files were counted as copied
- Fixed: a zip file could get too little of a file that another program was still writing, or none of it, without a word
- Fixed: moving the mouse too early after a double click on a folder dragged something inside it
- Fixed: copying did nothing, without saying so, if another program was using the clipboard
- Names with letters like å, ä, ö and é are sorted the way the language of Windows does it, and changing only their case works
- Dates of the other half of the year no longer show an hour off
- Bookmarks, tabs and remembered views go along when a folder is renamed or moved
- Enter opens all the marked files, and "Copy path" copies the path of each
- The path box and "Go to folder" take paths in quotes, with forward slashes, or to a file
- New file keeps .txt unless another ending is typed, and a name that can't be used is not lost
- Many tabs can be scrolled, and menus fit in low windows
- Ctrl and a box adds to the marks, a click beside the files clears them, and sorting keeps the place in a filtered list
- The title of the window says which folder it shows

## 0.3.0

- Deleting, renaming and undo are many times faster: 1,000 files go to the Recycle Bin in about one second instead of ten, and one file at once.
  Moving many files takes half the time, and copying many small ones about a fifth less
- No more windows from Windows while copying, moving, deleting, renaming or undoing. If a file is in use, Dirk says by which program, and can try again
- Del no longer asks first, since Ctrl+Z brings everything back. It only asks about what the Recycle Bin can't take
- A folder can be renamed or moved while another tab shows what is in it, and that tab goes along
- Dirk starts faster, and the files are there with the first picture
- "Open with another app" in the list of commands (F1), which also comes up for files that have no app yet
- Mail attachments that are dropped on a folder can be undone
- Fixed: a damaged Git index file in a folder could crash Dirk
- Fixed: files could be missing after unpacking 7z files packed with PPMd, and those with programs for ARM and other processors
- Deleting on network drives and USB sticks, which have no Recycle Bin, always asks first
- Tabs can be dragged to another Dirk window, or outside for a new one. Alt+N opens a window, Alt+Shift+N moves the tab to one
- Dirk can be the default for opening folders and for Win+E: "Make Dirk the default for opening folders" in the list of commands (F1)
- Several windows no longer overwrite each other's bookmarks and settings

## 0.2.0

- Dirk has an icon of its own
- Each folder remembers how it is shown: the sorting, the size of the items and the groups. "Use this view in subfolders too" and
  "Use this view for all other folders" in the list of commands (F1) go further
- Groups by date, type, size or first letter: Ctrl+Shift+G, or "Group by" in the list of commands. A click on a heading marks what is in it
- Sorting by the list of commands, which also works with thumbnails
- Long names take two lines under thumbnails
- Files can be dropped on programs, scripts and shortcuts to them
- A version for PCs with an ARM processor

## 0.1.0

The first release of Dirk, a small, keyboard-first file manager for Windows.

- Tabs and one or two panes, with a hotkey for everything (F1 lists them)
- Fast filtering, and searching in subfolders
- Its own copying and moving, with undo that also brings back replaced files
- Zip, 7z, tar and other archives open like folders, also with a password, and new zip files can be made
- Renaming many files, finding duplicates, syncing two folders, and a map of what takes up space
- Git status, and hiding what git ignores
