/* st_fs.h - the only storage code that touches files (docs/STORAGE.md 5, native port).
 *
 * Every path is resolved below an already open directory with openat2(RESOLVE_BENEATH |
 * RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV): no symbolic link, `..`
 * escape or other mount is ever followed. Relative paths are checked before any system call.
 * Writes go to `.<name>.part-<tag>`, are fsynced, renamed without replacing anything
 * (renameat2 RENAME_NOREPLACE) and the directory is fsynced. Errors are negative errno values
 * or the ST_E_* codes below. Linux only. */
#ifndef ST_FS_H
#define ST_FS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define ST_E_HASH (-1001)    /* bytes differ from the expected SHA-256 */
#define ST_E_SHORT (-1002)   /* short read or write (retryable) */
#define ST_E_OFFLINE (-1003) /* root marker missing or not ours */
#define ST_E_CANCEL (-1004)  /* the caller's cancel callback said stop */
#define ST_E_BADPATH (-1005) /* a relative path breaks STORAGE.md 1 / 5.1 */
#define ST_E_FOREIGN (-1006) /* marker of another library or role */
#define ST_E_TYPE (-1007)    /* a directory, symlink or special file where a file was expected */
#define ST_E_RENAME (-1008)  /* an okdisk:// rename the server refused (fsx ErrRenameFailed; permanent) */

#define ST_MARKER_DIR ".okphotos"
#define ST_MARKER_REL ".okphotos/root.json"
#define ST_TRASH_DIR ".okphotos/trash"

typedef int (*st_cancel_fn)(void *user);

/* 1 when rel is a clean relative path: no leading or trailing '/', no empty, '.' or '..'
 * segment, no control bytes. With internal = 0 no segment may start with ".okphotos". */
int st_rel_ok(const char *rel, int internal);

/* Opens an absolute, clean, symlink-free directory (each component O_NOFOLLOW). -errno. */
int st_open_abs_dir(const char *abs);
/* Opens rel below dirfd as a directory (confined). -errno. */
int st_open_dir(int dirfd, const char *rel);
/* Opens rel below dirfd read-only; must be a regular file. -errno / ST_E_TYPE. */
int st_open_file(int dirfd, const char *rel);

int st_mkdirall(int dirfd, const char *rel);                 /* existing is success */
int st_stat(int dirfd, const char *rel, int64_t *size, struct timespec *mtime); /* lstat */
int st_exists_fold(int dirfd, const char *rel);              /* 1 exists (ASCII case-insensitive), 0 no, <0 err */

/* Writes exactly `size` bytes from srcfd (read from its current offset) to rel, never replacing
 * anything. sha (optional) gets the SHA-256 of the bytes written. mtime (optional) is set best
 * effort. tag names the part file (`ops.id` or x<random>). */
int st_put_fd(int dirfd, const char *rel, int srcfd, int64_t size, const char *tag,
              uint8_t sha[32], const struct timespec *mtime, st_cancel_fn cancel, void *cu);
int st_put_mem(int dirfd, const char *rel, const void *buf, size_t n, const char *tag);
/* Streams rel once, front to back, and hashes it. */
int st_fetch(int dirfd, const char *rel, uint8_t sha[32], int64_t *n, st_cancel_fn cancel, void *cu);
/* Reads a small file (<= cap-1 bytes) into buf, NUL-terminated. */
int st_read_small(int dirfd, const char *rel, char *buf, size_t cap, size_t *n);

int st_rename(int dirfd, const char *from, const char *to);  /* same tree, never overwrites */
/* Renames between two confined trees (inbox -> cache); never overwrites; -EXDEV possible. */
int st_rename2(int fromfd, const char *from, int tofd, const char *to);
int st_remove(int dirfd, const char *rel);                   /* a missing file is success */
int st_rmdir_empty(int dirfd, const char *rel);              /* best effort; ENOTEMPTY ok */

/* Depth-first walk of regular files below rel ("" = whole tree), names sorted. Skips
 * `.okphotos` at the top when skip_marker. Symbolic links and special files are reported
 * through bad (may be NULL) and never followed. An entry that cannot be examined, or a folder
 * that cannot be opened or listed to the end (EACCES, EIO...), is reported through bad with
 * size -1 and the walk goes on; without bad such an error ends the walk and is returned. A
 * callback result != 0 stops the walk and is returned. */
typedef int (*st_walk_fn)(const char *rel, int64_t size, time_t mtime, void *user);
int st_walk(int dirfd, const char *rel, int skip_marker, st_walk_fn fn, st_walk_fn bad, void *user);

/* statvfs of an open directory. */
int st_free_space(int dirfd, int64_t *free_bytes, int64_t *total_bytes);

/* ---- markers (STORAGE.md 3.1) ---- */
typedef struct st_marker {
    char library_id[33];
    char role[16];
    char created_at[32];
} st_marker;

/* 0 matches (marker filled), ST_E_OFFLINE no/unreadable marker, ST_E_FOREIGN other
 * library/role (marker filled when it parsed). Empty library_id accepts any library. */
int st_marker_check(int rootfd, const char *library_id, const char *role, st_marker *m);
int st_marker_write(int rootfd, const char *library_id, const char *role);

const char *st_strerror(int e); /* short text for an error code */

#endif
