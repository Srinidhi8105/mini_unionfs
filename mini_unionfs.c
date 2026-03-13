#define FUSE_USE_VERSION 30

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <limits.h>

struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define UFS_DATA ((struct mini_unionfs_state *) fuse_get_context()->private_data)

static void upper_path(char *buf, const char *path) {
    snprintf(buf, PATH_MAX, "%s%s", UFS_DATA->upper_dir, path);
}

static void lower_path(char *buf, const char *path) {
    snprintf(buf, PATH_MAX, "%s%s", UFS_DATA->lower_dir, path);
}

static void whiteout_path(char *buf, const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, PATH_MAX, "%s", path);
    char *slash = strrchr(tmp, '/');
    if (slash) {
        *slash = '\0';
        char *base = slash + 1;
        snprintf(buf, PATH_MAX, "%s%s/.wh.%s", UFS_DATA->upper_dir, tmp, base);
    } else {
        snprintf(buf, PATH_MAX, "%s/.wh.%s", UFS_DATA->upper_dir, path);
    }
}

static int resolve_path(const char *path, char *resolved_path) {
    char wh[PATH_MAX], up[PATH_MAX], lo[PATH_MAX];
    whiteout_path(wh, path);
    upper_path(up, path);
    lower_path(lo, path);

    if (access(wh, F_OK) == 0) return -ENOENT;
    if (access(up, F_OK) == 0) { strncpy(resolved_path, up, PATH_MAX); return 0; }
    if (access(lo, F_OK) == 0) { strncpy(resolved_path, lo, PATH_MAX); return 0; }
    return -ENOENT;
}

static int cow_copy(const char *path) {
    char lo[PATH_MAX], up[PATH_MAX];
    lower_path(lo, path);
    upper_path(up, path);

    char up_dir[PATH_MAX];
    strncpy(up_dir, up, PATH_MAX);
    char *last_slash = strrchr(up_dir, '/');
    if (last_slash) { *last_slash = '\0'; mkdir(up_dir, 0755); }

    int src = open(lo, O_RDONLY);
    if (src < 0) return -errno;
    struct stat st;
    fstat(src, &st);
    int dst = open(up, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (dst < 0) { close(src); return -errno; }
    char buf[65536];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0) write(dst, buf, n);
    close(src);
    close(dst);
    return 0;
}

static int unionfs_getattr(const char *path, struct stat *stbuf) {
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret < 0) return ret;
    if (lstat(resolved, stbuf) < 0) return -errno;
    return 0;
}

static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                            off_t offset, struct fuse_file_info *fi) {
    (void) offset; (void) fi;
    char up[PATH_MAX], lo[PATH_MAX];
    upper_path(up, path);
    lower_path(lo, path);

    char seen[512][NAME_MAX];
    int seen_count = 0;

    filler(buf, ".", NULL, 0);
    filler(buf, "..", NULL, 0);

    DIR *du = opendir(up);
    if (du) {
        struct dirent *de;
        while ((de = readdir(du)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            strncpy(seen[seen_count++], de->d_name, NAME_MAX);
            if (strncmp(de->d_name, ".wh.", 4) == 0) continue;
            filler(buf, de->d_name, NULL, 0);
        }
        closedir(du);
    }

    DIR *dl = opendir(lo);
    if (dl) {
        struct dirent *de;
        while ((de = readdir(dl)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char wh[PATH_MAX];
            snprintf(wh, PATH_MAX, "%s/.wh.%s", up, de->d_name);
            if (access(wh, F_OK) == 0) continue;
            int dup = 0;
            for (int i = 0; i < seen_count; i++)
                if (strcmp(seen[i], de->d_name) == 0) { dup = 1; break; }
            if (!dup) {
                strncpy(seen[seen_count++], de->d_name, NAME_MAX);
                filler(buf, de->d_name, NULL, 0);
            }
        }
        closedir(dl);
    }
    return 0;
}

static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    char up[PATH_MAX], lo[PATH_MAX];
    upper_path(up, path);
    lower_path(lo, path);
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret < 0) return ret;
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        if (access(up, F_OK) != 0 && access(lo, F_OK) == 0) {
            ret = cow_copy(path);
            if (ret < 0) return ret;
        }
    }
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size, off_t offset,
                         struct fuse_file_info *fi) {
    (void) fi;
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret < 0) return ret;
    int fd = open(resolved, O_RDONLY);
    if (fd < 0) return -errno;
    ssize_t n = pread(fd, buf, size, offset);
    close(fd);
    return (n < 0) ? -errno : (int)n;
}

static int unionfs_write(const char *path, const char *buf, size_t size,
                          off_t offset, struct fuse_file_info *fi) {
    (void) fi;
    char up[PATH_MAX], lo[PATH_MAX];
    upper_path(up, path);
    lower_path(lo, path);
    if (access(up, F_OK) != 0 && access(lo, F_OK) == 0) {
        int ret = cow_copy(path);
        if (ret < 0) return ret;
    }
    int fd = open(up, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -errno;
    ssize_t n = pwrite(fd, buf, size, offset);
    close(fd);
    return (n < 0) ? -errno : (int)n;
}

static int unionfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void) fi;
    char up[PATH_MAX];
    upper_path(up, path);
    int fd = open(up, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd < 0) return -errno;
    close(fd);
    return 0;
}

static int unionfs_unlink(const char *path) {
    char up[PATH_MAX], lo[PATH_MAX];
    upper_path(up, path);
    lower_path(lo, path);
    if (access(up, F_OK) == 0) { if (unlink(up) < 0) return -errno; }
    if (access(lo, F_OK) == 0) {
        char wh[PATH_MAX];
        whiteout_path(wh, path);
        int fd = open(wh, O_CREAT | O_WRONLY, 0000);
        if (fd < 0) return -errno;
        close(fd);
    }
    return 0;
}

static int unionfs_mkdir(const char *path, mode_t mode) {
    char up[PATH_MAX];
    upper_path(up, path);
    if (mkdir(up, mode) < 0) return -errno;
    return 0;
}

static int unionfs_rmdir(const char *path) {
    char up[PATH_MAX];
    upper_path(up, path);
    if (rmdir(up) < 0) return -errno;
    return 0;
}

static int unionfs_truncate(const char *path, off_t size) {
    char up[PATH_MAX], lo[PATH_MAX];
    upper_path(up, path);
    lower_path(lo, path);
    if (access(up, F_OK) != 0 && access(lo, F_OK) == 0) {
        int ret = cow_copy(path);
        if (ret < 0) return ret;
    }
    if (truncate(up, size) < 0) return -errno;
    return 0;
}

static struct fuse_operations unionfs_oper = {
    .getattr  = unionfs_getattr,
    .readdir  = unionfs_readdir,
    .open     = unionfs_open,
    .read     = unionfs_read,
    .write    = unionfs_write,
    .create   = unionfs_create,
    .unlink   = unionfs_unlink,
    .mkdir    = unionfs_mkdir,
    .rmdir    = unionfs_rmdir,
    .truncate = unionfs_truncate,
};

int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mount_point>\n", argv[0]);
        return 1;
    }
    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);
    if (!state->lower_dir || !state->upper_dir) { perror("realpath"); return 1; }
    argv[1] = argv[3];
    argc -= 2;
    return fuse_main(argc, argv, &unionfs_oper, state);
}
