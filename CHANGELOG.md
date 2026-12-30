## Unreleased

- ACCESS now checks Windows rights and sharing on the original object.
  A client can receive a partial grant when another writer holds the file.
- CREATE and MKDIR apply requested timestamps. Failed initialization
  attempts cleanup on the new object when permitted and reports parent
  metadata. Restricted shares can retain the entry.
- Large READDIR and READDIRPLUS requests can resume after JUKEBOX retries
  while other clients list the directory. Slow speculative UNC checks
  run in the background.
- Handles for externally deleted files can be reclaimed. Reusing a slot
  does not revive its old handle. Renames preserve surviving identities.
- MOUNT tracks clients by path and reports exports consistently. Startup
  diagnoses invalid exports, missing arguments and occupied listener ports.
- TCP and UDP enforce transfer limits and check RPC versions. Release
  builds now depend on integration tests and verify the executable version.

## 2026-12-27

- [test] Verify overlapping Windows and NFS writes in both orders and concurrent FILE_SYNC requests over separate TCP connections.
- [fix] Recover UNC LOOKUP on Windows error 58 when the same handle independently confirms the complete normalized path. Add regression checks at four path lengths.
- [test] Verify acknowledged NFSv3 FILE_SYNC overwrites and extensions after forced server restarts on local and UNC exports.
- [test] Verify that READDIR and READDIRPLUS reject a page changed by a mid-scan rename and return the complete updated listing on restart.
- [test] Verify NFSv3 writes across and above 4 GiB on a sparse file, including 64-bit sizes, readback and preservation of low-offset data.
- [docs] Track NFSv3 test gaps and distinguish UNC path resolution failures from short-path storage test failures on Windows.
- [test] Run weekly UNC checks on a fresh GitHub-hosted Windows VM and keep Vagrant local.
- [fix] Return the correct relative NFSv3 READLINK path when junctions use Windows 8.3 aliases for shared parent directories, even if the target is missing.
- [test] Run Node and Python on pull requests and add opt-in weekly UNC and Vagrant checks on a dedicated Windows runner.
- [test] Automate Node, Python, UNC and Vagrant integration checks with disposable WinNFSd servers, isolated VM cleanup and per-run results.
- [test] Cover NFSv3 READ and WRITE boundaries, READDIRPLUS pagination and file handle identity after rename and removal.

## 2.4.0 (November 13, 2017)

**BUG FIXES & IMPROVEMENTS:**

- Fixed memory leads (many thanks to Toilal!)
- Fix file writing issue when first write cause access denied error (thanks to Toilal)
- Minor stuff

## 2.3.1 (October 13, 2016)

**BUG FIXES & IMPROVEMENTS:**

- Fix correct error code (NFS3ERR_NOTEMPTY) when deleting a directory which is not empty

## 2.3.0 (September 28, 2016)

**BUG FIXES & IMPROVEMENTS:**

- Implemented EXPORT to PROG_MOUNT, so showmount -e ip now works ([Kodi](https://kodi.tv) now works fine)
- Fixed some bugs with path aliases (see #30)
- Added assembly infos (see #31)
- Whole drives can now be shared

## 2.2.0 (August 6, 2016)

**BUG FIXES & IMPROVEMENTS:**

- Faster write speed (between 10 to 100 times faster) due to increased buffer size
- Added async write procedure for even faster writes for big files
- Fixed TCP implementation
- Added DUMP to PROG_MOUNT command for boot2docker and osx compatibility
- Added an alias option to the pathfile format (thanks to eidng8)
- Added an command line option to only listen on one interface (thanks to eidng8)

## 2.1.1 (July 10, 2016)

**BUG FIXES & IMPROVEMENTS:**

- Fix for slow READDIR
- Fixed odd log timestamp formatting

## 2.1.0 (June 23, 2016)

Many things have been fixed and WinNFSd works much better in everyday situations now.
This update is highly recommended for every user.

**BUG FIXES & IMPROVEMENTS:**

- Multiple, concurrent mounts (thanks to das-peter and Yasushi)
- SETATTR set size implemented. This fixes many, if not all problems with with git, node etc.
- SETATTR set mtime/atime implemented. This fixes touch calls [https://github.com/winnfsd/vagrant-winnfsd/issues/39]
- Symlinks now work across os [https://github.com/winnfsd/winnfsd/issues/10]
- Junctions and absolute symlinks are also supported (if their target resides inside the mount dir)
- Fix READDIR implementation [https://github.com/winnfsd/vagrant-winnfsd/issues/78]
- Files larger than 2GB are now supported (thanks to lepsiloon)
- miscellaneous fixes and memory leak fixes (thanks to Yasushi and philr)
- added a basic tests based on the Connectathon test suite

## Previous

The changelog starts with version 2.1.0. Any prior changes can be
seen by checking out the tagged releases and git commit messages.
